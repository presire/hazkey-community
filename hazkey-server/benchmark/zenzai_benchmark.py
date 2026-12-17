#!/usr/bin/env python3
"""
@file zenzai_benchmark.py
@brief 候補生成の所要時間とニューラル推論の性能を計測する

サブコマンドで4つの計測を使い分ける

latency:
readings.tsvの読みを1文字ずつ入力して、候補生成1回あたりの平均所要時間とニューラル推論の割合を求める

long-reading:
long_readings.tsvの長い読み (30〜75文字) を一括入力して、通常変換1回の所要時間を求める

cpu-decode:
hazkey-decode-benchをCPUの命令セットごとに実行して、1回の復号の時間を求める

report:
インストール済みの環境を自動検出してlatencyと同じ計測を行い、環境情報と結果をGitHub issueへ貼れるMarkdownのレポートにまとめる

latencyとlong-readingとreportは、ビルドしたhazkey-serverを一時ルートで別プロセスとして起動する
一時ルートにはXDGの各ディレクトリを作り、稼働中のサーバ・利用者の設定・学習データには触れない
所要時間は、サーバが[HAZKEY_PERF_EVIDENCE]の指すファイルへ書く証跡 (1行1件のJSON) から集計する

使い方:
zenzai_benchmark.py {latency,long-reading,cpu-decode,report} [オプション] (オプションは各サブコマンドの--helpを参照)

終了コード:
0 = 計測成功
1 = 計測に失敗した組み合わせがある (cpu-decodeはhazkey-decode-benchが無い、または全セルが失敗)
2 = 準備の失敗 (サーバ・protobuf・モデル・読みが無い、cpu-decodeでは起こらない)
"""

import argparse
import datetime
import getpass
import glob
import json
import math
import os
import re
import shlex
import shutil
import signal
import socket
import statistics
import struct
import subprocess
import sys
import tempfile
import time
from collections import deque
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Tuple

HERE = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(os.path.dirname(HERE))

DEFAULT_MODELS_DIR = "~/.local/share/hazkey-community/zenzai/models"  # Zenzaiのモデル (gguf) の既定の置き場
SERVER_START_TIMEOUT_SEC = 120  # サーバのソケットが現れるまでの待ち時間
LOADAVG_WARNING = 2.0           # 計測値が乱れる可能性を警告する負荷平均の下限
BASELINE_LABEL = "Zenzai OFF"   # Zenzaiを使わない計測の列の見出し

# report
REPORT_MODELS = [  # 利用者の環境に存在するものだけを計測する候補モデル (表示名, ファイル名)
    ("zenz-v3.2-small", "zenz-v3.2-small.gguf"),
    ("zenz-v3.2-xsmall", "zenz-v3.2-xsmall.gguf"),
    ("jinen-v2-small (Q4_K_M)", "jinen-v2-small-Q4_K_M.gguf"),
    ("jinen-v2-small (Q5_K_M)", "jinen-v2-small-Q5_K_M.gguf"),
    ("jinen-v2-small (Q8_0)", "jinen-v2-small-Q8_0.gguf"),
    ("jinen-v2-small (f16)", "jinen-v2-small-f16.gguf"),
    ("jinen-v2-xsmall (Q4_K_M)", "jinen-v2-xsmall-Q4_K_M.gguf"),
    ("jinen-v2-xsmall (Q5_K_M)", "jinen-v2-xsmall-Q5_K_M.gguf"),
    ("jinen-v2-xsmall (Q8_0)", "jinen-v2-xsmall-Q8_0.gguf"),
    ("jinen-v2-xsmall (f16)", "jinen-v2-xsmall-f16.gguf"),
    ("Nagamochi Stage2 (Q5_K_M)", "nagamochi-v1-stage2-Q5_K_M.gguf"),
]
REPORT_QUICK_PRIORITY = ("zenz-v3.2-small", "jinen-v2-small (Q5_K_M)", "jinen-v2-xsmall (Q5_K_M)")  # --quickで優先するモデル
REPORT_QUICK_MODEL_LIMIT = 3        # --quickで計測するモデルの上限
REPORT_QUICK_READINGS = 40          # --quickで使う読みの数
REPORT_FUSION_OFF_ENV = {"GGML_VK_DISABLE_FUSION": "1"}  # Vulkanの要素演算の融合を無効にする環境変数
INSTALL_PREFIXES = ("/usr", "/usr/local")  # 自動で探すインストール先 (パッケージとCMakeの既定)
INSTALL_LIB_DIRS = ("lib64", "lib", "lib/*")  # <prefix>の下でサーバを置くディレクトリ (Debian系のmultiarchはglobで探す)
INSTALL_DICTIONARY = "share/hazkey-community/Dictionary"  # <prefix>の下の変換辞書
SOURCE_DICTIONARY = os.path.join(REPO_ROOT, "hazkey-server/azooKey_dictionary_storage/Dictionary")
DEFAULT_BUILD_DIR = os.path.join(REPO_ROOT, "build")  # latencyとlong-readingが最初に探すビルドディレクトリ
REPORT_MINUTES_PER_RUN = 3.0        # 所要時間の概算に使う、1組み合わせあたりの分数 (読み135件)
REPORT_FULL_READINGS = 135          # 概算の基準にする読みの数
REPORT_DEFAULT_OUTPUT = "~/hazkey-benchmark-report.md"  # レポートの既定の保存先
REPORT_ENV_PREFIXES = ("GGML_", "HAZKEY_ZENZAI_", "RADV_", "ANV_", "MESA_")  # 計測条件に記録する環境変数の接頭辞
REPORT_ENV_NAMES = (  # 計測条件に記録するVulkan Loaderの環境変数
    "VK_DRIVER_FILES", "VK_ICD_FILENAMES", "VK_ADD_DRIVER_FILES",
    "VK_LOADER_DRIVERS_SELECT", "VK_LOADER_DRIVERS_DISABLE",
)

# latency
LATENCY_MODELS = [  # 文書の表と同じ並びの既定モデル (表示名, ファイル名)
    ("zenz-v3.2-small", "zenz-v3.2-small.gguf"),
    ("zenz-v3.2-xsmall", "zenz-v3.2-xsmall.gguf"),
    ("jinen-v2-small (Q5_K_M)", "jinen-v2-small-Q5_K_M.gguf"),
    ("jinen-v2-xsmall (Q5_K_M)", "jinen-v2-xsmall-Q5_K_M.gguf"),
    ("Nagamochi Stage2 (Q5_K_M)", "nagamochi-v1-stage2-Q5_K_M.gguf"),
]
LATENCY_INTERVAL_MS = 60            # 打鍵の間隔 (ミリ秒)
LATENCY_INFER_LIMIT = 8             # 1回の候補生成で行う推論回数の上限
LATENCY_WARMUP = 2                  # 集計から除く慣らしの読みの数
LATENCY_TOPIC = "日常の話題"         # 条件付けの[話題]
LATENCY_STYLE = "です・ます調"       # 条件付けの[文体]
LATENCY_PREFERENCE = "一般的な表記"   # 条件付けの[好み]

# long-reading
LONG_MODELS = [  # 文書の表と同じ並びの既定モデル (表示名, ファイル名)
    ("zenz-v3.2-small", "zenz-v3.2-small.gguf"),
    ("jinen-v2-small (Q5_K_M)", "jinen-v2-small-Q5_K_M.gguf"),
]
LONG_RUNS = 3                       # 1つの組み合わせあたりの試行回数
LONG_INFER_LIMIT = 100              # 1回の候補生成で行う推論回数の上限
LONG_WARMUP_READINGS = ["きょうはいいてんきですね", "わたしはがっこうにいきます"]  # 集計から除く慣らしの読み
LONG_LENGTH_HEADER = "読みの文字数"   # 表の行見出しの列名
# 既定でOFFの機能は、計測の条件を揃えるため全て無効にする
LONG_DISABLED_FEATURES = ("use_address_dictionary", "use_engineering_dictionary", "use_postal_code_conversion",
                          "use_typo_correction", "zenzai_right_context", "zenzai_alignment_separator",
                          "use_rich_candidates", "use_rich_suggestion", "zenzai_cpu_tiled_matmul",
                          "use_user_dictionary")

# cpu-decode
BENCH_NAME = "hazkey-decode-bench"
DECODE_TOKEN_COUNTS = (1, 6)  # 表のセルに載せるトークン数 (1トークン / 6トークン)
EXIT_UNSUPPORTED = 3          # hazkey-decode-benchが指定デバイスを使えないときの終了コード (CPUバリアント非対応)
TSV_COLUMNS = 9               # hazkey-decode-benchのTSVの列数
DECODE_VARIANTS: Tuple[Tuple[str, str], ...] = (  # (表の列見出し, libggml-cpu-<variant>.soのvariant名)
    ("SSE4.2 (Nehalem相当)", "sse42"),
    ("AVX (Sandy Bridge相当)", "sandybridge"),
    ("AVX2 (Haswell相当)", "haswell"),
    ("AVX-512 (Zen 4相当)", "zen4"),
)
DECODE_MODELS: Tuple[Tuple[str, str], ...] = (  # (表の行見出し, ggufのファイル名)
    ("zenz-v3.2-small", "zenz-v3.2-small.gguf"),
    ("jinen-v2-small (Q5_K_M)", "jinen-v2-small-Q5_K_M.gguf"),
    ("Nagamochi Stage2 (Q5_K_M)", "nagamochi-v1-stage2-Q5_K_M.gguf"),
)


# 共通 : latencyとlong-readingが使うサーバの起動と操作


def warn_high_load():
    """
    @brief 負荷平均が高い場合に、警告を標準エラーへ書く

    ほかの重い処理が動いていると計測値が乱れるため、計測前に利用者へ知らせる
    """
    load = os.getloadavg()[0]
    if load > LOADAVG_WARNING:
        print(f"警告 : 負荷平均が{load:.1f}です (ほかの重い処理があると計測値が乱れます)", file=sys.stderr)


def load_protocol(tmp_dir):
    """
    @brief protocol/*.protoからPython用のモジュールを生成して読み込む

    生成物はリポジトリに置かず、計測ごとの一時ディレクトリに作る

    Args:
        tmp_dir: 生成先の一時ディレクトリ

    Returns:
        base_pb2モジュール

    Raises:
        RuntimeError: protocが無い、またはprotobufのPythonパッケージを読み込めない場合
    """
    protoc = shutil.which("protoc")
    if protoc is None:
        raise RuntimeError("protocが見つかりません (protobufのコンパイラをインストールしてください)")
    proto_dir = os.path.join(REPO_ROOT, "protocol")
    os.makedirs(tmp_dir, exist_ok=True)
    subprocess.run([protoc, f"--python_out={tmp_dir}", f"--proto_path={proto_dir}",
                    "base.proto", "commands.proto", "config.proto"], check=True, cwd=proto_dir)
    sys.path.insert(0, tmp_dir)
    try:
        import base_pb2
    except ImportError as error:
        raise RuntimeError(f"protobufのPythonパッケージを読み込めません ({error})\n"
                           "python3-protobuf等をインストールしてください (protocと同じ版を推奨)") from error
    return base_pb2


