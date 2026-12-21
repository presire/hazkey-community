/**
 * @file decode_bench.cpp
 * @brief Zenzaiの1回の復号に掛かる時間を計測するコマンドラインツール
 *
 * libllamaを直接呼び出し、hazkey-serverのZenzContextと同じコンテキスト設定で
 * llama_decodeの所要時間をトークン数ごとに計測する
 * 計測結果はTSVで標準出力へ書き出す
 * 利用者が自分の環境で[docs/neural-conversion.md]の「1回の復号の目安」を再計測するために使用する
 *
 * ビルド: ninja hazkey-decode-bench (既定のビルド対象とインストール対象には含まれない)
 * 終了コード: 0 = 成功、1 = 引数または実行環境の誤り、2 = モデルの読込・計測の失敗、3 = 指定デバイスが存在しない
 */

#include <dlfcn.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include "ggml-backend.h"
#include "llama.h"

// hazkey-serverのZenzContextと同じ旧APIのllama_batch_initとllama_decodeを意図して使用する
// 計測値を実際のサーバの呼び出し経路と一致させるため、非推奨の警告は抑制する
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

namespace {

constexpr int kExitOk = 0;             // 計測に成功した
constexpr int kExitUsage = 1;          // 引数または実行環境が誤っている
constexpr int kExitFailure = 2;        // モデルの読込または計測に失敗した
constexpr int kExitNoDevice = 3;       // 指定されたデバイスが存在しない

constexpr int kContextSize = 512;      // コンテキスト長 (ZenzContextと同じ)
constexpr int kBatchSize = 512;        // 論理バッチ長 (ZenzContextと同じ)
constexpr int kMicroBatchSize = 64;    // 物理バッチ長 (ZenzContextと同じ)
constexpr int kRecurrentSeqMax = 5;    // 再帰型モデルで確保する系列数 (ZenzContextと同じ)
constexpr int kPromptTokens = 70;      // 非再帰型モデルで事前に処理しておく文脈のトークン数
constexpr int kWarmupIterations = 3;   // 統計から除外する最初の反復回数
constexpr int kMaxDecodeTokens = 256;  // 1回の復号で指定できるトークン数の上限
constexpr int kGpuLayers = 999;        // GPUへ載せる層数 (全層)

/**
 * @brief logitsを要求するトークンの範囲の指定
 */
enum class LogitsMode {
    Auto,  // 再帰型はlast、それ以外はall (サーバ側の要求に合わせる)
    Last,  // 最後のトークンのみ
    All,   // 新しく入れた全トークン
};

/**
 * @brief 計測条件を保持するコマンドライン引数の解析結果
 */
struct Options {
    bool listDevices = false;       // デバイス一覧のみを表示して終了するか
    bool quiet = false;             // llamaとggmlのログを抑制するか
    LogitsMode logits = LogitsMode::Auto;  // logitsを要求する範囲
    bool showHelp = false;          // 使用方法を表示して終了するか
    std::string libDir;             // バックエンドの共有ライブラリを探すディレクトリ
    std::string device = "CPU";     // 計測するデバイス名
    std::string modelPath;          // 計測するモデルのgguf
    int threads = 8;                // 推論スレッド数
    int iterations = 30;            // 1条件あたりの計測回数
    std::vector<int> tokenCounts = {1, 6};  // 1回の復号で処理するトークン数の一覧
};

/**
 * @brief 1条件の計測結果
 */
struct Stats {
    double median = 0.0;  // 中央値(ミリ秒)
    double p90 = 0.0;     // 90パーセンタイル(ミリ秒)
    double min = 0.0;     // 最小値(ミリ秒)
    double mean = 0.0;    // 平均値(ミリ秒)
    size_t count = 0;     // 計測回数
};

struct ModelDeleter {
    void operator()(llama_model* model) const { llama_model_free(model); }
};

struct ContextDeleter {
    void operator()(llama_context* ctx) const { llama_free(ctx); }
};

struct BatchGuard {
    llama_batch batch;
    explicit BatchGuard(int capacity) : batch(llama_batch_init(capacity, 0, 1)) {}
    ~BatchGuard() { llama_batch_free(batch); }
    BatchGuard(const BatchGuard&) = delete;
    BatchGuard& operator=(const BatchGuard&) = delete;
};

using ModelPtr = std::unique_ptr<llama_model, ModelDeleter>;
using ContextPtr = std::unique_ptr<llama_context, ContextDeleter>;

/**
 * @brief 使用方法を標準エラー出力または標準出力へ表示する
 * @param out 出力先
 */
void printUsage(FILE* out) {
    std::fputs(
        "usage: hazkey-decode-bench [options] <model.gguf>\n"
        "       hazkey-decode-bench --list-devices [--libdir DIR]\n"
        "\n"
        "options:\n"
        "  --list-devices     利用できるデバイスを name<TAB>description で列挙して終了する\n"
        "  --libdir DIR       バックエンドの共有ライブラリを探すディレクトリ\n"
        "                     (既定: 環境変数 GGML_BACKEND_DIR、無ければ実行ファイルのディレクトリ)\n"
        "  --device NAME      計測するデバイス名 (既定: CPU。例: Vulkan0)\n"
        "  --threads N        推論スレッド数 (既定: 8)\n"
        "  --iters N          1条件あたりの計測回数 (既定: 30)\n"
        "  --tokens A,B,...   1回の復号で処理するトークン数 (既定: 1,6)\n"
        "  --logits MODE      logitsを要求する範囲: auto|last|all\n"
        "                     (既定: auto。再帰型モデルはlast、それ以外はall。サーバ側の要求に合わせる)\n"
        "  --quiet            llamaとggmlのログをエラー以外抑制する\n"
        "  -h, --help         この説明を表示する\n"
        "\n"
        "stdout: TSV (#model device tokens logits median_ms p90_ms min_ms mean_ms iters)\n"
        "exit code: 0 成功 / 1 引数・環境の誤り / 2 読込・計測の失敗 / 3 指定デバイスが無い\n",
        out);
}

/**
 * @brief 正の整数を文字列から読み取る
 * @param text 入力文字列
 * @return 読み取った値、不正な場合はstd::nullopt
 */
std::optional<int> parsePositiveInt(const std::string& text) {
    if (text.empty()) {
        return std::nullopt;
    }
    char* end = nullptr;
    errno = 0;
    const long value = std::strtol(text.c_str(), &end, 10);
    if (errno != 0 || end == nullptr || *end != '\0' || value <= 0 || value > 1000000) {
        return std::nullopt;
    }
    return static_cast<int>(value);
}

/**
 * @brief カンマ区切りのトークン数の一覧を読み取る
 * @param text 入力文字列 (例: 1,6)
 * @return 読み取った一覧、不正な場合はstd::nullopt
 */
std::optional<std::vector<int>> parseTokenCounts(const std::string& text) {
    std::vector<int> counts;
    size_t begin = 0;
    while (begin <= text.size()) {
        const size_t comma = text.find(',', begin);
        const std::string item = text.substr(begin, comma == std::string::npos ? std::string::npos : comma - begin);
        const auto value = parsePositiveInt(item);
        if (!value || *value > kMaxDecodeTokens) {
            return std::nullopt;
        }
        counts.push_back(*value);
        if (comma == std::string::npos) {
            break;
        }
        begin = comma + 1;
    }
    return counts;
}

/**
 * @brief コマンドライン引数を解析する
 * @param argc 引数の数
 * @param argv 引数の配列
 * @param options 解析結果の格納先
 * @param error 失敗時の理由の格納先
 * @return 解析に成功した場合はtrue
 */
bool parseArguments(int argc, char** argv, Options& options, std::string& error) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        // 値を取るオプションの次の引数を読み出す
        auto nextValue = [&](const char* name) -> const char* {
            if (i + 1 >= argc) {
                error = std::string(name) + " には値が必要です";
                return nullptr;
            }
            return argv[++i];
        };
        if (arg == "-h" || arg == "--help") {
            options.showHelp = true;
        } else if (arg == "--list-devices") {
            options.listDevices = true;
        } else if (arg == "--quiet") {
            options.quiet = true;
        } else if (arg == "--libdir") {
            const char* value = nextValue("--libdir");
            if (!value) return false;
            options.libDir = value;
        } else if (arg == "--device") {
            const char* value = nextValue("--device");
            if (!value) return false;
            options.device = value;
        } else if (arg == "--threads" || arg == "--iters") {
            const char* value = nextValue(arg.c_str());
            if (!value) return false;
            const auto parsed = parsePositiveInt(value);
            if (!parsed) {
                error = arg + " には正の整数を指定してください";
                return false;
            }
            (arg == "--threads" ? options.threads : options.iterations) = *parsed;
        } else if (arg == "--tokens") {
            const char* value = nextValue("--tokens");
            if (!value) return false;
            const auto parsed = parseTokenCounts(value);
            if (!parsed) {
                error = "--tokens には 1〜" + std::to_string(kMaxDecodeTokens) + " の整数をカンマ区切りで指定してください";
                return false;
            }
            options.tokenCounts = *parsed;
        } else if (arg == "--logits") {
            const char* value = nextValue("--logits");
            if (!value) return false;
            const std::string mode = value;
            if (mode == "auto") {
                options.logits = LogitsMode::Auto;
            } else if (mode == "last") {
                options.logits = LogitsMode::Last;
            } else if (mode == "all") {
                options.logits = LogitsMode::All;
            } else {
                error = "--logits には auto・last・all のいずれかを指定してください";
                return false;
            }
        } else if (!arg.empty() && arg[0] == '-') {
            error = "未知のオプションです: " + arg;
            return false;
        } else if (options.modelPath.empty()) {
            options.modelPath = arg;
        } else {
            error = "モデルは1つだけ指定してください";
            return false;
        }
    }
    return true;
}

