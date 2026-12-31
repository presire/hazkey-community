# hazkey-serverのパッチと依存

> 変換エンジンのフォーク (AzooKeyKanaKanjiConverter：AKKC) とllama.cppランタイムのフォークの固定先、ビルド時のパッチ、更新手順をまとめます。  

<br>

## 概要

このディレクトリは、ビルド時に変換エンジンのチェックアウトへ適用するパッチと、その履歴を管理します。  
現役のパッチは0003のみです。  

0001と0004〜0007は変換エンジンのフォークへ、0002はllama.cppランタイムのフォークへ、通常のコミットとして移しました。  
これらのパッチファイルは廃止しています。  

<br>

## 現在のピン

| 依存 | リポジトリ・ブランチ | commit | 備考 |
|---|---|---|---|
| llama.cppランタイムのフォーク<br>(サブモジュール`hazkey-server/llama.cpp`) | presire/llama.cpp<br>hazkeyブランチ | af65044 | 共有ライブラリのsonameは.so.1 (`libllama.so.1`等) |
| 変換エンジンのフォーク | presire/AzooKeyKanaKanjiConverter<br>hazkey-roman-nameブランチ | fa831ef | 固定先は`hazkey-server/Package.resolved` |

- `hazkey-server/Package.swift`は、<https://github.com/presire/AzooKeyKanaKanjiConverter>のhazkey-roman-nameブランチを直接解決します。  
- 各フォークに加えた変更は、各フォークのコミット履歴と後述の「ヘッダの再同期の履歴」を参照してください。  

<br>

## パッチ一覧