class Server:
    """
    @class Server
    @brief 隔離した一時ルートで起動した、計測用のhazkey-server

    XDGの各ディレクトリと証跡ファイルを一時ルートに作り、利用者の環境から切り離す
    サーバは別のプロセスグループで起動し、終了時はグループごと止める

    pb : 生成したbase_pb2モジュール
    root : 一時ルートのディレクトリ
    perf_path : 証跡ファイルのパス
    log_path : サーバの標準出力・標準エラーの保存先
    proc : サーバのプロセス
    sock : サーバへの接続
    """

    def __init__(self, pb, server_path, lib_dir, dictionary, root, extra_env=None):
        """
        @brief 一時ルートを作ってサーバを起動し、ソケットへ接続する

        Args:
            pb: 生成したbase_pb2モジュール
            server_path: hazkey-serverの実行ファイル
            lib_dir: llama.cppの共有ライブラリのディレクトリ
            dictionary: 変換辞書のディレクトリ
            root: 一時ルートにするディレクトリ (まだ存在しないこと)
            extra_env: サーバへ追加で渡す環境変数の辞書、Noneの場合は追加しない

        Raises:
            RuntimeError: サーバが終了した、または待ち時間内にソケットへ接続できなかった場合
        """
        self.pb = pb                                          # 生成したbase_pb2モジュール
        self.root = root                                      # 一時ルートのディレクトリ
        self.perf_path = os.path.join(root, "perf.jsonl")     # 証跡ファイルのパス
        self.log_path = os.path.join(root, "server.log")      # サーバの出力の保存先
        self.proc = None                                      # サーバのプロセス
        self.sock = None                                      # サーバへの接続
        dirs = {name: os.path.join(root, name) for name in ("runtime", "data", "config", "state", "cache")}
        for path in dirs.values():
            os.makedirs(path, mode=0o700)
        # サーバは自分が所有する通常ファイルだけを証跡の出力先に受け付けるため、先に0600で作っておく
        os.close(os.open(self.perf_path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600))
        env = dict(os.environ)
        env.update({
            "XDG_RUNTIME_DIR": dirs["runtime"], "XDG_DATA_HOME": dirs["data"],
            "XDG_CONFIG_HOME": dirs["config"], "XDG_STATE_HOME": dirs["state"],
            "XDG_CACHE_HOME": dirs["cache"],
            "HAZKEY_DICTIONARY": dictionary, "HAZKEY_PERF_EVIDENCE": self.perf_path,
            "LD_LIBRARY_PATH": lib_dir, "GGML_BACKEND_DIR": lib_dir,
        })
        if extra_env:
            # 計測条件を変えるための指定 (例 : Vulkanの融合の無効化) を、固定の設定より優先する
            env.update(extra_env)
        with open(self.log_path, "wb") as log:
            try:
                self.proc = subprocess.Popen([server_path], env=env, stdout=log, stderr=subprocess.STDOUT,
                                             start_new_session=True)
            except OSError as error:
                # 実行権限が無いなどで起動できない場合も、呼び出し側が扱う起動失敗にそろえる
                raise RuntimeError(f"サーバを起動できませんでした : {error}") from error
        socket_path = os.path.join(dirs["runtime"], f"hazkey-community-server.{os.getuid()}.sock")
        deadline = time.monotonic() + SERVER_START_TIMEOUT_SEC
        try:
            while self.sock is None:
                if self.proc.poll() is not None or time.monotonic() > deadline:
                    raise RuntimeError(f"サーバが起動しませんでした (ログ : {self.log_path})")
                if os.path.exists(socket_path):
                    try:
                        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                        sock.connect(socket_path)
                        self.sock = sock
                        break
                    except OSError:
                        sock.close()
                time.sleep(0.1)
        except BaseException:
            # 呼び出し側はstopを呼べないため、起動待ちで失敗したサーバはここで止める
            self.stop()
            raise

    def call(self, request):
        """
        @brief 要求を1件送り、応答を受け取る

        Args:
            request: 送るRequestEnvelope

        Returns:
            ResponseEnvelope

        Raises:
            RuntimeError: サーバが失敗を返した、または接続が切れた場合
        """
        data = request.SerializeToString()
        self.sock.sendall(struct.pack(">I", len(data)) + data)
        (length,) = struct.unpack(">I", self._receive(4))
        response = self.pb.ResponseEnvelope()
        response.ParseFromString(self._receive(length))
        if response.status != self.pb.SUCCESS:
            raise RuntimeError(f"要求が失敗しました : {response.error_message}")
        return response

    def _receive(self, size):
        """
        @brief 指定したバイト数を受け取るまでソケットから読む

        Args:
            size: 受け取るバイト数

        Returns:
            受け取ったバイト列

        Raises:
            RuntimeError: 受け取る途中で接続が切れた場合
        """
        buffer = b""
        while len(buffer) < size:
            chunk = self.sock.recv(size - len(buffer))
            if not chunk:
                raise RuntimeError("サーバとの接続が切れました")
            buffer += chunk
        return buffer

    def get_config(self):
        """
        @brief サーバの現在の設定を取得する

        Returns:
            CurrentConfig
        """
        request = self.pb.RequestEnvelope()
        request.get_config.SetInParent()
        return self.call(request).current_config

    def set_config(self, config):
        """
        @brief 設定のプロファイルをサーバへ適用する

        Args:
            config: get_configで取得して書き換えたCurrentConfig
        """
        request = self.pb.RequestEnvelope()
        request.set_config.profiles.extend(config.profiles)
        self.call(request)

    def last_seq(self):
        """
        @brief 証跡に記録された最後の通番を返す

        Returns:
            最後の通番、証跡が空の場合は0
        """
        events = read_events(self.perf_path)
        return events[-1]["seq"] if events else 0

    def stop(self):
        """
        @brief 接続を閉じ、サーバのプロセスグループを終了させる

        SIGTERMで10秒以内に終わらない場合はSIGKILLで止める
        """
        if self.sock is not None:
            self.sock.close()
        if self.proc is not None and self.proc.poll() is None:
            os.killpg(self.proc.pid, signal.SIGTERM)
            try:
                self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                os.killpg(self.proc.pid, signal.SIGKILL)
                self.proc.wait()


def read_events(path):
    """
    @brief 証跡ファイルを1行ずつJSONとして読む

    Args:
        path: 証跡ファイルのパス

    Returns:
        JSONを辞書にしたリスト
    """
    with open(path, encoding="utf-8") as f:
        return [json.loads(line) for line in f if line.strip()]


def check_model_loaded(log_path, device):
    """
    @brief サーバのログから、モデルが指定したデバイスに読み込まれたかを確かめる

    推論が行われても、別のデバイスやバックエンド無しで動いていれば計測の意味が変わるため、計測後に確かめる

    Args:
        log_path: サーバのログのパス
        device: 推論に使うデバイス名

    Returns:
        問題の説明、問題が無い場合はNone
    """
    with open(log_path, encoding="utf-8", errors="replace") as f:
        log = f.read()
    if "no backends are loaded" in log:
        return "llama.cppのバックエンドを読み込めませんでした"
    if "model buffer size" not in log:
        return "モデルの読み込みを確認できませんでした"
    if device != "CPU" and f"{device} model buffer size" not in log:
        return f"モデルが{device}に読み込まれていません"
    return None


def find_server(build_dir):
    """
    @brief ビルドディレクトリからhazkey-serverの実行ファイルを探す

    Args:
        build_dir: CMakeのビルドディレクトリ

    Returns:
        実行ファイルのパス、見つからない場合はNone
    """
    # CMakeがインストールする場所 (swift-build/<SWIFT_BUILD_TYPE>/) を先に探す
    swift_build = os.path.join(build_dir, "hazkey-server", "swift-build")
    found = first_existing([os.path.join(swift_build, build_type, "hazkey-server") for build_type in ("release", "debug")])
    if found:
        return found
    # ディレクトリ名の[]をglobの文字クラスとして解釈させない
    pattern = os.path.join(glob.escape(swift_build), "out/Products/Release-*/hazkey-server")
    matches = sorted(glob.glob(pattern))
    return matches[0] if matches else None


def resolve_models(args, default_models):
    """
    @brief 計測するモデルを決め、存在しないものを警告して省く

    Args:
        args: コマンドライン引数
        default_models: --modelの指定が無い場合に使う (表示名, ファイル名) のリスト

    Returns:
        (表示名, パス) のリスト
    """
    if args.model:
        models = [(os.path.basename(path), os.path.abspath(path)) for path in args.model]
    else:
        models = [(label, os.path.join(args.models_dir, name)) for label, name in default_models]
    for _, path in [model for model in models if not os.path.isfile(model[1])]:
        print(f"モデルが無いため省きます : {path}", file=sys.stderr)
    return [(label, path) for label, path in models if os.path.isfile(path)]


def select_devices(pb, args, server_path, work_dir, details=None):
    """
    @brief 計測に使えるデバイスを、サーバ自身の判定 (GPUの隔離プローブを含む) から決める

    Args:
        pb: 生成したbase_pb2モジュール
        args: コマンドライン引数
        server_path: hazkey-serverの実行ファイル
        work_dir: 一時ルートの親ディレクトリ
        details: GPUの隔離プローブの結果を書き戻す辞書、Noneの場合は書き戻さない

    Returns:
        (計測するデバイス名のリスト、デバイス名から説明への辞書)
    """
    probe = Server(pb, server_path, args.lib_dir, args.dictionary, os.path.join(work_dir, "probe"))
    try:
        config = probe.get_config()
    finally:
        probe.stop()
    available = {device.name: device.desc for device in config.available_zenzai_backend_devices}
    print("利用できるデバイス : " + ", ".join(f"{name} ({desc})" for name, desc in available.items()),
          file=sys.stderr)
    fallback = bool(config.zenzai_gpu_probe_fallback)
    if details is not None:
        details["fallback"] = fallback
    if fallback:
        print("GPUのバックエンドの確認に失敗したため、このサーバはCPUだけを使います", file=sys.stderr)
        # 一覧にGPUが残っていても実際にはCPUで推論されるため、GPUの行は計測しない
        available = {name: desc for name, desc in available.items() if name == "CPU"}
    # 文書の表と同じく、CPUを先頭にする
    devices = args.devices.split(",") if args.devices else ["CPU"] + [d for d in available if d != "CPU"]
    for device in [d for d in devices if d != "CPU" and d not in available]:
        print(f"デバイス{device}は利用できないため省きます (利用可能 : {', '.join(available) or 'CPU'})",
              file=sys.stderr)
    return [d for d in devices if d == "CPU" or d in available], available


def device_label(device, available):
    """
    @brief 表に載せるデバイスの表示名を返す

    Args:
        device: デバイス名 (CPU、Vulkan0等)
        available: デバイス名から説明への辞書

    Returns:
        CPUはそのまま、それ以外は説明を添えた名前
    """
    return device if device == "CPU" else f"{device} ({available[device]})"


def base_config(server, infer_limit, model_path, device):
    """
    @brief latencyとlong-readingに共通する計測条件を設定した設定を作る

    共通の条件は、モデルとデバイス、推論回数の上限、学習の無効化である
    学習で候補や推論の量が変わらないように、履歴を使わず新しい履歴も保存しない

    Args:
        server: 起動済みのServer
        infer_limit: 1回の候補生成で行う推論回数の上限
        model_path: モデルのパス、Noneの場合はZenzaiを無効にする
        device: 推論に使うデバイス名 (CPU、Vulkan0等)

    Returns:
        (CurrentConfig、その1つ目のプロファイル) の組
    """
    config = server.get_config()
    profile = config.profiles[0]
    profile.zenzai_enable = model_path is not None
    if model_path is not None:
        profile.use_zenzai_custom_weight = True
        profile.zenzai_weight_path = model_path
        profile.zenzai_backend_device_name = device
    profile.zenzai_infer_limit = infer_limit
    profile.use_input_history = False
    profile.stop_store_new_history = True
    return config, profile


def add_install_options(parser, server_help):
    """
    @brief 計測に使うサーバ・共有ライブラリ・変換辞書を指定するオプションを追加する

    Args:
        parser: 追加先のArgumentParser
        server_help: hazkey-serverを探す順の説明
    """
    parser.add_argument("--prefix", help="インストール先 (/opt/hazkey-community等、CMAKE_INSTALL_PREFIXの値)")
    parser.add_argument("--build-dir", help="CMakeのビルドディレクトリ (指定時はその配下のサーバを優先)")
    parser.add_argument("--server", help=f"hazkey-serverの実行ファイル ({server_help})")
    parser.add_argument("--lib-dir", help="llama.cppの共有ライブラリの場所 (既定はサーバの場所から決める)")
    parser.add_argument("--dictionary", help="変換辞書のディレクトリ (既定はサーバと同じインストール先から探す)")


def add_server_options(parser, model_help):
    """
    @brief latencyとlong-readingに共通する、サーバとモデルを指定するオプションを追加する

    Args:
        parser: 追加先のArgumentParser
        model_help: --modelの説明
    """
    add_install_options(parser, "既定はソースツリーのbuild/、無ければ/usrと/usr/localのインストール先から探す")
    parser.add_argument("--models-dir", default=os.path.expanduser(DEFAULT_MODELS_DIR))
    parser.add_argument("--model", action="append", default=[], help=model_help)
    parser.add_argument("--devices", help="計測するデバイス名をカンマ区切りで指定 (既定はサーバが利用できる全デバイス)")


# latency : 候補生成1回あたりの平均所要時間とニューラル推論の割合


@dataclass
class Reading:
    """
    @class Reading
    @brief 計測に使う読みと周辺テキスト
    """
    reading: str    # ひらがなの読み
    left: str       # カーソルより前の文脈
    right: str      # カーソルより後ろの文脈


@dataclass
class Summary:
    """
    @class Summary
    @brief 1つの組み合わせ (モデルとデバイス) の集計結果
    """
    count: int              # 集計した候補生成の回数
    average_ms: float       # 候補生成1回あたりの平均所要時間 (ミリ秒)
    inference_ratio: float  # 候補生成の合計に対するニューラル推論の合計の比 (0〜1)
    draft_ratio: float      # ドラフト生成も推論側に含めた場合の比 (0〜1)
    inference_count: int    # ニューラル推論の回数の合計


def load_readings(path):
    """
    @brief readings.tsvを読み込む

    Args:
        path: 先頭行がヘッダ (reading, left_context, right_context) のTSVファイル

    Returns:
        Readingのリスト

    Raises:
        ValueError: 列数が3でない行がある場合
    """
    items = []
    with open(path, encoding="utf-8") as f:
        lines = [line.rstrip("\n") for line in f if line.strip()]
    for number, line in enumerate(lines[1:], 2):
        columns = line.split("\t")
        if len(columns) != 3:
            raise ValueError(f"{path}:{number}: 列数が3ではありません")
        items.append(Reading(*columns))
    return items


def summarize(events, first_seq):
    """
    @brief 証跡のうち計測対象の候補生成だけを集計する

    Args:
        events: 証跡のJSONを辞書にしたリスト
        first_seq: 集計を始める通番 (慣らしの要求を除くため)

    Returns:
        Summary、集計対象が無い場合はNone
    """
    total = inference = draft = 0.0
    count = inference_count = 0
    for event in events:
        if event.get("type") != "getCandidates" or event.get("seq", 0) < first_seq:
            continue
        stages = event.get("stages", {})
        if "candidate_generation_ms" not in stages:
            continue
        count += 1
        total += stages["candidate_generation_ms"]
        inference += stages.get("zenzai_inference_ms", 0.0)
        draft += stages.get("zenzai_draft_ms", 0.0)
        inference_count += event.get("counters", {}).get("zenzai_inference_count", 0)
    if count == 0 or total <= 0:
        return None
    return Summary(count, total / count, inference / total, (inference + draft) / total, inference_count)