/**
 * @brief エラー以外のログを捨てるコールバック
 * @param level ログの重要度
 * @param text ログ本文
 */
void quietLogCallback(ggml_log_level level, const char* text, void* /*userData*/) {
    if (level == GGML_LOG_LEVEL_ERROR) {
        std::fputs(text, stderr);
    }
}

/**
 * @brief 実行ファイルのあるディレクトリを返す
 * @return ディレクトリのパス、取得できない場合は空文字列
 */
std::string executableDirectory() {
    std::error_code ec;
    const std::filesystem::path exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::string() : exe.parent_path().string();
}

/**
 * @brief バックエンドを探すディレクトリを決める
 * @param options 解析済みの引数
 * @return --libdir、環境変数 GGML_BACKEND_DIR、実行ファイルのディレクトリの順で最初に得られたパス
 */
std::string resolveLibDir(const Options& options) {
    if (!options.libDir.empty()) {
        return options.libDir;
    }
    if (const char* env = std::getenv("GGML_BACKEND_DIR"); env != nullptr && *env != '\0') {
        return env;
    }
    return executableDirectory();
}

/**
 * @brief CPUバックエンドのみを読み込む
 *
 * ggml_backend_load_all_from_pathはVulkan等のGPUバックエンドも読み込む
 * GPUドライバの組み合わせによっては読み込みのみでクラッシュする環境があるため、CPUの計測ではGPUバックエンドに触れない
 * libggml-cpu-*.soのうち、実行CPUで最も高いスコアを返すものをggml本体と同じ規則で選ぶ
 *
 * @param libDir バックエンドの共有ライブラリを探すディレクトリ
 * @return 読み込めた場合はtrue、実行CPUに対応するバリアントが無い場合はfalse
 */