| 番号 | ファイル | 状態 | 内容 | 移行先・理由 |
|---|---|---|---|---|
| 0001 | `0001-zenzai-pin-vulkan-icd.patch` | 廃止 | マルチGPU環境のSIGILL<br>([hazkey issue #29](https://github.com/7ka-Hiira/hazkey/issues/29)) を緩和するため、<br>ggml_backend_load_all()の前に単一のVulkan ICDを固定する。 | 変換エンジンフォークの723e43d<br>ZenzBackend.initializeIfNeeded()が、<br>llama_backend_init()の前にpinVulkanICDIfNeeded()を呼ぶ。<br>現在の主な対策ではない (後述の「受け入れゲート」を参照) |
| 0002 | 記録なし | 廃止 | GGML_VULKAN_SHADER_MAX_PARALLEL環境変数への対応 | llama.cppランタイムのコミット「hazkey: restore GGML_VULKAN_SHADER_MAX_PARALLEL env-var support」<br>パッチファイルはc352b6fで削除 |
| 0003 | `0003-fix-standalone-unit-japanese-number.patch` | 現役 | 単独の数詞の単位の読み (じゅう・ひゃく・せん等) を、暗黙の「1」の処理の前に拒否せず、parseTokens()へ届ける<br>対象は`Sources/KanaKanjiConverterModule/DictionaryManagement/JapaneseNumber.swift` | ビルド時に適用する (後述)<br>対象のファイルが安定していて、クリーンに適用できるため残している |
| 0004 | `0004-zenzai-inference-timer.patch` | 廃止 | get_logitsの周囲に、環境変数で有効にするZenzInferencePerfの集計を追加する | 0001と同じ723e43d |
| 0005 | `0005-zenzai-llama-memory-api.patch` | 廃止 | 削除されたKVキャッシュのAPIから、llama_memory_\*のAPIへ移行し、同梱のヘッダ6件を更新する | 次の2つに分割<br>903cf04 (ヘッダとmodulemap)<br>5c2ad77 (`ZenzContext.swift`と`llama-mock.swift`の呼び出し箇所) |
| 0006 | `0006-zenzai-preserve-user-dictionary.patch` | 廃止 (2026-09-08) | review()が同じfixRequiredまたはwholeResultの制約を2回受けた時、ignoreMemoryAndUserDictionaryを有効にせず、既存のギブアップの経路をたどる<br>.isFromUserDictionaryを含む候補を保持する (.isLearnedのみの候補は、既存の再試行のまま) | 変換エンジンのフォークの2cef753<br>上流ad714fe (#357) が`zenzai.swift`のnormalizedZenzConstraint()の呼び出し箇所を変え、適用できなくなったため廃止<br>cfebb64でad714feをマージする際に取り込み済み |
| 0007 | `0007-jinen-qwen3-support.patch` | 廃止 | karukanのjinen-v2のGGUF (`togatogah/jinen-v2-small.gguf`、`jinen-v2-xsmall.gguf`、arch qwen3) を、Zenzaiの経路で動かす最小の修正<br>general.architectureがqwen3の時のみ、NFKC正規化・BOSの無効化・条件/右文脈/alignmentのフィールドの抑止・NFKCの空間での候補比較を有効にする<br>既存のzenz (GPT-2系) の動作は変えない | 変換エンジンのフォークの2cb1bad |

<br>

## フォークへ移した理由

- 0001・0004・0005は、上流が2度リファクタリングしたファイル (`ZenzContext.swift`、同梱のllama.cppのヘッダ) に触れていました。  
  適用箇所の前提が崩れ、繰り返し保守が必要になったため、フォークへ移しました。  
- 0006は、上流ad714feの変更により適用できなくなったため、フォークへ移しました。  
- 移した修正は全て、presire/AzooKeyKanaKanjiConverterのhazkeyブランチ上の通常のコミットです。  
  `hazkey-server/Package.swift`がこのブランチへ直接依存するため、ビルド時に適用するものは残っていません。  
- 0003は、フォークに同等の修正が入った時に廃止して、このファイルへ記録します。  

<br>

## ビルド時の適用 (0003)

`hazkey-server/build_swift.cmake`は、次の順に処理します。  

1. `swift package resolve --scratch-path=${CMAKE_CURRENT_BINARY_DIR}/swift-build`で、変換エンジンのチェックアウトを用意します。  
   失敗した場合は、FATAL_ERRORで停止します。  
2. チェックアウト (`${CMAKE_CURRENT_BINARY_DIR}/swift-build/checkouts/AzooKeyKanaKanjiConverter`) へ0003を適用します。  
   `JapaneseNumber.swift`はKanaKanjiConverterModuleに含まれるため、HAZKEY_SERVER_ZENZAI_TRAITに関わらず適用します。  
3. `swift build`を実行します。  

<br>

適用の判定は、次の通りです。  
何度実行しても同じ結果になり、適用できない場合はビルドを中止します。  

| 状況 | 動作 |
|---|---|
| 対象のファイルに文字列`hazkey-community patch`がある。(`grep -q`) | 適用済みとして省略する。 |
| 上記以外で、`git apply --check`コマンドが成功する。 | `git apply`で適用する。 |
| `git apply --check`は失敗するが、`git apply --reverse --check`が成功する | 変更が既に含まれているため、適用済みとして省略する。 |
| 順方向にも逆方向にも適用できない、または対象のファイルが無い | FATAL_ERRORでビルドを中止する。<br>修正を欠いたサーバを配布しないため |

<br>

CIの`.github/workflows/test.yml`も、同じ規則で適用します。  

通常の`swift package resolve`で`.build/checkouts/AzooKeyKanaKanjiConverter`を作成して、0003を適用してから、  
`swift test --traits ZenzaiSupport`コマンドを実行します。  

`packaging/opensuse/make-swiftpm-vendor.sh`は、同梱するチェックアウトから`.git`を除きます。  
`git apply`コマンドは、Gitのリポジトリが無くても動作するため、適用には影響しません。  

<br>

## llama.cppの依存

### CMakeの設定

`hazkey-server/CMakeLists.txt`は、llama.cppランタイムへ次の設定を渡します。  

| 設定 | 値 |
|---|---|
| 共通 | BUILD_SHARED_LIBS=ON<br>LLAMA_STANDALONE=OFF<br>GGML_NATIVE=OFF<br>GGML_BACKEND_DL=ON<br>GGML_CPU_ALL_VARIANTS=ON<br>GGML_CPU=ON<br>GGML_CUDA=OFF<br>GGML_HIP=OFF |
| GGML_VULKAN | デフォルトはON<br>CPUのみのビルドは、`-DGGML_VULKAN=OFF` |
| GGML_LTO | リリースビルドのみ有効 |
| インストールのRPATH | `$ORIGIN;$ORIGIN/..`<br>バックエンドのDSOは、llama.cppランタイムの主なライブラリの1つ下のディレクトリへインストールする |

<br>

### Vulkanのビルドに必要なもの

llama.cppランタイムの`ggml/src/ggml-vulkan/CMakeLists.txt`は、`find_package(SPIRV-Headers CONFIG REQUIRED)`を実行します。  
ディストリビューションごとのパッケージ (`spirv-headers`、`spirv-headers-devel`等) は、[ビルド手順](../../docs/build.md)を参照してください。  

パッケージが無い環境では、SPIRV-Headersをインストールしたプレフィックスを、`CMAKE_PREFIX_PATH`または環境変数`VULKAN_SDK`で渡します。  

<br>

### 公開ヘッダ

C APIは、ヘッダのABIの境界でもあります。  
変換エンジンのフォークは`Sources/llama.cpp/module.modulemap`を同梱し、次の7つのヘッダを公開して、llama・ggml・ggml-baseをリンクします。  

- `llama.h`、`ggml.h`、`ggml-alloc.h`、`ggml-backend.h`、`ggml-cpu.h`、`ggml-opt.h`、`gguf.h`  
- `ggml-cpp.h`と`ggml-metal.h`も同梱しますが、modulemapには載せません。  

<br>

ヘッダの再同期の履歴は、次の通りです。  

| フォークのcommit | llama.cppランタイムのピン | 内容 |
|---|---|---|
| 903cf04 | 9d4f2c3f5 | ヘッダとmodulemapを更新 |
| 2bd54a6 | 00842b94 | ヘッダを更新して、`gguf.h`を追加<br>e4fba90で最小のコンパイル修正 |
| 07eb1bc | 27d0bacc | CPUスレッドプールの関数を追加 |
| b603d7f | 297f5c1 | 7つのヘッダと`ggml-cpp.h`・`ggml-metal.h`を更新<br>(`module.modulemap`は変更なし) |
| 32a6501 | 28dad9a | `llama.h`に`llama_vulkan_set_keepalive`を追加<br>(GPUのスリープ防止) |
| 6728676 | 47b0b9b | `llama.h`に`llama_hz_phase`・`llama_hz_perf`・`llama_hz_perf_set_enabled`・`llama_hz_perf_consume`を追加<br>(変換の遅れの層ごとの切り分け) |

注意点は、次の通りです。  

- `llama_context_params`は値渡しです。  
  ヘッダを再同期しないと、構造体の並びの変更 (例: `defrag_thold`の削除) により、警告もエラーも無いまま別の値を渡します。  
  CMakeのコンパイルが成功するだけでは、互換性を判断できません。  
- ヘッダの更新は、パッチではなくフォークのコミットで行います。  
  (後述の「更新手順」を参照)  
- インストールする`zenzai.gguf`は、そのライブラリで読み込める必要があります。  
  llama.cppランタイムを更新する時は、モデルの形式の互換性も確かめます。  

<br>

### Zenzaiが使用するAPI

| 用途 | API |
|---|---|
| 初期化・バックエンド | llama_backend_init<br>llama_backend_free<br>ggml_backend_load_all<br>ggml_backend_load_all_from_path<br>ggml_backend_dev_\* |
| モデル・コンテキスト | llama_model_default_params<br>llama_model_load_from_file<br>llama_model_free<br>llama_model_is_recurrent<br>llama_model_meta_val_str<br><br>llama_context_default_params<br>llama_init_from_model<br>llama_free<br>llama_n_ctx |
| 語彙 | llama_model_get_vocab<br>llama_vocab_n_tokens<br>llama_vocab_bos<br>llama_vocab_eos<br>llama_tokenize<br>llama_token_to_piece |
| 推論 | llama_batch_init<br>llama_batch_free<br>llama_decode<br>llama_get_logits |
| メモリ・状態 | llama_get_memory<br>llama_memory_seq_pos_max<br>llama_memory_seq_rm<br>llama_memory_seq_cp<br><br>llama_state_seq_get_size<br>llama_state_seq_get_data<br>llama_state_seq_set_data |
| CPUスレッドプール | llama_attach_threadpool<br>llama_detach_threadpool<br><br>llama_cpu_threadpool_create<br>llama_cpu_threadpool_free (フォーク独自) |
| フォーク独自の設定・診断 | llama_cpu_set_tiled_matmul<br>llama_vulkan_set_keepalive<br>llama_hz_perf_set_enabled<br>llama_hz_perf_consume (`HAZKEY_PERF_EVIDENCE`を設定した時のみ呼ぶ) |

llama_memory_\*のAPIは、上流での変更が多いです。  
更新時は、最初に動作と関数の形を確かめます。  

<br>

## 更新手順

1. 上流azooKey/AzooKeyKanaKanjiConverterの変更を取り込みます。  
   - ローカルのクローンで、フォークのhazkeyブランチへ`git merge azooKey/main` (または同等の上流のリモート) を実行します。  
   - `ZenzContext.swift`、`ConvertRequestOptions.swift`、`llama-mock.swift`、`Sources/llama.cpp/*`で競合した場合も、  
     rebaseやforce-pushはせず、マージコミットの中で解消します。  
     `hazkey-server/Package.resolved`が固定したrevisionを失わないためです。  
2. サブモジュール`hazkey-server/llama.cpp`を新しいピンへ更新した場合は、フォークの同梱のヘッダを再同期します。  
   - 新しいピンから、7つの公開ヘッダ、`ggml-cpp.h`、`ggml-metal.h`、`module.modulemap`を更新します。  
     コミットの題名は`hazkey:`で始め、上の「ヘッダの再同期の履歴」へ追加します。  
   - 再同期の後は、同梱のヘッダと新しいピンのヘッダを`diff`で比べ、コメント以外の差分が無いことを確かめます。  
   - sonameが変わった場合 (2026-12の297f5c1で.so.0から.so.1)、  
     `.github/workflows/build.yml`のRPMの自己依存の検査 (`for _soname in ...`) と、`hazkey-server/CMakeLists.txt`のコメントを合わせます。  
     展開したパッケージのSONAME・NEEDED・シンボリックリンクの連鎖も確かめます。  
3. 新しいフォークの先端に対して、0003を再検証します。  
   - `hazkey-server/build_swift.cmake`の判定は、`JapaneseNumber.swift`内の文字列`hazkey-community patch`に依存するため、先に確かめます。  
   - 廃止したパッチ (0001・0004〜0007) は、フォークのコミットとして存在します。  
     それらの対象のファイルに触れる上流マージでは、取り込み済みの修正がコンパイルでき、動作することを確かめます。  
4. 次の確認を再実行します。  
   - フォークの`swift build --traits Zenzai`と`swift build`  
   - hazkey-serverの全ての試験 (`swift test --traits ZenzaiSupport`)  
   - 実モデルのオプトイン試験 (ZenzaiRichLogitsReuseParityTests、ZenzaiRichLogitsReuseVulkanParityTests)  
5. フォークのhazkeyブランチの更新は、全て<https://github.com/presire/AzooKeyKanaKanjiConverter>へプッシュします。  
   `hazkey-server/Package.resolved`の固定先を変えた場合は、「現在のピン」の表も更新します。  

<br>

### 受け入れゲート

この依存に触れる更新では、次の全てを満たす必要があります。  

| ゲート | 条件 |
|---|---|
| OutputParityTests | 成功する |
| 実モデル | 上記のオプトイン試験が、実モデルで成功する |
| 複数のICDでのSIGILL | ICDを2つ以上インストールした状態で、issue #29の起動時の不具合が再発しない。<br>主な対策は、`hazkey-server/Sources/hazkey-server/backendProbe.swift`の隔離バックエンドプローブで、<br>RealServerBackendFallbackTestsが検証する。 |
| CPUのみのビルド | `-DGGML_VULKAN=OFF`のビルドが成功する。 |
| サブモジュールと依存のピン | サブモジュールのポインタと変換エンジンのフォークの固定先が、<br>レビュー済みのrevisionであり、作業ツリーに未コミットの変更が無い。 |