@dataclass
class DetailedSummary:
    """
    @class DetailedSummary
    @brief 1つの組み合わせの集計結果 (report用の分布つき)
    """
    count: int              # 集計した候補生成の回数
    average_ms: float       # 候補生成1回あたりの平均所要時間 (ミリ秒)
    p50_ms: float           # 候補生成1回あたりの所要時間の中央値 (ミリ秒)
    p90_ms: float           # 同、90パーセンタイル (ミリ秒)
    p99_ms: float           # 同、99パーセンタイル (ミリ秒)
    max_ms: float           # 同、最大値 (ミリ秒)
    inference_ratio: float  # 候補生成の合計に対するニューラル推論の合計の比 (0〜1)
    inference_count: int    # ニューラル推論の回数の合計
    values: list            # 候補生成1回ごとの所要時間 (ミリ秒、報告用の生値)
    inference_ms: float = 0.0  # ニューラル推論の所要時間の合計 (ミリ秒)
    fed_tokens: int = 0        # ニューラル推論でモデルへ送ったトークン数の合計


def percentile(values, fraction):
    """
    @brief ソート済みでない数値列からパーセンタイルを線形補間で求める

    Args:
        values: 数値のリスト
        fraction: 0〜1のパーセンタイル (0.5は中央値)

    Returns:
        パーセンタイルの値

    Raises:
        ValueError: valuesが空の場合
    """
    if not values:
        raise ValueError("パーセンタイルを求める値がありません")
    ordered = sorted(values)
    position = (len(ordered) - 1) * min(max(fraction, 0.0), 1.0)
    lower = math.floor(position)
    upper = math.ceil(position)
    return ordered[lower] + (ordered[upper] - ordered[lower]) * (position - lower)


def summarize_detail(events, first_seq):
    """
    @brief 証跡のうち計測対象の候補生成だけを、分布つきで集計する

    Args:
        events: 証跡のJSONを辞書にしたリスト
        first_seq: 集計を始める通番 (慣らしの要求を除くため)

    Returns:
        DetailedSummary、集計対象が無い場合はNone
    """
    values = []
    total = inference = 0.0
    inference_count = fed_tokens = 0
    for event in events:
        if event.get("type") != "getCandidates" or event.get("seq", 0) < first_seq:
            continue
        stages = event.get("stages", {})
        if "candidate_generation_ms" not in stages:
            continue
        values.append(stages["candidate_generation_ms"])
        total += stages["candidate_generation_ms"]
        inference += stages.get("zenzai_inference_ms", 0.0)
        counters = event.get("counters", {})
        inference_count += counters.get("zenzai_inference_count", 0)
        fed_tokens += counters.get("zenzai_fed_tokens", 0)
    if not values or total <= 0:
        return None
    return DetailedSummary(
        count=len(values),
        average_ms=total / len(values),
        p50_ms=percentile(values, 0.50),
        p90_ms=percentile(values, 0.90),
        p99_ms=percentile(values, 0.99),
        max_ms=max(values),
        inference_ratio=inference / total,
        inference_count=inference_count,
        values=values,
        inference_ms=inference,
        fed_tokens=fed_tokens,
    )


def latency_format_cell(summary, with_ratio=True):
    """
    @brief 集計結果を文書の表のセルの形式にする

    Args:
        summary: 集計結果、Noneは計測していないことを表す
        with_ratio: 推論の割合を2行目に添えるかどうか

    Returns:
        約6.4[ms]<br>(約51[%]) の形式の文字列、計測していない場合は -
    """
    if summary is None:
        return "-"
    cell = f"約{summary.average_ms:.1f}[ms]"
    if with_ratio:
        cell += f"<br>(約{summary.inference_ratio * 100:.0f}[%])"
    return cell


def latency_format_table(row_labels, column_labels, cells):
    """
    @brief 文書と同じ形式のMarkdownの表を作る

    Args:
        row_labels: 行の見出し (デバイス)
        column_labels: 列の見出し (モデル)
        cells: (行の見出し, 列の見出し) をキーとするセルの文字列

    Returns:
        Markdownの表の文字列、cellsに無いセルは -
    """
    lines = ["| 構成 | " + " | ".join(column_labels) + " |",
             "|:---|" + "---:|" * len(column_labels)]
    for row in row_labels:
        values = [cells.get((row, column), "-") for column in column_labels]
        lines.append(f"| {row} | " + " | ".join(values) + " |")
    return "\n".join(lines)


def latency_configure(server, args, model_path, device):
    """
    @brief latencyの計測条件を設定して適用する

    右文脈と誤字訂正を有効にし、条件付けの話題・文体・好みを指定する

    Args:
        server: 起動済みのServer
        args: コマンドライン引数
        model_path: モデルのパス、Noneの場合はZenzaiを無効にする
        device: 推論に使うデバイス名 (CPU、Vulkan0等)
    """
    config, profile = base_config(server, args.infer_limit, model_path, device)
    profile.zenzai_contextual_mode = True
    profile.zenzai_right_context = True
    profile.zenzai_alignment_separator = False
    profile.zenzai_topic = args.topic
    profile.zenzai_style = args.style
    profile.zenzai_preference = args.preference
    profile.use_rich_candidates = False
    profile.use_typo_correction = True
    server.set_config(config)


def latency_type_reading(server, item, interval_sec):
    """
    @brief 読みを1文字ずつ入力し、打鍵ごとの候補生成と最後の通常変換を要求する

    Args:
        server: 起動済みのServer
        item: 入力する読み
        interval_sec: 打鍵の間隔 (秒)
    """
    pb = server.pb
    request = pb.RequestEnvelope()
    request.new_composing_text.SetInParent()
    server.call(request)
    if item.left or item.right:
        request = pb.RequestEnvelope()
        request.set_context.context = item.left + item.right
        # カーソル位置はUnicodeのコードポイント数で指定する (Pythonのlenと同じ数え方)
        request.set_context.anchor = len(item.left)
        server.call(request)
    for char in item.reading:
        started = time.monotonic()
        request = pb.RequestEnvelope()
        request.input_char.text = char
        server.call(request)
        request = pb.RequestEnvelope()
        request.get_candidates.is_suggest = True
        server.call(request)
        time.sleep(max(0.0, interval_sec - (time.monotonic() - started)))
    request = pb.RequestEnvelope()
    request.get_candidates.is_suggest = False
    server.call(request)


def latency_run_one(pb, args, server_path, readings, model_path, device, root, extra_env=None, detailed=False):
    """
    @brief 1つの組み合わせについて、サーバを起動して計測する

    Args:
        pb: 生成したbase_pb2モジュール
        args: コマンドライン引数
        server_path: hazkey-serverの実行ファイル
        readings: 入力する読みのリスト
        model_path: モデルのパス、NoneはZenzai OFF
        device: 推論に使うデバイス名
        root: この組み合わせ用の一時ルート
        extra_env: サーバへ追加で渡す環境変数の辞書、Noneの場合は追加しない
        detailed: 分布つきのDetailedSummaryで集計するかどうか

    Returns:
        (SummaryまたはDetailedSummary、問題の説明) の組、計測に成功した場合の説明はNone
    """
    try:
        server = Server(pb, server_path, args.lib_dir, args.dictionary, root, extra_env=extra_env)
    except RuntimeError as error:
        return None, str(error)
    try:
        latency_configure(server, args, model_path, device)
        interval = args.interval_ms / 1000
        for item in readings[:args.warmup]:
            latency_type_reading(server, item, interval)
        first_seq = server.last_seq() + 1
        for item in readings:
            latency_type_reading(server, item, interval)
    finally:
        server.stop()
    if model_path is not None:
        problem = check_model_loaded(server.log_path, device)
        if problem is not None:
            return None, f"{problem} (ログ : {server.log_path})"
    events = read_events(server.perf_path)
    summary = summarize_detail(events, first_seq) if detailed else summarize(events, first_seq)
    if summary is None:
        return None, "候補生成の証跡がありません"
    if model_path is not None and summary.inference_count == 0:
        return None, "ニューラル推論が1回も行われていません"
    return summary, None


def latency_main(args):
    """
    @brief latencyを実行し、文書と同じ形式の表を標準出力へ書く

    Args:
        args: コマンドライン引数

    Returns:
        終了コード (0 = 計測成功、1 = 失敗した組み合わせがある、2 = 準備の失敗)
    """
    work_dir = tempfile.mkdtemp(prefix="hzlat-")
    failed = False
    try:
        server_path = resolve_installation(args, work_dir, build_first=True)
        if server_path is None:
            return 2
        readings = load_readings(args.readings)
        if args.limit > 0:
            readings = readings[:args.limit]

        models = resolve_models(args, LATENCY_MODELS)
        if not models:
            print("計測できるモデルがありません", file=sys.stderr)
            return 2

        warn_high_load()

        try:
            pb = load_protocol(os.path.join(work_dir, "protocol"))
        except (RuntimeError, subprocess.CalledProcessError) as error:
            print(error, file=sys.stderr)
            return 2

        try:
            devices, available = select_devices(pb, args, server_path, work_dir)
        except RuntimeError as error:
            print(f"デバイスの確認に失敗しました : {error}", file=sys.stderr)
            failed = True
            return 2

        cells = {}
        row_labels = []
        run_number = 0
        summary = None
        for device in devices:
            label = device_label(device, available)
            row_labels.append(label)
            for model_label, model_path in models:
                # UNIXソケットのパスは長さに上限があるため、一時ルートの名前は短い通番にする
                run_number += 1
                root = os.path.join(work_dir, str(run_number))
                print(f"計測中 : {device} / {model_label}", file=sys.stderr)
                summary, problem = latency_run_one(pb, args, server_path, readings, model_path, device, root)
                if problem is not None:
                    print(f"  失敗 : {problem}", file=sys.stderr)
                    failed = True
                cells[(label, model_label)] = latency_format_cell(summary)

        print(latency_format_table(row_labels, [label for label, _ in models], cells))
        if not args.no_baseline:
            summary, problem = latency_run_one(pb, args, server_path, readings, None, "CPU",
                                               os.path.join(work_dir, "off"))
            if problem is not None:
                print(f"Zenzai OFFの計測に失敗 : {problem}", file=sys.stderr)
                failed = True
            else:
                print(f"\nZenzai OFF : {latency_format_cell(summary, with_ratio=False)}")
        if summary is not None:
            print(f"\n読み{len(readings)}件、候補生成{summary.count}回の平均", file=sys.stderr)
    finally:
        # 失敗した時は、案内したログを読めるように残す
        if args.keep or failed:
            print(f"ログと証跡 : {work_dir}", file=sys.stderr)
        else:
            shutil.rmtree(work_dir, ignore_errors=True)
    return 1 if failed else 0


# long-reading : 長い読みを一括入力した後の通常変換1回の所要時間
# 同じサーバで同じ読みを再変換すると前回の結果が再利用されて速くなるため、試行・デバイス・モデルごとに新しいサーバを起動する


def load_long_readings(path):
    """
    @brief long_readings.tsvを読み込む

    Args:
        path: 先頭行がヘッダ (reading, expected) のTSVファイル

    Returns:
        (読み, 期待する変換結果) のリスト

    Raises:
        ValueError: ヘッダが無い、または列数が2でない行がある場合
    """
    with open(path, encoding="utf-8") as f:
        lines = [line.rstrip("\n") for line in f if line.strip()]
    if not lines or lines[0].split("\t") != ["reading", "expected"]:
        raise ValueError(f"{path}:1: ヘッダ行 (reading<TAB>expected) がありません")
    items = []
    for number, line in enumerate(lines[1:], 2):
        columns = line.split("\t")
        if len(columns) != 2 or not columns[0]:
            raise ValueError(f"{path}:{number}: 列数が2ではありません")
        items.append((columns[0], columns[1]))
    return items


def median_by_reading(results):
    """
    @brief 読みごとに、試行の候補生成の所要時間の中央値を求める

    Args:
        results: reading (読み) と gen_ms (候補生成の所要時間) を持つ辞書のリスト

    Returns:
        読みをキー、中央値 (ミリ秒) を値とする辞書、所要時間が無い読みは含まない
    """
    grouped = {}
    for result in results:
        if result.get("gen_ms") is not None:
            grouped.setdefault(result["reading"], []).append(result["gen_ms"])
    return {reading: statistics.median(values) for reading, values in grouped.items()}


def long_format_table(readings, column_labels, medians):
    """
    @brief 読みの文字数ごとの行を持つMarkdownの表を作る

    Args:
        readings: 表に載せる読みのリスト (文字数の昇順に並べる)
        column_labels: 列の見出し (モデル)
        medians: 列の見出しをキー、{読み: 中央値 (ミリ秒)} を値とする辞書

    Returns:
        Markdownの表の文字列、計測していないセルは -
    """
    lines = [f"| {LONG_LENGTH_HEADER} | " + " | ".join(column_labels) + " |",
             "|---:|" + "---:|" * len(column_labels)]
    for reading in sorted(readings, key=lambda text: (len(text), text)):
        cells = []
        for column in column_labels:
            value = medians.get(column, {}).get(reading)
            cells.append("-" if value is None else f"約{value:.1f}[ms]")
        lines.append(f"| {len(reading)} | " + " | ".join(cells) + " |")
    return "\n".join(lines)