bool loadCpuBackendOnly(const std::string& libDir) {
    namespace fs = std::filesystem;
    using ScoreFn = int (*)();

    std::error_code ec;
    std::string bestPath;
    int bestScore = 0;
    for (fs::directory_iterator it(libDir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.rfind("libggml-cpu-", 0) != 0 || it->path().extension() != ".so") {
            continue;
        }
        // スコアの取得のみが目的なので、読み込んだ共有ライブラリはすぐ閉じる
        void* handle = dlopen(it->path().c_str(), RTLD_LAZY | RTLD_LOCAL);
        if (handle == nullptr) {
            continue;
        }
        const auto score = reinterpret_cast<ScoreFn>(dlsym(handle, "ggml_backend_score"));
        if (score != nullptr) {
            const int value = score();
            if (value > bestScore) {
                bestScore = value;
                bestPath = it->path().string();
            }
        }
        dlclose(handle);
    }
    if (bestPath.empty()) {
        // バリアントを持たない単一のCPUバックエンドのビルド
        const fs::path single = fs::path(libDir) / "libggml-cpu.so";
        if (fs::exists(single, ec)) {
            bestPath = single.string();
        }
    }
    return !bestPath.empty() && ggml_backend_load(bestPath.c_str()) != nullptr;
}

/**
 * @brief 読み込まれているデバイスを列挙する
 * @param out 出力先
 */
