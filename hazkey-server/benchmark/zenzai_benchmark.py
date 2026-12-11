#!/usr/bin/env python3
"""
@file zenzai_benchmark.py
@brief 候補生成の所要時間とニューラル推論 (Zenzai) の性能を計測する

サブコマンドで3つの計測を使い分ける
latency は、readings.tsvの読みを1文字ずつ入力して、候補生成1回あたりの平均所要時間とニューラル推論の割合を求める
long-reading は、long_readings.tsvの長い読み (30〜75文字) を一括入力して、通常変換1回の所要時間を求める
cpu-decode は、hazkey-decode-benchをCPUの命令セットごとに実行して、1回の復号の時間を求める

latencyとlong-readingは、ビルドしたhazkey-serverを一時ルートで別プロセスとして起動する
一時ルートにはXDGの各ディレクトリを作り、稼働中のサーバ・利用者の設定・学習データには触れない
所要時間は、サーバが[HAZKEY_PERF_EVIDENCE]の指すファイルへ書く証跡 (1行1件のJSON) から集計する

使い方 : zenzai_benchmark.py {latency,long-reading,cpu-decode} [オプション] (オプションは各サブコマンドの--helpを参照)
終了コード : 0 = 計測成功、1 = 計測に失敗した組み合わせがある (cpu-decodeはhazkey-decode-benchが無い、または全セルが失敗)、2 = 準備の失敗 (サーバ・protobuf・モデル・読みが無い、cpu-decodeでは起こらない)
"""

import argparse
import glob
import json
import os
import shutil
import signal
import socket
import statistics
import struct
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Tuple

HERE = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(os.path.dirname(HERE))

DEFAULT_MODELS_DIR = "~/.local/share/hazkey-community/zenzai/models"  # Zenzaiのモデル (gguf) の既定の置き場
SERVER_START_TIMEOUT_SEC = 120  # サーバのソケットが現れるまでの待ち時間
LOADAVG_WARNING = 2.0           # 計測値が乱れる可能性を警告する負荷平均の下限
BASELINE_LABEL = "Zenzai OFF"   # Zenzaiを使わない計測の列の見出し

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

    def __init__(self, pb, server_path, lib_dir, dictionary, root):
        """
        @brief 一時ルートを作ってサーバを起動し、ソケットへ接続する

        Args:
            pb: 生成したbase_pb2モジュール
            server_path: hazkey-serverの実行ファイル
            lib_dir: llama.cppの共有ライブラリのディレクトリ
            dictionary: 変換辞書のディレクトリ
            root: 一時ルートにするディレクトリ (まだ存在しないこと)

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
        with open(self.log_path, "wb") as log:
            self.proc = subprocess.Popen([server_path], env=env, stdout=log, stderr=subprocess.STDOUT,
                                         start_new_session=True)
        socket_path = os.path.join(dirs["runtime"], f"hazkey-community-server.{os.getuid()}.sock")
        deadline = time.monotonic() + SERVER_START_TIMEOUT_SEC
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
    pattern = os.path.join(build_dir, "hazkey-server/swift-build/out/Products/Release-*/hazkey-server")
    matches = sorted(glob.glob(pattern))
    return matches[0] if matches else None


def locate_server(args):
    """
    @brief 引数からhazkey-serverの実行ファイルを決める

    Args:
        args: コマンドライン引数

    Returns:
        実行ファイルのパス、見つからない場合は標準エラーへ書いてNone
    """
    server_path = args.server or find_server(args.build_dir)
    if server_path is None or not os.path.isfile(server_path):
        print("hazkey-serverが見つかりません (--build-dirか--serverを指定してください)", file=sys.stderr)
        return None
    return server_path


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


def select_devices(pb, args, server_path, work_dir):
    """
    @brief 計測に使えるデバイスを、サーバ自身の判定 (GPUの隔離プローブを含む) から決める

    Args:
        pb: 生成したbase_pb2モジュール
        args: コマンドライン引数
        server_path: hazkey-serverの実行ファイル
        work_dir: 一時ルートの親ディレクトリ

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
    if config.zenzai_gpu_probe_fallback:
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


def add_server_options(parser, model_help):
    """
    @brief latencyとlong-readingに共通する、サーバとモデルを指定するオプションを追加する

    Args:
        parser: 追加先のArgumentParser
        model_help: --modelの説明
    """
    parser.add_argument("--build-dir", default=os.path.join(REPO_ROOT, "build"), help="CMakeのビルドディレクトリ")
    parser.add_argument("--server", help="hazkey-serverの実行ファイル (既定はビルドディレクトリから探す)")
    parser.add_argument("--lib-dir", help="llama.cppの共有ライブラリの場所 (既定は<ビルドディレクトリ>/bin)")
    parser.add_argument("--dictionary",
                        default=os.path.join(REPO_ROOT, "hazkey-server/azooKey_dictionary_storage/Dictionary"))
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


def latency_run_one(pb, args, server_path, readings, model_path, device, root):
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

    Returns:
        (Summary、問題の説明) の組、計測に成功した場合の説明はNone
    """
    server = Server(pb, server_path, args.lib_dir, args.dictionary, root)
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
    summary = summarize(read_events(server.perf_path), first_seq)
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
    args.lib_dir = args.lib_dir or os.path.join(args.build_dir, "bin")
    server_path = locate_server(args)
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

    work_dir = tempfile.mkdtemp(prefix="hzlat-")
    failed = False
    try:
        try:
            pb = load_protocol(os.path.join(work_dir, "protocol"))
        except (RuntimeError, subprocess.CalledProcessError) as error:
            print(error, file=sys.stderr)
            return 2

        devices, available = select_devices(pb, args, server_path, work_dir)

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
        if args.keep:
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
    server = Server(pb, server_path, args.lib_dir, args.dictionary, root)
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
    args.lib_dir = args.lib_dir or os.path.join(args.build_dir, "bin")
    server_path = locate_server(args)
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

    work_dir = tempfile.mkdtemp(prefix="hzlong-")
    failed = False
    all_results = []
    try:
        try:
            pb = load_protocol(os.path.join(work_dir, "protocol"))
        except (RuntimeError, subprocess.CalledProcessError) as error:
            print(error, file=sys.stderr)
            return 2
        devices, available = select_devices(pb, args, server_path, work_dir)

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
        if args.keep:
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
    subparsers = parser.add_subparsers(dest="command", required=True, metavar="{latency,long-reading,cpu-decode}")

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

    args = parser.parse_args(argv)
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