def long_configure(server, args, model_path, device):
    """
    @brief long-readingの計測条件を設定して適用する

    文脈・条件付け・既定OFFの機能を全て無効にして、読みの長さだけが所要時間に効くようにする

    Args:
        server: 起動済みのServer
        args: コマンドライン引数
        model_path: モデルのパス、Noneの場合はZenzaiを無効にする
        device: 推論に使うデバイス名 (CPU、Vulkan0等)
    """
    config, profile = base_config(server, args.infer_limit, model_path, device)
    profile.zenzai_contextual_mode = False
    profile.zenzai_topic = ""
    profile.zenzai_style = ""
    profile.zenzai_preference = ""
    for name in LONG_DISABLED_FEATURES:
        setattr(profile, name, False)
    profile.special_conversion_mode.symbol = False
    server.set_config(config)


def long_convert(server, reading):
    """
    @brief 読みを一括入力して通常変換を1回要求し、証跡から所要時間を取り出す

    Args:
        server: 起動済みのServer
        reading: 入力する読み

    Returns:
        gen_ms (候補生成)、inference_ms (ニューラル推論)、inference_count (推論回数)、top (先頭候補) を持つ辞書

    Raises:
        RuntimeError: 通常変換の証跡が記録されなかった場合
    """
    pb = server.pb
    request = pb.RequestEnvelope()
    request.new_composing_text.SetInParent()
    server.call(request)
    for char in reading:
        request = pb.RequestEnvelope()
        request.input_char.text = char
        server.call(request)
    first_seq = server.last_seq()
    request = pb.RequestEnvelope()
    request.get_candidates.is_suggest = False
    response = server.call(request)
    events = [event for event in read_events(server.perf_path)
              if event.get("seq", 0) > first_seq and event.get("type") == "getCandidates"]
    if not events:
        raise RuntimeError("候補生成の証跡がありません")
    stages = events[-1].get("stages", {})
    candidates = response.candidates.candidates
    return {
        "gen_ms": stages.get("candidate_generation_ms"),
        "inference_ms": stages.get("zenzai_inference_ms", 0.0),
        "inference_count": events[-1].get("counters", {}).get("zenzai_inference_count", 0),
        "top": candidates[0].text if len(candidates) else "",
    }


def long_run_one(pb, args, server_path, readings, model_path, device, root):
    """
    @brief 1つの組み合わせの1試行について、サーバを起動して全ての読みを計測する

    Args:
        pb: 生成したbase_pb2モジュール
        args: コマンドライン引数
        server_path: hazkey-serverの実行ファイル
        readings: (読み, 期待する変換結果) のリスト
        model_path: モデルのパス、NoneはZenzai OFF
        device: 推論に使うデバイス名
        root: この試行用の一時ルート

    Returns:
        (読みごとの結果のリスト、問題の説明) の組、計測に成功した場合の説明はNone
    """
    try:
        server = Server(pb, server_path, args.lib_dir, args.dictionary, root)
    except RuntimeError as error:
        return [], str(error)
    results = []
    try:
        long_configure(server, args, model_path, device)
        for warmup in LONG_WARMUP_READINGS:
            long_convert(server, warmup)
        for reading, expected in readings:
            result = long_convert(server, reading)
            result.update({"reading": reading, "expected": expected})
            results.append(result)
    except RuntimeError as error:
        return [], f"{error} (ログ : {server.log_path})"
    finally:
        server.stop()
    if model_path is not None:
        problem = check_model_loaded(server.log_path, device)
        if problem is not None:
            return [], f"{problem} (ログ : {server.log_path})"
        if all(result["inference_count"] == 0 for result in results):
            return [], "ニューラル推論が1回も行われていません"
    return results, None


def long_main(args):
    """
    @brief long-readingを実行し、デバイスごとのMarkdownの表を標準出力へ書く

    Args:
        args: コマンドライン引数

    Returns:
        終了コード (0 = 計測成功、1 = 失敗した組み合わせがある、2 = 準備の失敗)
    """
    work_dir = tempfile.mkdtemp(prefix="hzlong-")
    failed = False
    all_results = []
    try:
        server_path = resolve_installation(args, work_dir, build_first=True)
        if server_path is None:
            return 2
        try:
            readings = load_long_readings(args.readings)
        except (OSError, ValueError) as error:
            print(error, file=sys.stderr)
            return 2
        if not readings:
            print("計測する読みがありません", file=sys.stderr)
            return 2
        models = resolve_models(args, LONG_MODELS)
        if not models:
            print("計測できるモデルがありません", file=sys.stderr)
            return 2

        warn_high_load()

        try:
            pb = load_protocol(os.path.join(work_dir, "protocol"))
        except (RuntimeError, subprocess.CalledProcessError) as error:
            print(error, file=sys.stderr)
            return 2
        try:
            devices, available = select_devices(pb, args, server_path, work_dir)
        except RuntimeError as error:
            print(f"デバイスの確認に失敗しました : {error}", file=sys.stderr)
            failed = True
            return 2

        # 計測する構成 (表示用のデバイス名、デバイス、列の見出し、モデルのパス)
        plan = []
        for device in devices:
            label = device_label(device, available)
            for model_label, model_path in models:
                plan.append((label, device, model_label, model_path))
            if device == "CPU" and not args.no_baseline:
                plan.append((label, device, BASELINE_LABEL, None))

        run_number = 0
        for run in range(1, args.runs + 1):
            for label, device, column, model_path in plan:
                # UNIXソケットのパスは長さに上限があるため、一時ルートの名前は短い通番にする
                run_number += 1
                print(f"計測中 : 試行{run}/{args.runs} {device} / {column}", file=sys.stderr)
                results, problem = long_run_one(pb, args, server_path, readings, model_path, device,
                                                os.path.join(work_dir, str(run_number)))
                if problem is not None:
                    print(f"  失敗 : {problem}", file=sys.stderr)
                    failed = True
                    continue
                for result in results:
                    top_state = "一致" if result["top"] == result["expected"] else "不一致"
                    print(f"  {len(result['reading'])}文字 gen={result['gen_ms']:.1f}[ms] "
                          f"推論{result['inference_count']}回 {top_state} {result['top']}", file=sys.stderr)
                    result.update({"run": run, "device": device, "model": column})
                    all_results.append(result)

        reading_texts = [reading for reading, _ in readings]
        for device in devices:
            label = device_label(device, available)
            columns = [model_label for model_label, _ in models]
            # Zenzai OFFはCPUの表の最後の列にする
            if device == "CPU" and not args.no_baseline:
                columns.append(BASELINE_LABEL)
            medians = {column: median_by_reading([r for r in all_results
                                                  if r["device"] == device and r["model"] == column])
                       for column in columns}
            print(f"**{label}**\n")
            print(long_format_table(reading_texts, columns, medians))
            print()
        if args.json:
            with open(args.json, "w", encoding="utf-8") as f:
                json.dump(all_results, f, ensure_ascii=False, indent=1)
    finally:
        # 失敗した時は、案内したログを読めるように残す
        if args.keep or failed:
            print(f"ログと証跡 : {work_dir}", file=sys.stderr)
        else:
            shutil.rmtree(work_dir, ignore_errors=True)
    return 1 if failed else 0


# cpu-decode : CPUの命令セットごとの1回の復号の時間
# docs/neural-conversion.mdの表「CPU: 1回の復号の目安」と同じ形式の表を作る
# 実行CPUが対応しない命令セットは計測せず、セルを - にして理由を表の下に注記する
# ビルド済みのlibggml-cpu-<variant>.soが必要になる (GGML_CPU_ALL_VARIANTS=ONでビルドする)


@dataclass
class BenchRow:
    """
    @class BenchRow
    @brief hazkey-decode-benchのTSV 1行分の計測結果
    """

    model: str         # ggufのファイル名
    device: str        # 計測したデバイス名
    tokens: int        # 1回の復号で処理したトークン数
    logits: str        # 実際に使った値 (lastまたはall)
    median_ms: float   # 中央値 (ミリ秒)
    p90_ms: float      # 90パーセンタイル (ミリ秒)
    min_ms: float      # 最小値 (ミリ秒)
    mean_ms: float     # 平均値 (ミリ秒)
    iters: int         # 計測回数


@dataclass
class CellResult:
    """
    @class CellResult
    @brief 表の1セル分の結果 (計測値、または計測できなかった理由)
    """

    medians: Optional[Tuple[float, ...]] = None  # DECODE_TOKEN_COUNTSと同じ並びの中央値 (ミリ秒)
    note: str = ""                               # mediansがNoneのときの理由


@dataclass
class TableData:
    """
    @class TableData
    @brief 表全体の結果
    """

    cells: Dict[Tuple[str, str], CellResult] = field(default_factory=dict)  # (行見出し, 列見出し) から結果への辞書


def parse_bench_tsv(text: str) -> List[BenchRow]:
    """
    @brief hazkey-decode-benchの標準出力 (TSV) を行ごとに解釈する

    ヘッダ行 ([#]で始まる行)、空行、列数が合わない行 (混入したログ) は読み飛ばす

    Args:
        text: hazkey-decode-benchの標準出力

    Returns:
        計測結果の行のリスト

    Raises:
        ValueError: 列数が合う行に、数値として解釈できない値がある場合
    """
    rows: List[BenchRow] = []
    for line in text.splitlines():
        if not line or line.startswith("#"):
            continue
        fields = line.split("\t")
        if len(fields) != TSV_COLUMNS:
            continue
        try:
            rows.append(
                BenchRow(
                    model=fields[0],
                    device=fields[1],
                    tokens=int(fields[2]),
                    logits=fields[3],
                    median_ms=float(fields[4]),
                    p90_ms=float(fields[5]),
                    min_ms=float(fields[6]),
                    mean_ms=float(fields[7]),
                    iters=int(fields[8]),
                )
            )
        except ValueError as e:
            raise ValueError(f"TSVの行を解釈できません: {line!r}") from e
    return rows


def select_medians(rows: Sequence[BenchRow],
                   token_counts: Sequence[int] = DECODE_TOKEN_COUNTS) -> Optional[Tuple[float, ...]]:
    """
    @brief 指定したトークン数ごとの中央値を取り出す

    Args:
        rows: parse_bench_tsvの結果
        token_counts: 取り出すトークン数

    Returns:
        token_countsと同じ並びの中央値 (ミリ秒)、1つでも欠けていればNone
    """
    by_tokens = {row.tokens: row.median_ms for row in rows}
    if any(count not in by_tokens for count in token_counts):
        return None
    return tuple(by_tokens[count] for count in token_counts)


def decode_format_cell(result: CellResult) -> str:
    """
    @brief 表のセルの文字列を作る

    Args:
        result: セルの結果

    Returns:
        1.5 / 4.4[ms] の形式の文字列、計測できなかったセルは -
    """
    if result.medians is None:
        return "-"
    return " / ".join(f"{value:.1f}" for value in result.medians) + "[ms]"


def decode_format_table(
    models: Sequence[str],
    variants: Sequence[str],
    table: TableData,
    token_counts: Sequence[int] = DECODE_TOKEN_COUNTS,
) -> str:
    """
    @brief docs/neural-conversion.mdと同じ形式のMarkdownの表と注記を作る

    Args:
        models: 行の見出し
        variants: 列の見出し
        table: 表全体の結果
        token_counts: 左上の見出しに書くトークン数

    Returns:
        Markdownの表の文字列、計測できなかったセルがあれば表の下に理由を箇条書きで付ける
    """
    corner = "モデル (" + " / ".join(f"{count}トークン" for count in token_counts) + ")"
    lines = [
        "| " + " | ".join([corner, *variants]) + " |",
        "|:---" + "|---:" * len(variants) + "|",
    ]
    notes: List[str] = []
    for model in models:
        cells = []
        for variant in variants:
            result = table.cells.get((model, variant), CellResult(note="未計測"))
            cells.append(decode_format_cell(result))
            if result.medians is None:
                notes.append(f"{model} / {variant}: {result.note}")
        lines.append("| " + " | ".join([model, *cells]) + " |")
    if notes:
        lines.append("")
        lines.append("計測できなかったセル:")
        lines.extend(f"- {note}" for note in notes)
    return "\n".join(lines)


def default_bench_path() -> str:
    """
    @brief hazkey-decode-benchの既定の場所を決める

    Returns:
        PATH上にあればそのパス、無ければ製品ルートのbuild/bin配下のパス
    """
    found = shutil.which(BENCH_NAME)
    if found:
        return found
    return str(Path(__file__).resolve().parents[2] / "build" / "bin" / BENCH_NAME)