void printDevices(FILE* out) {
    for (size_t i = 0; i < ggml_backend_dev_count(); ++i) {
        ggml_backend_dev_t dev = ggml_backend_dev_get(i);
        std::fprintf(out, "%s\t%s\n", ggml_backend_dev_name(dev), ggml_backend_dev_description(dev));
    }
}

/**
 * @brief 中央値等の統計値を求める
 * @param samples 計測値(ミリ秒)、1件以上
 * @return 統計値
 */
Stats computeStats(std::vector<double> samples) {
    std::sort(samples.begin(), samples.end());
    Stats stats;
    stats.count = samples.size();
    stats.median = samples[samples.size() / 2];
    stats.p90 = samples[std::min(samples.size() - 1, static_cast<size_t>(static_cast<double>(samples.size()) * 0.9))];
    stats.min = samples.front();
    double sum = 0.0;
    for (const double value : samples) {
        sum += value;
    }
    stats.mean = sum / static_cast<double>(samples.size());
    return stats;
}

/**
 * @brief モデルのパスからファイル名部分を取り出す
 * @param path モデルのパス
 * @return ファイル名
 */
std::string baseName(const std::string& path) {
    return std::filesystem::path(path).filename().string();
}

/**
 * @brief 固定の日本語文をトークナイズする
 * @param vocab モデルの語彙
 * @return トークン列、失敗した場合は空
 */
std::vector<llama_token> tokenizeSamplePrompt(const llama_vocab* vocab) {
    std::string text;
    for (int i = 0; i < 20; ++i) {
        text += "今日は天気がよいので公園に散歩に行きました。";
    }
    std::vector<llama_token> tokens(1024);
    int count = llama_tokenize(vocab, text.c_str(), static_cast<int32_t>(text.size()), tokens.data(),
                               static_cast<int32_t>(tokens.size()), true, false);
    if (count < 0) {
        tokens.resize(static_cast<size_t>(-count));
        count = llama_tokenize(vocab, text.c_str(), static_cast<int32_t>(text.size()), tokens.data(),
                               static_cast<int32_t>(tokens.size()), true, false);
    }
    if (count < 0) {
        return {};
    }
    tokens.resize(static_cast<size_t>(count));
    return tokens;
}

/**
 * @brief 復号を繰り返し計測する
 *
 * 非再帰型モデルは、先頭のkPromptTokensトークンを処理した状態の続きへトークンを足す復号を計測する
 * 再帰型モデルは状態を持ち越さないため、毎回先頭から処理する復号を計測する
 * 計測する区間は、llama_decodeからlogitsの各行の先頭と末尾を読み出すまで
 */
class DecodeRunner {
public:
    DecodeRunner(llama_context* ctx, BatchGuard& batch, std::vector<llama_token> tokens, bool recurrent, int vocabSize)
        : ctx_(ctx), batch_(batch), tokens_(std::move(tokens)), recurrent_(recurrent), vocabSize_(vocabSize) {}

    /**
     * @brief 非再帰型モデルの文脈を事前処理して、計測の起点にする
     * @return 成功した場合はtrue
     */
    bool prefill() {
        llama_memory_seq_rm(llama_get_memory(ctx_), 0, -1, -1);
        batch_.batch.n_tokens = 0;
        for (int i = 0; i < kPromptTokens; ++i) {
            addToken(i, i, i == kPromptTokens - 1);
        }
        // kMicroBatchSizeより長いため、llama_decode内で分割して処理される
        return llama_decode(ctx_, batch_.batch) == 0;
    }