def run_variant(
    bench: Path,
    variant_lib: Path,
    model_path: Path,
    threads: int,
    iters: int,
    logits: str,
) -> CellResult:
    """
    @brief CPUバリアントを1つに固定して、1モデルを計測する

    ggmlはlibdir内のlibggml-cpu-*.soから最高スコアのものを選ぶため、
    一時ディレクトリに対象バリアントのシンボリックリンクだけを置いて選択を固定する
    libllamaとlibggmlは実行ファイルのRUNPATHで解決されるため、一時ディレクトリには置かない

    Args:
        bench: hazkey-decode-benchのパス
        variant_lib: libggml-cpu-<variant>.soのパス
        model_path: ggufのパス
        threads: 推論スレッド数
        iters: 計測回数
        logits: auto、last、allのいずれか (autoはhazkey-decode-benchがモデルに合わせて選ぶ)

    Returns:
        計測結果、計測できなかった場合は理由を添えた結果
    """
    with tempfile.TemporaryDirectory(prefix="hazkey-cpu-variant-") as tmp:
        os.symlink(variant_lib.resolve(), Path(tmp) / variant_lib.name)
        command = [
            str(bench),
            "--quiet",
            "--libdir", tmp,
            "--tokens", ",".join(str(count) for count in DECODE_TOKEN_COUNTS),
            "--threads", str(threads),
            "--iters", str(iters),
            "--logits", logits,
            str(model_path),
        ]
        try:
            proc = subprocess.run(command, capture_output=True, text=True, check=False)
        except OSError as e:
            return CellResult(note=f"{BENCH_NAME}を実行できません: {e}")
    if proc.returncode == EXIT_UNSUPPORTED:
        return CellResult(note="このCPUは非対応のため計測していません")
    if proc.returncode != 0:
        detail = proc.stderr.strip().splitlines()[-1] if proc.stderr.strip() else "詳細なし"
        return CellResult(note=f"{BENCH_NAME}が終了コード{proc.returncode}で失敗しました ({detail})")
    try:
        medians = select_medians(parse_bench_tsv(proc.stdout))
    except ValueError as e:
        return CellResult(note=str(e))
    if medians is None:
        return CellResult(note="計測結果に必要なトークン数の行がありません")
    return CellResult(medians=medians)


def decode_build_table(
    bench: Path,
    bin_dir: Path,
    models_dir: Path,
    threads: int,
    iters: int,
    logits: str,
) -> TableData:
    """
    @brief 全モデルと全命令セットの組み合わせを計測する

    Args:
        bench: hazkey-decode-benchのパス
        bin_dir: libggml-cpu-<variant>.soがあるディレクトリ
        models_dir: ggufがあるディレクトリ
        threads: 推論スレッド数
        iters: 計測回数
        logits: auto、last、allのいずれか (autoはhazkey-decode-benchがモデルに合わせて選ぶ)

    Returns:
        表全体の結果
    """
    table = TableData()
    for model_label, model_file in DECODE_MODELS:
        model_path = models_dir / model_file
        for variant_label, variant in DECODE_VARIANTS:
            key = (model_label, variant_label)
            variant_lib = bin_dir / f"libggml-cpu-{variant}.so"
            if not model_path.is_file():
                table.cells[key] = CellResult(note=f"モデルがありません ({model_path})")
            elif not variant_lib.is_file():
                table.cells[key] = CellResult(note=f"{variant_lib.name}がありません ({bin_dir})")
            else:
                print(f"計測中: {model_label} / {variant_label}", file=sys.stderr)
                table.cells[key] = run_variant(bench, variant_lib, model_path, threads, iters, logits)
    return table


def decode_main(args) -> int:
    """
    @brief cpu-decodeを実行し、表を標準出力へ書く

    Args:
        args: コマンドライン引数

    Returns:
        終了コード (0 = 1セル以上計測できた、1 = hazkey-decode-benchが無い、または全セルが失敗)
    """
    bench = Path(args.bench).expanduser()
    if not bench.is_file():
        print(f"{BENCH_NAME}が見つかりません: {bench} (ninja {BENCH_NAME}で作成するか--benchで指定してください)", file=sys.stderr)
        return 1
    bin_dir = Path(args.bin_dir).expanduser() if args.bin_dir else bench.resolve().parent
    models_dir = Path(args.models_dir).expanduser()

    warn_high_load()

    table = decode_build_table(bench, bin_dir, models_dir, args.threads, args.iters, args.logits)
    print(decode_format_table([m for m, _ in DECODE_MODELS], [v for v, _ in DECODE_VARIANTS], table))
    return 0 if any(result.medians is not None for result in table.cells.values()) else 1


# report : インストール済みの環境を自動検出して計測し、GitHub issueへ貼れるレポートにまとめる


@dataclass
class ReportRun:
    """
    @class ReportRun
    @brief reportの1つの計測 (モデルとデバイスと融合の有無)
    """
    row: str                                    # 表の行の見出し (デバイスと融合)
    model: str                                  # 表の列の見出し (モデル)
    device: str                                 # 推論に使うデバイス名
    fusion: str                                 # 融合の状態 (CPU / 融合あり / 融合OFF)
    model_path: str                             # モデルのパス
    extra_env: Dict[str, str] = field(default_factory=dict)  # サーバへ追加で渡す環境変数
    summary: Optional[DetailedSummary] = None   # 集計結果、失敗した場合はNone
    problem: Optional[str] = None               # 失敗の原因、成功した場合はNone
    log_path: Optional[str] = None              # サーバのログのパス (失敗時のみ)
    log_tail: Optional[List[str]] = None        # 失敗した場合のサーバのログの末尾
    clock_before: Optional[Dict[str, float]] = None  # 計測開始前のCPUとGPUのクロック (MHz)
    clock_after: Optional[Dict[str, float]] = None   # 計測終了後のCPUとGPUのクロック (MHz)


def sanitize_text(text, home=None, user=None):
    """
    @brief 文字列からホームディレクトリ・ユーザー名・ホスト名を伏せ字にする

    Args:
        text: 伏せ字にする文字列
        home: ホームディレクトリ、Noneの場合はos.path.expanduser("~")
        user: ユーザー名、Noneの場合はgetpass.getuser()

    Returns:
        伏せ字にした文字列、NoneはNoneのまま
    """
    if text is None:
        return None
    result = str(text)
    home = home or os.path.expanduser("~")
    try:
        user = user or getpass.getuser()
    except (KeyError, OSError):
        user = ""
    host = socket.gethostname()
    tokens = [(home, "<HOME>"), ("$HOME", "<HOME>"), (user, "<USER>")]
    if len(host) > 3 and host.casefold() not in ("localhost", "localhost.localdomain"):
        tokens.append((host, "<HOST>"))
    for token, replacement in tokens:
        if token:
            result = result.replace(token, replacement)
    return result


def sanitize_data(value, home=None, user=None):
    """
    @brief 辞書・リスト・文字列の全要素を、ホームディレクトリとユーザー名の伏せ字にする

    Args:
        value: 伏せ字にする値
        home: ホームディレクトリ、Noneの場合はos.path.expanduser("~")
        user: ユーザー名、Noneの場合はgetpass.getuser()

    Returns:
        伏せ字にした値 (辞書とリストは新しいオブジェクト)
    """
    if isinstance(value, dict):
        return {key: sanitize_data(item, home, user) for key, item in value.items()}
    if isinstance(value, (list, tuple)):
        return [sanitize_data(item, home, user) for item in value]
    if isinstance(value, str):
        return sanitize_text(value, home, user)
    return value


def first_existing(paths, is_directory=False):
    """
    @brief 候補のパスのうち、最初に実在するものを返す

    Args:
        paths: 候補のパスのリスト
        is_directory: Trueの場合はディレクトリを探す (既定はファイル)

    Returns:
        最初に実在したパス、見つからない場合はNone
    """
    check = os.path.isdir if is_directory else os.path.isfile
    for path in paths:
        if check(path):
            return path
    return None


def build_dir_of(server_path):
    """
    @brief ビルドツリーのサーバから、CMakeのビルドディレクトリを求める

    Args:
        server_path: hazkey-serverの実行ファイル

    Returns:
        ビルドディレクトリ、ビルドツリーのサーバでない場合はNone
    """
    path = os.path.abspath(server_path)
    marker = os.sep + os.path.join("hazkey-server", "swift-build") + os.sep
    index = path.rfind(marker)
    return path[:index] if index > 0 else None


def install_prefix_of(server_path):
    """
    @brief インストール済みのサーバから、インストール先 (<prefix>) を求める

    サーバは<prefix>/lib64/hazkey-community/、<prefix>/lib/hazkey-community/、
    <prefix>/lib/<multiarch>/hazkey-community/のいずれかに置かれる

    Args:
        server_path: hazkey-serverの実行ファイル

    Returns:
        インストール先、インストール済みの配置でない場合はNone
    """
    server_dir = os.path.dirname(os.path.abspath(server_path))
    if os.path.basename(server_dir) != "hazkey-community":
        return None
    lib_dir = os.path.dirname(server_dir)
    parent = os.path.dirname(lib_dir)
    if os.path.basename(lib_dir) not in ("lib", "lib64") and os.path.basename(parent) == "lib":
        return os.path.dirname(parent)
    return parent


def installed_server_candidates(prefixes):
    """
    @brief インストール先ごとに、サーバの実行ファイルの候補を返す

    Args:
        prefixes: インストール先のリスト

    Returns:
        候補のパスのリスト (存在しないものも含む)
    """
    candidates = []
    for prefix in prefixes:
        for lib_dir in INSTALL_LIB_DIRS:
            pattern = os.path.join(prefix, lib_dir, "hazkey-community")
            # インストール先の名前の[]をglobの文字クラスとして解釈させない
            matches = sorted(glob.glob(os.path.join(glob.escape(prefix), lib_dir, "hazkey-community")))
            for directory in matches or [pattern]:
                candidates.append(os.path.join(directory, "hazkey-community-server"))
    return candidates


def server_candidates(args, build_first):
    """
    @brief 探すhazkey-serverの候補を優先順に返す

    Args:
        args: コマンドライン引数
        build_first: --build-dirを省略した時も、ソースツリーのbuild/を最初に探す場合はTrue

    Returns:
        候補のパスのリスト (存在しないものも含む)
    """
    if args.server:
        return [os.path.abspath(os.path.expanduser(args.server))]
    if args.build_dir:
        # 指定したビルドに無ければ、インストール済みのサーバへは進まずに失敗させる
        build_dir = os.path.abspath(os.path.expanduser(args.build_dir))
        found = find_server(build_dir)
        return [found or os.path.join(build_dir, "hazkey-server", "swift-build", "release", "hazkey-server")]
    if args.prefix:
        return installed_server_candidates([os.path.abspath(os.path.expanduser(args.prefix))])
    candidates = []
    if build_first:
        found = find_server(DEFAULT_BUILD_DIR)
        if found:
            candidates.append(os.path.abspath(found))
    return candidates + installed_server_candidates(INSTALL_PREFIXES)


def dictionary_candidates(args, server_path):
    """
    @brief 探す変換辞書のディレクトリの候補を優先順に返す

    サーバと同じインストール先 (ビルドツリーのサーバはソースツリー) の辞書だけを使う
    別の辞書は計測条件が変わるため、--dictionaryで明示した場合に限る

    Args:
        args: コマンドライン引数
        server_path: hazkey-serverの実行ファイル

    Returns:
        候補のパスのリスト (存在しないものも含む)
    """
    if args.dictionary:
        return [os.path.expanduser(args.dictionary)]
    if build_dir_of(server_path):
        return [SOURCE_DICTIONARY]
    prefix = install_prefix_of(server_path)
    return [os.path.join(prefix, INSTALL_DICTIONARY)] if prefix else []


def flatten_lib_dir(libllama_dir, target):
    """
    @brief libllamaの共有ライブラリとバックエンドを、1つのディレクトリへsymlinkで集める

    ServerはLD_LIBRARY_PATHとGGML_BACKEND_DIRに同じディレクトリを渡すため、平坦化してから渡す
    インストール済みの配置はlibllama/とlibllama/backends/に分かれている

    Args:
        libllama_dir: libllama/のディレクトリ
        target: symlinkを作るディレクトリ (無ければ作る)

    Returns:
        作ったsymlinkの数
    """
    os.makedirs(target, exist_ok=True)
    links = {}
    for directory in (libllama_dir, os.path.join(libllama_dir, "backends")):
        if not os.path.isdir(directory):
            continue
        for name in sorted(os.listdir(directory)):
            source = os.path.join(directory, name)
            if os.path.isdir(source) or not os.path.exists(source):
                continue
            destination = os.path.join(target, name)
            if name not in links and not os.path.lexists(destination):
                os.symlink(source, destination)
                links[name] = source
    return len(links)


def has_llama_libs(directory):
    """
    @brief llama.cppの共有ライブラリがディレクトリの直下にあるかを返す

    Args:
        directory: 調べるディレクトリ

    Returns:
        libggmlかlibllamaの共有ライブラリがあればTrue
    """
    escaped = glob.escape(directory)
    return bool(glob.glob(os.path.join(escaped, "libggml*.so*")) or glob.glob(os.path.join(escaped, "libllama.so*")))


def resolve_lib_dir(args, server_path, work_dir):
    """
    @brief llama.cppの共有ライブラリのディレクトリを決める

    Args:
        args: コマンドライン引数
        server_path: hazkey-serverの実行ファイル
        work_dir: 一時ルートの親ディレクトリ

    Returns:
        共有ライブラリのディレクトリ、見つからない場合はNone
    """
    if args.lib_dir:
        path = os.path.expanduser(args.lib_dir)
        return path if os.path.isdir(path) else None
    # 選んだサーバに対応する共有ライブラリだけを使う
    build_dir = build_dir_of(server_path)
    if build_dir:
        build_bin = os.path.join(build_dir, "bin")
        return build_bin if has_llama_libs(build_bin) else None
    server_dir = os.path.dirname(os.path.abspath(server_path))
    if has_llama_libs(server_dir):
        return server_dir
    libllama = os.path.join(server_dir, "libllama")
    if os.path.isdir(libllama):
        target = os.path.join(work_dir, "lib")
        flatten_lib_dir(libllama, target)
        return target
    return None