    /**
     * @brief 指定したトークン数の復号を計測する
     * @param count 1回の復号で処理するトークン数
     * @param allLogits 全トークンのlogitsを要求するか
     * @param iterations 計測回数
     * @param samples 計測値(ミリ秒)の格納先
     * @param error 失敗時の理由の格納先
     * @return 成功した場合はtrue
     */
    bool measure(int count, bool allLogits, int iterations, std::vector<double>& samples, std::string& error) {
        const int start = recurrent_ ? 0 : kPromptTokens;
        samples.clear();
        for (int iter = 0; iter < kWarmupIterations + iterations; ++iter) {
            llama_memory_seq_rm(llama_get_memory(ctx_), 0, recurrent_ ? -1 : start, -1);
            batch_.batch.n_tokens = 0;
            for (int i = 0; i < count; ++i) {
                addToken(start + i, start + i, allLogits || i == count - 1);
            }

            const auto begin = std::chrono::steady_clock::now();
            const int status = llama_decode(ctx_, batch_.batch);
            const float* logits = llama_get_logits(ctx_);
            // 最適化で読み出しが省かれないよう、各行の先頭と末尾を実際に読む
            double touched = 0.0;
            if (status == 0 && logits != nullptr) {
                const int rows = allLogits ? count : 1;
                for (int row = 0; row < rows; ++row) {
                    const size_t base = static_cast<size_t>(row) * static_cast<size_t>(vocabSize_);
                    touched += static_cast<double>(logits[base]) + static_cast<double>(logits[base + vocabSize_ - 1]);
                }
            }
            const auto finish = std::chrono::steady_clock::now();

            if (status != 0 || logits == nullptr) {
                error = "llama_decode が失敗しました (status=" + std::to_string(status) + ")";
                return false;
            }
            if (!std::isfinite(touched)) {
                error = "logitsに非有限値が含まれています";
                return false;
            }
            if (iter >= kWarmupIterations) {
                samples.push_back(std::chrono::duration<double, std::milli>(finish - begin).count());
            }
        }
        return true;
    }

private:
    /**
     * @brief バッチへ1トークンを追加する
     * @param index 計測用トークン列の中の位置
     * @param position 系列内の位置
     * @param wantLogits このトークンのlogitsを要求するか
     */
    void addToken(int index, int position, bool wantLogits) {
        const int slot = batch_.batch.n_tokens++;
        batch_.batch.token[slot] = tokens_[static_cast<size_t>(index) % tokens_.size()];
        batch_.batch.pos[slot] = position;
        batch_.batch.n_seq_id[slot] = 1;
        batch_.batch.seq_id[slot][0] = 0;
        batch_.batch.logits[slot] = wantLogits ? 1 : 0;
    }

    llama_context* ctx_;              // 計測対象のコンテキスト
    BatchGuard& batch_;               // 復号に使用する作業用バッチ
    std::vector<llama_token> tokens_; // 計測に使用するトークン列
    bool recurrent_;                  // 再帰型モデルか
    int vocabSize_;                   // 語彙数 (logitsの1行の要素数)
};

/**
 * @brief 指定されたデバイスが見つからないことを利用者へ伝える
 * @param device 指定されたデバイス名
 */
void reportMissingDevice(const std::string& device) {
    std::fprintf(stderr, "デバイス %s が見つかりません\n", device.c_str());
    if (ggml_backend_dev_count() == 0) {
        std::fputs("利用できるデバイスがありません (--libdir にバックエンドの共有ライブラリがあるか確認してください)\n", stderr);
        return;
    }
    std::fputs("利用できるデバイス (name<TAB>description):\n", stderr);
    printDevices(stderr);
}

/**
 * @brief モデルを読み込み、条件ごとに計測してTSVを出力する
 * @param options 解析済みの引数
 * @param dev 計測するデバイス
 * @return 終了コード
 */