def resolve_installation(args, work_dir, build_first):
    """
    @brief 計測に使うサーバ・変換辞書・共有ライブラリを決める

    決めた変換辞書と共有ライブラリは、args.dictionaryとargs.lib_dirへ設定する

    Args:
        args: コマンドライン引数
        work_dir: 一時ルートの親ディレクトリ
        build_first: --build-dirを省略した時も、ソースツリーのbuild/を最初に探す場合はTrue

    Returns:
        サーバの実行ファイル、見つからない場合は標準エラーへ書いてNone
    """
    candidates = server_candidates(args, build_first)
    server_path = first_existing(candidates)
    if server_path is None:
        print("hazkey-serverが見つかりません", file=sys.stderr)
        for candidate in candidates:
            print(f"  探した場所 : {sanitize_text(candidate)}", file=sys.stderr)
        print("--prefix (インストール先)、--build-dir (ビルドディレクトリ)、--server のいずれかを指定してください",
              file=sys.stderr)
        return None
    candidates = dictionary_candidates(args, server_path)
    dictionary = first_existing(candidates, is_directory=True)
    if dictionary is None:
        print("変換辞書が見つかりません", file=sys.stderr)
        for candidate in candidates:
            print(f"  探した場所 : {sanitize_text(candidate)}", file=sys.stderr)
        print("--dictionaryで辞書のディレクトリを指定してください", file=sys.stderr)
        return None
    lib_dir = resolve_lib_dir(args, server_path, work_dir)
    if lib_dir is None:
        print("llama.cppの共有ライブラリが見つかりません (--lib-dirで指定してください)", file=sys.stderr)
        return None
    args.dictionary = dictionary
    args.lib_dir = lib_dir
    print(f"hazkey-server : {sanitize_text(server_path)}", file=sys.stderr)
    print(f"辞書 : {sanitize_text(dictionary)}", file=sys.stderr)
    return server_path


def read_vulkan_summary():
    """
    @brief vulkaninfo --summaryからGPUごとの項目を読む

    Returns:
        GPUごとの辞書のリスト、vulkaninfoが無いまたは失敗した場合はNone
    """
    if shutil.which("vulkaninfo") is None:
        return None
    try:
        result = subprocess.run(["vulkaninfo", "--summary"], capture_output=True, text=True, timeout=120)
    except (OSError, subprocess.TimeoutExpired):
        return None
    if result.returncode != 0:
        return None
    return parse_vulkaninfo_summary(result.stdout)


def parse_vulkaninfo_summary(text):
    """
    @brief vulkaninfo --summaryの出力からGPUごとの項目を抜き出す

    Args:
        text: vulkaninfo --summaryの標準出力

    Returns:
        GPUごとの辞書のリスト (gpu, deviceName, deviceID, driverName, driverInfo, apiVersion等)
    """
    entries = []
    current = None
    for line in text.splitlines():
        header = re.match(r"^\s*(GPU\d+):\s*$", line)
        if header:
            current = {"gpu": header.group(1)}
            entries.append(current)
            continue
        item = re.match(r"^\s*(\w+)\s*=\s*(.*?)\s*$", line)
        if current is not None and item:
            current[item.group(1)] = item.group(2)
    return entries


def read_mesa_package_version():
    """
    @brief VulkanドライバのパッケージからMesaの版を読む

    rpmはmesa-vulkan-drivers、無ければmesa-dri-driversを、dpkgはmesa-vulkan-driversを調べる

    Returns:
        版とパッケージ名の文字列、取れない場合はNone
    """
    candidates = []
    for package in ("mesa-vulkan-drivers", "mesa-dri-drivers"):
        candidates.append((["rpm", "-q", "--queryformat", "%{VERSION}-%{RELEASE}", package], package))
    candidates.append((["dpkg-query", "-W", "-f=${Version}", "mesa-vulkan-drivers"], "mesa-vulkan-drivers"))
    for command, package in candidates:
        if shutil.which(command[0]) is None:
            continue
        try:
            result = subprocess.run(command, capture_output=True, text=True, timeout=10)
        except (OSError, subprocess.TimeoutExpired):
            continue
        version = result.stdout.strip()
        if result.returncode == 0 and version:
            return f"{version} ({package})"
    return None


def read_os_pretty_name():
    """
    @brief /etc/os-releaseからOSの名前を読む

    Returns:
        PRETTY_NAMEの値、読めない場合はカーネルのシステム名
    """
    try:
        with open("/etc/os-release", encoding="utf-8") as f:
            for line in f:
                if line.startswith("PRETTY_NAME="):
                    return line.split("=", 1)[1].strip().strip('"') or "不明"
    except OSError:
        pass
    return os.uname().sysname


def format_machine_model(vendor, product):
    """
    @brief DMIのベンダー名と製品名を結合し、汎用のプレースホルダを除く

    Args:
        vendor: sys_vendorの値
        product: product_nameの値

    Returns:
        機種名、どちらも使えない場合は不明
    """
    placeholders = {
        "", "unknown", "none", "n/a", "invalid", "not specified", "not available", "default",
        "to be filled by o.e.m.", "system manufacturer", "system product name", "system version",
        "default string", "o.e.m.",
    }
    parts = []
    for value in (vendor, product):
        text = " ".join((value or "").split())
        if text and text.casefold() not in placeholders:
            parts.append(text)
    return " ".join(parts) if parts else "不明"


def read_machine_model():
    """
    @brief sys_vendorとproduct_nameから機種名を読む

    Returns:
        機種名、読めない場合は不明
    """
    values = []
    for path in ("/sys/class/dmi/id/sys_vendor", "/sys/class/dmi/id/product_name"):
        try:
            with open(path, encoding="utf-8", errors="replace") as f:
                values.append(f.read())
        except OSError:
            values.append("")
    return format_machine_model(*values)


def read_cpu_model():
    """
    @brief /proc/cpuinfoからCPUの名前と論理コア数を読む

    Returns:
        CPUの名前と論理コア数、読めない場合は論理コア数だけ
    """
    model = ""
    try:
        with open("/proc/cpuinfo", encoding="utf-8") as f:
            for line in f:
                if line.startswith("model name") and not model:
                    model = line.split(":", 1)[1].strip()
    except OSError:
        pass
    count = os.cpu_count() or 0
    return f"{model or '不明'} ({count}論理コア)"


def read_memory_gib():
    """
    @brief /proc/meminfoからメモリの総量を読む

    Returns:
        メモリの総量 (GiB、小数1桁)、読めない場合は不明
    """
    try:
        with open("/proc/meminfo", encoding="utf-8") as f:
            for line in f:
                if line.startswith("MemTotal:"):
                    return f"{int(line.split()[1]) / 1024 / 1024:.1f} GiB"
    except (OSError, ValueError, IndexError):
        pass
    return "不明"


def read_power_profile():
    """
    @brief powerprofilesctlから電力プロファイルを読む

    Returns:
        電力プロファイル、コマンドが無いまたは失敗した場合は不明
    """
    if shutil.which("powerprofilesctl") is None:
        return "不明"
    try:
        result = subprocess.run(["powerprofilesctl", "get"], capture_output=True, text=True, timeout=10)
    except (OSError, subprocess.TimeoutExpired):
        return "不明"
    return result.stdout.strip() or "不明"


def read_ac_online():
    """
    @brief /sys/class/power_supplyからAC電源の接続状況を読む

    Returns:
        ACに接続していればTrue、バッテリー駆動ならFalse、ACの情報が無ければNone
    """
    for path in glob.glob("/sys/class/power_supply/*"):
        try:
            with open(os.path.join(path, "type"), encoding="utf-8") as f:
                if f.read().strip() != "Mains":
                    continue
            with open(os.path.join(path, "online"), encoding="utf-8") as f:
                return f.read().strip() == "1"
        except OSError:
            continue
    return None


def read_scaling_governor():
    """
    @brief CPUのscaling_governorを読む

    Returns:
        scaling_governorの値、読めない場合は不明
    """
    try:
        with open("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor", encoding="utf-8") as f:
            return f.read().strip() or "不明"
    except OSError:
        return "不明"


def detect_hazkey_version(server_path):
    """
    @brief インストール済みパッケージからhazkeyのバージョンを調べる

    Args:
        server_path: hazkey-serverの実行ファイル

    Returns:
        バージョン、分からない場合は不明
    """
    def query(command):
        try:
            result = subprocess.run(command, capture_output=True, text=True, timeout=10)
        except (OSError, subprocess.TimeoutExpired):
            return None
        return result.stdout.strip() if result.returncode == 0 and result.stdout.strip() else None

    # 共存する別のインストールの版を載せないため、選んだ実行ファイルを含むパッケージだけを調べる
    path = os.path.realpath(server_path)
    if shutil.which("rpm"):
        version = query(["rpm", "-qf", path, "--queryformat", "%{VERSION}"])
        if version:
            return version
    if shutil.which("dpkg-query"):
        # -Sはパターン検索のため、パスが完全に一致する行の所有パッケージだけを使う
        for line in (query(["dpkg-query", "-S", path]) or "").splitlines():
            packages, separator, owned_path = line.rpartition(": ")
            if not separator or owned_path != path or packages.startswith("diversion "):
                continue
            version = query(["dpkg-query", "-W", "-f=${Version}", packages.split(",")[0].strip()])
            if version:
                return version
    return "不明"


def power_warnings(power_profile, ac_online, loadavg):
    """
    @brief 計測値が大きく変わる条件を警告の文にする

    Args:
        power_profile: 電力プロファイル
        ac_online: ACに接続していればTrue、バッテリー駆動ならFalse、不明ならNone
        loadavg: 負荷平均 (1分)

    Returns:
        警告の文のリスト
    """
    warnings = []
    if ac_online is False:
        warnings.append("バッテリー駆動で計測しています。AC電源に接続すると計測値が安定します")
    if power_profile == "power-saver":
        warnings.append("電力プロファイルがpower-saverです。性能が制限されるため、balancedまたはperformanceを推奨します")
    if loadavg > LOADAVG_WARNING:
        warnings.append(f"負荷平均が{loadavg:.1f}と高いです。ほかの重い処理を止めてから計測してください")
    return warnings


def collect_environment(server_path, devices_text, fallback):
    """
    @brief レポートに載せる環境情報と警告を集める

    Args:
        server_path: hazkey-serverの実行ファイル
        devices_text: 利用できるデバイスの説明
        fallback: GPUの隔離プローブに失敗してCPU専用になっていればTrue

    Returns:
        ((項目名, 値) のリスト、警告の文のリスト)
    """
    power_profile = read_power_profile()
    ac_online = read_ac_online()
    loadavg = os.getloadavg()[0]
    vulkan = read_vulkan_summary()
    infos = []
    if vulkan:
        infos = sorted({entry.get("driverInfo", "") for entry in vulkan if "Mesa" in entry.get("driverInfo", "")})
    mesa = ", ".join(infos) if infos else (read_mesa_package_version() or "不明")
    ac_text = "不明 (ACの情報なし)" if ac_online is None else ("AC接続" if ac_online else "バッテリー駆動")
    rows = [
        ("Hazkey Communityのバージョン", detect_hazkey_version(server_path)),
        ("OS", read_os_pretty_name()),
        ("機種", read_machine_model()),
        ("カーネル", os.uname().release),
        ("CPU", read_cpu_model()),
        ("メモリ", read_memory_gib()),
        ("Python", sys.version.split()[0]),
        ("Mesa", mesa),
        ("電力プロファイル", power_profile),
        ("AC電源", ac_text),
        ("CPUのガバナー", read_scaling_governor()),
        ("負荷平均 (1分)", f"{loadavg:.2f}"),
        ("利用できるデバイス", devices_text),
        ("GPUプローブのフォールバック", "あり (CPUのみで計測)" if fallback else "なし"),
    ]
    if vulkan is None:
        rows.insert(6, ("Vulkan", "vulkaninfo なし"))
    elif not vulkan:
        rows.insert(6, ("Vulkan", "GPUの情報を取得できませんでした"))
    else:
        for entry in vulkan:
            details = ", ".join(part for part in (
                f"deviceID {entry.get('deviceID', '不明')}",
                entry.get("driverName", ""),
                entry.get("driverInfo", ""),
                f"api {entry.get('apiVersion', '不明')}",
            ) if part)
            rows.insert(6, (f"Vulkan {entry.get('gpu', 'GPU')}",
                            f"{entry.get('deviceName', '不明')} ({details})"))
    warnings = power_warnings(power_profile, ac_online, loadavg)
    if fallback:
        warnings.append("GPUのバックエンドの確認に失敗したため、CPUのみで計測しています")
    return rows, warnings


def cpu_clock_stats(frequencies_khz):
    """
    @brief CPUの現在のクロック (kHz) の最大値と平均をMHzで求める

    Args:
        frequencies_khz: CPUごとの現在のクロック (kHz) のリスト

    Returns:
        {"cpu_max_mhz": 最大, "cpu_avg_mhz": 平均} の辞書、値が無い場合は空の辞書
    """
    values = [value / 1000 for value in frequencies_khz if value > 0]
    if not values:
        return {}
    return {"cpu_max_mhz": max(values), "cpu_avg_mhz": sum(values) / len(values)}


def read_cpu_clock_mhz():
    """
    @brief /sysのscaling_cur_freqからCPUの現在のクロックを読む

    Returns:
        cpu_clock_statsの辞書、読めない場合は空の辞書
    """
    frequencies = []
    for path in glob.glob("/sys/devices/system/cpu/cpu*/cpufreq/scaling_cur_freq"):
        try:
            with open(path, encoding="ascii") as f:
                frequencies.append(int(f.read().strip()))
        except (OSError, ValueError):
            continue
    return cpu_clock_stats(frequencies)


def parse_pp_dpm_sclk(text):
    """
    @brief AMDのpp_dpm_sclkの出力から、現在選択されているGPUのクロックを読む

    Args:
        text: pp_dpm_sclkの内容

    Returns:
        現在のクロック (MHz)、見つからない場合はNone
    """
    for line in text.splitlines():
        if "*" not in line:
            continue
        match = re.search(r"(\d+)\s*Mhz", line, re.IGNORECASE)
        if match:
            return float(match.group(1))
    return None


def read_gpu_clocks():
    """
    @brief /sys/class/drmからGPUの現在のクロックを読む

    Returns:
        ラベルからクロック (MHz) への辞書、読めない場合は空の辞書
    """
    clocks = {}
    for path in sorted(glob.glob("/sys/class/drm/card[0-9]*/device/pp_dpm_sclk")):
        card = path.split("/sys/class/drm/", 1)[1].split("/", 1)[0]
        try:
            with open(path, encoding="ascii", errors="replace") as f:
                value = parse_pp_dpm_sclk(f.read())
        except OSError:
            continue
        if value is not None:
            clocks[f"{card} (pp_dpm_sclk)"] = value
    for path in sorted(glob.glob("/sys/class/drm/card[0-9]*/device/gt_cur_freq_mhz")):
        card = path.split("/sys/class/drm/", 1)[1].split("/", 1)[0]
        try:
            with open(path, encoding="ascii") as f:
                value = float(f.read().strip())
        except (OSError, ValueError):
            continue
        clocks[f"{card} (gt_cur_freq_mhz)"] = value
    return clocks


def read_clocks():
    """
    @brief 計測の前後に記録するCPUとGPUのクロックを読む

    Returns:
        CPUの最大・平均とGPUの現在値の辞書 (MHz)
    """
    clocks = read_cpu_clock_mhz()
    clocks.update(read_gpu_clocks())
    return clocks


def read_log_tail(path, line_count=20, max_chars=400):
    """
    @brief サーバのログの末尾を読み、長すぎる行を切り詰める

    Args:
        path: ログのパス
        line_count: 読む行数
        max_chars: 1行の長さの上限 (文字数)

    Returns:
        末尾の行のリスト、読めない場合は理由を1行だけ返す
    """
    if not path:
        return ["(ログのパスがありません)"]
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            lines = list(deque(f, maxlen=line_count))
    except OSError:
        return ["(ログを読み込めませんでした)"]
    tail = []
    for line in lines:
        text = line.rstrip("\n")
        if len(text) > max_chars:
            text = text[:max_chars] + "…"
        tail.append(text)
    return tail or ["(ログが空です)"]


def extract_log_excerpts(log_paths):
    """
    @brief サーバのログから、Vulkanと融合とCPUバックエンドとモデルのバッファの行を抜き出す

    Args:
        log_paths: サーバのログのパスのリスト

    Returns:
        抜き出した行のリスト (同じ行は1つにまとめる)
    """
    selected = []
    for path in log_paths:
        try:
            with open(path, encoding="utf-8", errors="replace") as f:
                for line in f:
                    text = line.strip()
                    if not text or text in selected:
                        continue
                    if ((" uma: " in text and " fp16: " in text) or "hazkey fusion self-test" in text
                            or "hazkey Vulkan DMMV row tuning" in text
                            or "loaded CPU backend" in text or "libggml-cpu-" in text
                            or "model buffer size" in text):
                        selected.append(text)
        except OSError:
            continue
    return selected


def resolve_report_models(args):
    """
    @brief reportで計測するモデルを決める

    Args:
        args: コマンドライン引数

    Returns:
        (表示名, パス) のリスト、存在するモデルだけを返す
    """
    if args.model:
        return resolve_models(args, [])
    models_dir = os.path.expanduser(args.models_dir)
    available = [(label, os.path.join(models_dir, name)) for label, name in REPORT_MODELS]
    available = [(label, path) for label, path in available if os.path.isfile(path)]
    if not args.quick:
        return available
    priority = [entry for entry in available if entry[0] in REPORT_QUICK_PRIORITY]
    priority.sort(key=lambda entry: REPORT_QUICK_PRIORITY.index(entry[0]))
    rest = [entry for entry in available if entry[0] not in REPORT_QUICK_PRIORITY]
    return (priority + rest)[:REPORT_QUICK_MODEL_LIMIT]


def build_report_runs(models, devices, available, quick):
    """
    @brief 計測する組み合わせ (モデルとデバイスと融合の有無) を作る

    Args:
        models: (表示名, パス) のリスト
        devices: 計測するデバイス名のリスト
        available: デバイス名から説明への辞書
        quick: --quickの場合はVulkanの融合OFFを省く

    Returns:
        ReportRunのリスト
    """
    runs = []
    for device in devices:
        label = device_label(device, available)
        if device == "CPU":
            variants = [("CPU", {})]
        elif quick:
            variants = [("融合あり", {})]
        else:
            variants = [("融合あり", {}), ("融合OFF", dict(REPORT_FUSION_OFF_ENV))]
        for fusion, extra_env in variants:
            row = label if device == "CPU" else f"{label} / {fusion}"
            for model_label, model_path in models:
                runs.append(ReportRun(row=row, model=model_label, device=device, fusion=fusion,
                                      model_path=model_path, extra_env=extra_env))
    return runs


def estimate_report_minutes(run_count, reading_count):
    """
    @brief 計測にかかる時間を概算する

    Args:
        run_count: 計測する組み合わせの数
        reading_count: 1つの組み合わせで入力する読みの数

    Returns:
        概算の分数
    """
    return run_count * REPORT_MINUTES_PER_RUN * max(reading_count, 1) / REPORT_FULL_READINGS


def report_format_cell(summary):
    """
    @brief 集計結果をレポートの表のセルの形式にする

    Args:
        summary: DetailedSummary、Noneは計測していないことを表す

    Returns:
        p50 / 平均 / p90 [ms] と推論の割合の文字列、推論がある場合は推論1回とトークン1個あたりの時間を添える
        計測していない場合は -
    """
    if summary is None:
        return "-"
    cell = (f"{summary.p50_ms:.1f} / {summary.average_ms:.1f} / {summary.p90_ms:.1f}[ms]"
            f"<br>(推論 {summary.inference_ratio * 100:.0f}[%])")
    if summary.inference_count > 0:
        cell += f"<br>(推論1回 {summary.inference_ms / summary.inference_count:.2f}[ms]"
        if summary.fed_tokens > 0:
            cell += f"、1トークン {summary.inference_ms / summary.fed_tokens:.3f}[ms]"
        cell += ")"
    return cell


def report_conditions(args, environ=None):
    """
    @brief レポートに載せる計測条件を集める

    環境変数を変えて計測した複数のレポートを見分けるため、性能に関わる環境変数の値も記録する
    秘密の情報を載せないよう、記録する環境変数は接頭辞と名前で限る

    Args:
        args: コマンドライン引数
        environ: 環境変数の辞書、Noneの場合はos.environ

    Returns:
        (項目名, 値) のリスト
    """
    environ = os.environ if environ is None else environ
    names = sorted(name for name in environ
                   if name.startswith(REPORT_ENV_PREFIXES) or name in REPORT_ENV_NAMES)
    variables = ", ".join(f"`{name}={environ[name]}`" for name in names) or "なし"
    command = " ".join(["zenzai_benchmark.py"] + [shlex.quote(item) for item in getattr(args, "command_line", [])])
    return [
        ("コマンド", f"`{command}`"),
        ("環境変数", variables),
        ("入力の間隔", f"{args.interval_ms:g}[ms]"),
        ("推論回数の上限", str(args.infer_limit)),
        ("慣らしの読み", f"{args.warmup}件"),
        ("条件付け", f"話題 : {args.topic}、文体 : {args.style}、好み : {args.preference}"),
    ]


def format_value_table(rows):
    """
    @brief (項目名, 値) のリストを2列のMarkdownの表にする

    Args:
        rows: (項目名, 値) のリスト

    Returns:
        Markdownの表の文字列
    """
    lines = ["| 項目 | 値 |", "|:---|:---|"]
    for label, value in rows:
        text = str(value).replace("|", "\\|").replace("\n", " ")
        lines.append(f"| {label} | {text} |")
    return "\n".join(lines)


def clock_pair_text(before, after, key):
    """
    @brief クロックの計測前後の値を、表のセルの形式にする

    Args:
        before: 計測前のクロックの辞書
        after: 計測後のクロックの辞書
        key: 取り出す項目名

    Returns:
        前→後の文字列、読めない場合は取得できません
    """
    before_value = (before or {}).get(key)
    after_value = (after or {}).get(key)
    if before_value is None and after_value is None:
        return "取得できません"
    left = "取得できません" if before_value is None else f"{before_value:.0f}"
    right = "取得できません" if after_value is None else f"{after_value:.0f}"
    return f"{left} → {right}"


def format_clock_table(runs, safe=None):
    """
    @brief 各計測の前後で記録したCPUとGPUのクロックを表にする

    Args:
        runs: 計測したReportRunのリスト
        safe: セルを伏せ字にする関数、Noneの場合はそのまま

    Returns:
        Markdownの表の文字列、1つも読めない場合は取得できません
    """
    safe = safe or (lambda value: value)
    if not any(run.clock_before or run.clock_after for run in runs):
        return "取得できません"
    gpu_keys = []
    for run in runs:
        for clocks in (run.clock_before, run.clock_after):
            for key in (clocks or {}):
                if not key.startswith("cpu_") and key not in gpu_keys:
                    gpu_keys.append(key)
    headers = ["計測", "CPU最大 [MHz]", "CPU平均 [MHz]"] + [safe(f"{key} [MHz]") for key in gpu_keys]
    lines = ["| " + " | ".join(headers) + " |", "|:---|" + "---:|" * (len(headers) - 1)]
    for run in runs:
        cells = [safe(f"{run.row} / {run.model}"),
                 clock_pair_text(run.clock_before, run.clock_after, "cpu_max_mhz"),
                 clock_pair_text(run.clock_before, run.clock_after, "cpu_avg_mhz")]
        cells.extend(clock_pair_text(run.clock_before, run.clock_after, key) for key in gpu_keys)
        lines.append("| " + " | ".join(safe(cell).replace("|", "\\|") for cell in cells) + " |")
    return "\n".join(lines)


def git_short_commit():
    """
    @brief リポジトリの短いコミットを返す

    Returns:
        短いコミット、gitが無いまたはリポジトリでない場合はNone
    """
    try:
        result = subprocess.run(["git", "-C", REPO_ROOT, "rev-parse", "--short", "HEAD"],
                                capture_output=True, text=True, timeout=10)
    except (OSError, subprocess.TimeoutExpired):
        return None
    return result.stdout.strip() if result.returncode == 0 and result.stdout.strip() else None


def build_report(rows, warnings, runs, models, log_excerpts, quick, reading_count, json_path=None,
                 conditions=None):
    """
    @brief レポートのMarkdownを組み立てる

    Args:
        rows: 環境情報の (項目名, 値) のリスト
        warnings: 警告の文のリスト
        runs: 計測したReportRunのリスト
        models: 計測した (表示名, パス) のリスト
        log_excerpts: サーバのログから抜き出した行のリスト
        quick: --quickで計測したかどうか
        reading_count: 使った読みの数
        json_path: 生データの保存先、保存しない場合はNone
        conditions: 計測条件の (項目名, 値) のリスト、Noneの場合は載せない

    Returns:
        Markdownのレポートの文字列
    """
    home = os.path.expanduser("~")
    try:
        user = getpass.getuser()
    except (KeyError, OSError):
        user = ""

    def safe(value):
        return sanitize_text(value, home, user)

    commit = git_short_commit()
    lines = ["# hazkey Zenzai 計測レポート", ""]
    lines.append(f"- 計測日時 : {datetime.datetime.now().strftime('%Y-%m-%d %H:%M')}")
    lines.append("- スクリプト : zenzai_benchmark.py" + (f" (commit {commit})" if commit else ""))
    lines.append(f"- 読み : {reading_count}件" + (" (--quick)" if quick else ""))
    lines.append("")
    if warnings:
        lines.append("## 警告")
        lines.append("")
        for warning in warnings:
            lines.append(f"- {safe(warning)}")
        lines.append("")
    lines.append("## 環境")
    lines.append("")
    lines.append(format_value_table([(label, safe(value)) for label, value in rows]))
    lines.append("")
    if conditions:
        lines.append("## 計測条件")
        lines.append("")
        lines.append(format_value_table([(label, safe(value)) for label, value in conditions]))
        lines.append("")
    lines.append("## 結果")
    lines.append("")
    lines.append("各セルは、p50 / 平均 / p90 [ms]と候補生成の時間に占める推論の割合です。  ")
    lines.append("推論がある場合は、推論1回あたりとモデルへ送ったトークン1個あたりの推論の時間も載せます。  ")
    lines.append("")
    row_labels = []
    for run in runs:
        if run.row not in row_labels:
            row_labels.append(run.row)
    cells = {(safe(run.row), safe(run.model)): safe(report_format_cell(run.summary)) for run in runs}
    lines.append(latency_format_table([safe(label) for label in row_labels],
                                      [safe(label) for label, _ in models], cells))
    lines.append("")
    lines.append("### 計測前後のクロック")
    lines.append("")
    lines.append(format_clock_table(runs, safe))
    failures = [run for run in runs if run.problem is not None]
    if failures:
        lines.append("")
        lines.append("## 失敗した組み合わせ")
        lines.append("")
        for run in failures:
            log = (f" (ログ : {safe(run.log_path)})"
                   if run.log_path and run.log_path not in (run.problem or "") else "")
            lines.append(f"- {safe(run.row)} / {safe(run.model)} : {safe(run.problem)}{log}")
            if run.log_tail:
                lines.append("")
                lines.append("  ログの末尾:")
                lines.append("")
                lines.append("  ```")
                lines.extend(f"  {safe(line)}" for line in run.log_tail)
                lines.append("  ```")
    lines.append("")
    lines.append("## サーバログの抜粋")
    lines.append("")
    lines.append("```")
    if log_excerpts:
        lines.extend(safe(line) for line in log_excerpts)
    else:
        lines.append("(該当する行がありません)")
    lines.append("```")
    if json_path:
        lines.append("")
        lines.append(f"生データ : {safe(json_path)}")
    lines.append("")
    lines.append("このファイルを GitHub issue に添付してください。  ")
    lines.append("ホームディレクトリのパス・ユーザー名・ホスト名は置き換えていますが、全ての個人情報を取り除くものではありません。  ")
    lines.append("添付する前に、ログの末尾やパスに公開したくない情報が無いか確認してください。")
    lines.append("")
    lines.append("分かる場合は、次の情報を issue に書き添えてください (自動では取得できません)")
    lines.append("")
    lines.append("- メモリの種類・速度・チャネル数 (例: DDR4-2400 デュアルチャネル、LPDDR4x-4266 オンボード)")
    lines.append("- ノートPCの場合は、内蔵GPUと単体GPUを切り替える構成 (ハイブリッドグラフィックス) か否か")
    if dict(rows).get("Hazkey Communityのバージョン") == "不明":
        lines.append("- Hazkey Communityのバージョン (パッケージから検出できなかったため)")
    return "\n".join(lines) + "\n"