int runBenchmark(const Options& options, ggml_backend_dev_t dev) {
    const bool cpu = ggml_backend_dev_type(dev) == GGML_BACKEND_DEVICE_TYPE_CPU;

    llama_model_params modelParams = llama_model_default_params();
    ggml_backend_dev_t devices[2] = {dev, nullptr};
    modelParams.devices = devices;
    modelParams.n_gpu_layers = cpu ? 0 : kGpuLayers;
    ModelPtr model(llama_model_load_from_file(options.modelPath.c_str(), modelParams));
    if (!model) {
        std::fprintf(stderr, "モデルを読み込めません: %s\n", options.modelPath.c_str());
        return kExitFailure;
    }
    const bool recurrent = llama_model_is_recurrent(model.get());

    // ZenzContextと同じ設定にそろえる
    llama_context_params ctxParams = llama_context_default_params();
    ctxParams.n_ctx = kContextSize;
    ctxParams.n_batch = kBatchSize;
    ctxParams.n_ubatch = kMicroBatchSize;
    ctxParams.n_threads = options.threads;
    ctxParams.n_threads_batch = options.threads;
    ctxParams.flash_attn_type = LLAMA_FLASH_ATTN_TYPE_ENABLED;
    ctxParams.offload_kqv = !cpu;
    ctxParams.no_perf = true;
    if (recurrent) {
        ctxParams.n_seq_max = kRecurrentSeqMax;
        ctxParams.flash_attn_type = LLAMA_FLASH_ATTN_TYPE_DISABLED;
    }
    ContextPtr ctx(llama_init_from_model(model.get(), ctxParams));
    if (!ctx) {
        std::fputs("コンテキストを作成できません\n", stderr);
        return kExitFailure;
    }

    const llama_vocab* vocab = llama_model_get_vocab(model.get());
    std::vector<llama_token> tokens = tokenizeSamplePrompt(vocab);
    if (tokens.size() < static_cast<size_t>(kPromptTokens)) {
        std::fprintf(stderr, "計測用の文のトークン数が足りません (%zu < %d)\n", tokens.size(), kPromptTokens);
        return kExitFailure;
    }

    BatchGuard batch(kBatchSize);
    DecodeRunner runner(ctx.get(), batch, std::move(tokens), recurrent, llama_vocab_n_tokens(vocab));
    if (!recurrent && !runner.prefill()) {
        std::fputs("文脈の事前処理に失敗しました\n", stderr);
        return kExitFailure;
    }

    const std::string modelName = baseName(options.modelPath);
    const bool allLogits = options.logits == LogitsMode::All || (options.logits == LogitsMode::Auto && !recurrent);
    const char* logitsName = allLogits ? "all" : "last";
    std::printf("#model\tdevice\ttokens\tlogits\tmedian_ms\tp90_ms\tmin_ms\tmean_ms\titers\n");
    for (const int count : options.tokenCounts) {
        std::vector<double> samples;
        std::string error;
        if (!runner.measure(count, allLogits, options.iterations, samples, error)) {
            std::fprintf(stderr, "計測に失敗しました (tokens=%d): %s\n", count, error.c_str());
            return kExitFailure;
        }
        const Stats stats = computeStats(samples);
        std::printf("%s\t%s\t%d\t%s\t%.3f\t%.3f\t%.3f\t%.3f\t%zu\n", modelName.c_str(), options.device.c_str(), count,
                    logitsName, stats.median, stats.p90, stats.min, stats.mean, stats.count);
        std::fflush(stdout);
    }
    return kExitOk;
}

}  // namespace

/**
 * @brief エントリポイント
 * @param argc 引数の数
 * @param argv 引数の配列
 * @return 終了コード
 */
int main(int argc, char** argv) {
    Options options;
    std::string error;
    if (!parseArguments(argc, argv, options, error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        printUsage(stderr);
        return kExitUsage;
    }
    if (options.showHelp) {
        printUsage(stdout);
        return kExitOk;
    }
    if (!options.listDevices && options.modelPath.empty()) {
        printUsage(stderr);
        return kExitUsage;
    }

    if (options.quiet) {
        llama_log_set(quietLogCallback, nullptr);
    }

    const std::string libDir = resolveLibDir(options);
    if (libDir.empty()) {
        std::fputs("バックエンドのディレクトリを決められません (--libdir を指定してください)\n", stderr);
        return kExitUsage;
    }

    // GPUを使用しない計測ではGPUバックエンドへ触れない
    const bool cpuOnly = !options.listDevices && options.device == "CPU";
    if (cpuOnly) {
        loadCpuBackendOnly(libDir);
    } else {
        ggml_backend_load_all_from_path(libDir.c_str());
    }

    if (options.listDevices) {
        printDevices(stdout);
        return kExitOk;
    }
    ggml_backend_dev_t dev = ggml_backend_dev_by_name(options.device.c_str());
    if (dev == nullptr) {
        reportMissingDevice(options.device);
        return kExitNoDevice;
    }
    // バックエンドが1つも無いとllama_backend_initが既定の場所から全バックエンドを読み込むため、デバイスの存在を確認してから呼ぶ
    llama_backend_init();
    const int status = runBenchmark(options, dev);
    llama_backend_free();
    return status;
}