def print_dependency_help(error):
    """
    @brief protocとPythonのprotobufが無い場合の案内を書く

    Args:
        error: load_protocolが送出した例外
    """
    print(f"計測の準備に失敗しました : {error}", file=sys.stderr)
    print("protobufのコンパイラ (protoc) とPythonのprotobufが必要です", file=sys.stderr)
    print("  Fedora         : sudo dnf install protobuf-compiler python3-protobuf", file=sys.stderr)
    print("  openSUSE       : sudo zypper install protobuf-devel python3-protobuf", file=sys.stderr)
    print("  Debian / Ubuntu: sudo apt install protobuf-compiler python3-protobuf", file=sys.stderr)
    print("システムのpython3-protobufがprotocと版違いの場合は、仮想環境で pip install protobuf を試してください",
          file=sys.stderr)


def report_main(args):
    """
    @brief reportを実行し、GitHub issueへ貼れるMarkdownのレポートを書く

    Args:
        args: コマンドライン引数

    Returns:
        終了コード (0 = 計測成功、1 = 失敗した組み合わせがある、2 = 準備の失敗)
    """
    work_dir = tempfile.mkdtemp(prefix="hzrep-")
    # --keepのときは成功時も残し、失敗時は下でkeep_dirをtrueにして残す
    keep_dir = bool(args.keep)
    try:
        server_path = resolve_installation(args, work_dir, build_first=False)
        if server_path is None:
            return 2
        try:
            pb = load_protocol(os.path.join(work_dir, "protocol"))
        except (RuntimeError, subprocess.CalledProcessError) as error:
            print_dependency_help(error)
            return 2
        readings = load_readings(args.readings)
        limit = args.limit_readings or (REPORT_QUICK_READINGS if args.quick else 0)
        if limit > 0:
            readings = readings[:limit]
        models = resolve_report_models(args)
        if not models:
            print("計測できるモデルがありません", file=sys.stderr)
            print("設定GUIの[AI]タブからモデルをダウンロードするか、--modelでggufを指定してください", file=sys.stderr)
            return 2

        warn_high_load()
        probe_details = {}
        try:
            devices, available = select_devices(pb, args, server_path, work_dir, probe_details)
        except RuntimeError as error:
            keep_dir = True
            print(f"デバイスの確認に失敗しました : {error}", file=sys.stderr)
            return 2
        runs = build_report_runs(models, devices, available, args.quick)
        print(f"計測 : {len(runs)}通り (モデル{len(models)}件 × デバイス{len(devices)}件、読み{len(readings)}件)",
              file=sys.stderr)
        print(f"概算 : {estimate_report_minutes(len(runs), len(readings)):.0f}分", file=sys.stderr)

        failed = False
        log_paths = []
        for number, run in enumerate(runs, 1):
            root = os.path.join(work_dir, f"run{number}")
            print(f"[{number}/{len(runs)}] {run.row} / {run.model}", file=sys.stderr)
            run.clock_before = read_clocks()
            try:
                summary, problem = latency_run_one(pb, args, server_path, readings, run.model_path,
                                                   run.device, root, extra_env=run.extra_env, detailed=True)
            except (RuntimeError, OSError, subprocess.SubprocessError) as error:
                summary, problem = None, f"計測に失敗しました : {error}"
            run.clock_after = read_clocks()
            run.summary = summary
            run.problem = problem
            log_paths.append(os.path.join(root, "server.log"))
            if problem is not None:
                failed = True
                run.log_path = os.path.join(root, "server.log")
                run.log_tail = read_log_tail(run.log_path)
                print(f"  失敗 : {problem}", file=sys.stderr)

        devices_text = ", ".join(f"{name} ({desc})" for name, desc in available.items()) or "CPU"
        rows, warnings = collect_environment(server_path, devices_text, bool(probe_details.get("fallback")))
        log_excerpts = extract_log_excerpts(log_paths)
        json_path = None
        if args.json:
            json_path = os.path.abspath(os.path.expanduser(args.json))
        conditions = report_conditions(args)
        report = build_report(rows, warnings, runs, models, log_excerpts, args.quick, len(readings), json_path,
                              conditions)
        output = os.path.abspath(os.path.expanduser(args.output))
        os.makedirs(os.path.dirname(output) or ".", exist_ok=True)
        with open(output, "w", encoding="utf-8") as f:
            f.write(report)
        if json_path:
            payload = {
                "generated_at": datetime.datetime.now().isoformat(timespec="seconds"),
                "script_commit": git_short_commit(),
                "quick": args.quick,
                "readings": len(readings),
                "environment": rows,
                "conditions": conditions,
                "warnings": warnings,
                "runs": [asdict(run) for run in runs],
                "log_excerpts": log_excerpts,
            }
            with open(json_path, "w", encoding="utf-8") as f:
                json.dump(sanitize_data(payload), f, ensure_ascii=False, indent=2)
        print(report, end="")
        print(f"レポートを書き出しました : {output}", file=sys.stderr)
        if failed:
            keep_dir = True
            print(f"失敗した計測のログを残しました : {sanitize_text(work_dir)}", file=sys.stderr)
        elif keep_dir:
            print(f"ログと証跡を残しました : {sanitize_text(work_dir)}", file=sys.stderr)
        return 1 if failed else 0
    finally:
        if not keep_dir:
            shutil.rmtree(work_dir, ignore_errors=True)


# コマンドライン


def parse_args(argv: Optional[Sequence[str]] = None) -> argparse.Namespace:
    """
    @brief サブコマンドとコマンドライン引数を解釈する

    Args:
        argv: 引数のリスト、Noneの場合はsys.argv

    Returns:
        解釈した引数、サブコマンドを実行する関数をfuncに持つ
    """
    parser = argparse.ArgumentParser(description="候補生成の所要時間とニューラル推論 (Zenzai) の性能を計測する")
    subparsers = parser.add_subparsers(dest="command", required=True,
                                       metavar="{latency,long-reading,cpu-decode,report}")

    description = "候補生成1回あたりの平均所要時間とニューラル推論の割合を計測する"
    latency = subparsers.add_parser("latency", help=description, description=description)
    add_server_options(latency, "計測するモデルのファイル (複数指定可、既定は文書の表の5モデル)")
    latency.add_argument("--readings", default=os.path.join(HERE, "readings.tsv"))
    latency.add_argument("--limit", type=int, default=0, help="使う読みの数 (0は全件、動作確認用)")
    latency.add_argument("--warmup", type=int, default=LATENCY_WARMUP)
    latency.add_argument("--interval-ms", type=float, default=LATENCY_INTERVAL_MS)
    latency.add_argument("--infer-limit", type=int, default=LATENCY_INFER_LIMIT)
    latency.add_argument("--topic", default=LATENCY_TOPIC)
    latency.add_argument("--style", default=LATENCY_STYLE)
    latency.add_argument("--preference", default=LATENCY_PREFERENCE)
    latency.add_argument("--no-baseline", action="store_true", help="Zenzai OFFの計測を省く")
    latency.add_argument("--keep", action="store_true", help="一時ルート (ログと証跡) を残す")
    latency.set_defaults(func=latency_main)

    description = "長い読みを一括入力した後の通常変換1回の所要時間を計測する"
    long_reading = subparsers.add_parser("long-reading", help=description, description=description)
    add_server_options(long_reading, "計測するモデルのファイル (複数指定可、既定はzenz-v3.2-smallとjinen-v2-small)")
    long_reading.add_argument("--readings", default=os.path.join(HERE, "long_readings.tsv"))
    long_reading.add_argument("--runs", type=int, default=LONG_RUNS, help="1つの組み合わせあたりの試行回数")
    long_reading.add_argument("--infer-limit", type=int, default=LONG_INFER_LIMIT)
    long_reading.add_argument("--no-baseline", action="store_true", help="Zenzai OFFの計測を省く")
    long_reading.add_argument("--keep", action="store_true", help="一時ルート (ログと証跡) を残す")
    long_reading.add_argument("--json", help="全ての生データをJSONで保存するファイル")
    long_reading.set_defaults(func=long_main)

    description = "CPUの命令セットごとの1回の復号の時間をMarkdown表で出力する"
    decode = subparsers.add_parser("cpu-decode", help=description, description=description)
    decode.add_argument("--bench", default=default_bench_path(), help=f"{BENCH_NAME}のパス")
    decode.add_argument("--bin-dir", help="libggml-cpu-<variant>.soがあるディレクトリ (既定: --benchと同じディレクトリ)")
    decode.add_argument("--models-dir", default=DEFAULT_MODELS_DIR, help="ggufがあるディレクトリ")
    decode.add_argument("--threads", type=int, default=8, help="推論スレッド数 (既定: 8)")
    decode.add_argument("--iters", type=int, default=30, help="1条件あたりの計測回数 (既定: 30)")
    decode.add_argument(
        "--logits",
        choices=("auto", "last", "all"),
        default="auto",
        help="logitsの要求範囲 (既定: auto。再帰型モデルはlast、それ以外はallをhazkey-decode-benchが選ぶ)",
    )
    decode.set_defaults(func=decode_main)

    description = "インストール済みの環境を自動検出して計測し、GitHub issueへ貼れるMarkdownのレポートを作る"
    report = subparsers.add_parser("report", help=description, description=description)
    add_install_options(report, "既定は/usrと/usr/localのインストール先から探す")
    report.add_argument("--models-dir", default=os.path.expanduser(DEFAULT_MODELS_DIR))
    report.add_argument("--model", action="append", default=[],
                        help="計測するモデルのファイル (複数指定可、既定はモデルディレクトリにある既定の候補)")
    report.add_argument("--devices", help="計測するデバイス名をカンマ区切りで指定 (既定はサーバが利用できる全デバイス)")
    report.add_argument("--readings", default=os.path.join(HERE, "readings.tsv"))
    report.add_argument("--limit-readings", type=int, default=0, help="使う読みの数 (0は全件、動作確認用)")
    report.add_argument("--warmup", type=int, default=LATENCY_WARMUP)
    report.add_argument("--interval-ms", type=float, default=LATENCY_INTERVAL_MS)
    report.add_argument("--infer-limit", type=int, default=LATENCY_INFER_LIMIT)
    report.add_argument("--topic", default=LATENCY_TOPIC)
    report.add_argument("--style", default=LATENCY_STYLE)
    report.add_argument("--preference", default=LATENCY_PREFERENCE)
    report.add_argument("--quick", action="store_true",
                        help="先頭40読み・最大3モデル・融合OFFの省略で短時間にする")
    report.add_argument("--output", default=REPORT_DEFAULT_OUTPUT,
                        help="レポートの保存先 (既定: ~/hazkey-benchmark-report.md)")
    report.add_argument("--json", help="生データをJSONで保存するファイル")
    report.add_argument("--keep", action="store_true", help="一時ルート (ログと証跡) を残す")
    report.set_defaults(func=report_main)

    args = parser.parse_args(argv)
    args.command_line = list(sys.argv[1:] if argv is None else argv)  # レポートの計測条件に載せる引数
    if args.command == "cpu-decode" and (args.threads < 1 or args.iters < 1):
        decode.error("--threadsと--itersには1以上を指定してください")
    return args


def main(argv: Optional[Sequence[str]] = None) -> int:
    """
    @brief 指定されたサブコマンドを実行する

    Args:
        argv: 引数のリスト、Noneの場合はsys.argv

    Returns:
        サブコマンドの終了コード
    """
    args = parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
