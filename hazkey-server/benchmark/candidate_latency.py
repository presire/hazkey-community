#!/usr/bin/env python3
"""
@file candidate_latency.py
@brief 候補生成1回あたりの平均所要時間とニューラル推論の割合を計測する

ビルドしたhazkey-serverを、XDGのディレクトリを隔離した一時ルートで別プロセスとして起動する
readings.tsvの読みを1文字ずつ一定間隔で入力して、打鍵ごとの候補生成 (ライブ変換) と最後の通常変換を要求する
サーバが[HAZKEY_PERF_EVIDENCE]へ書く証跡から、候補生成とニューラル推論の所要時間を集計する
稼働中のサーバ・利用者の設定・学習データには触れない

使い方 : candidate_latency.py [--build-dir DIR] [--models-dir DIR] [--devices CPU,Vulkan0] [--model FILE ...]
終了コード : 0 = 計測成功、1 = 計測に失敗した組み合わせがある、2 = 準備の失敗 (サーバ・protobuf・モデルが無い)
"""

import argparse
import glob
import json
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass

HERE = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(os.path.dirname(HERE))

# 文書の表と同じ並びの既定モデル (表示名, ファイル名)
DEFAULT_MODELS = [
    ("zenz-v3.2-small", "zenz-v3.2-small.gguf"),
    ("zenz-v3.2-xsmall", "zenz-v3.2-xsmall.gguf"),
    ("jinen-v2-small (Q5_K_M)", "jinen-v2-small-Q5_K_M.gguf"),
    ("jinen-v2-xsmall (Q5_K_M)", "jinen-v2-xsmall-Q5_K_M.gguf"),
    ("Nagamochi Stage2 (Q5_K_M)", "nagamochi-v1-stage2-Q5_K_M.gguf"),
]
DEFAULT_INTERVAL_MS = 60          # 打鍵の間隔 (ミリ秒)
DEFAULT_INFER_LIMIT = 8           # 推論回数の上限
DEFAULT_WARMUP = 2                # 集計から除く慣らしの読みの数
DEFAULT_TOPIC = "日常の話題"       # 条件付けの[話題]
DEFAULT_STYLE = "です・ます調"     # 条件付けの[文体]
DEFAULT_PREFERENCE = "一般的な表記"  # 条件付けの[好み]
SERVER_START_TIMEOUT_SEC = 120    # サーバのソケットが現れるまでの待ち時間
LOADAVG_WARNING = 2.0             # これを超えると計測値が乱れる可能性を警告する負荷平均


@dataclass
class Reading:
    """
    @brief 計測に使う読みと周辺テキスト
    """
    reading: str    # ひらがなの読み
    left: str       # カーソルより前の文脈
    right: str      # カーソルより後ろの文脈


@dataclass
class Summary:
    """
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


def format_cell(summary, with_ratio=True):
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


def format_table(row_labels, column_labels, cells):
    """
    @brief 文書と同じ形式のMarkdownの表を作る

    Args:
        row_labels: 行の見出し (デバイス)
        column_labels: 列の見出し (モデル)
        cells: (行の見出し, 列の見出し) をキーとするセルの文字列

    Returns:
        Markdownの表の文字列
    """
    lines = ["| 構成 | " + " | ".join(column_labels) + " |",
             "|:---|" + "---:|" * len(column_labels)]
    for row in row_labels:
        values = [cells.get((row, column), "-") for column in column_labels]
        lines.append(f"| {row} | " + " | ".join(values) + " |")
    return "\n".join(lines)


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
    @brief 隔離した一時ルートで起動した計測用のhazkey-server

    XDGの各ディレクトリと証跡ファイルを一時ルートに作り、利用者の環境と切り離す
    サーバは別のプロセスグループで起動し、終了時はグループごと止める

    pb : 生成したbase_pb2モジュール
    root : 一時ルートのディレクトリ
    perf_path : 証跡ファイルのパス
    log_path : サーバの標準出力・標準エラーの保存先
    proc : サーバのプロセス
    sock : サーバへの接続
    """

    def __init__(self, pb, server_path, lib_dir, dictionary, root):
        self.pb = pb                                          # 生成したbase_pb2モジュール
        self.root = root                                      # 一時ルートのディレクトリ
        self.perf_path = os.path.join(root, "perf.jsonl")     # 証跡ファイルのパス
        self.log_path = os.path.join(root, "server.log")      # サーバの出力の保存先
        self.proc = None                                      # サーバのプロセス
        self.sock = None                                      # サーバへの接続
        dirs = {name: os.path.join(root, name) for name in ("runtime", "data", "config", "state", "cache")}
        for path in dirs.values():
            os.makedirs(path, mode=0o700)
        # サーバは証跡ファイルとして自分が所有する通常ファイルだけを受け付けるため、先に0600で作っておく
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
            request: RequestEnvelope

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
        @brief 指定したバイト数を受け取るまで読む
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
        @brief 現在の設定 (CurrentConfig) を取得する
        """
        request = self.pb.RequestEnvelope()
        request.get_config.SetInParent()
        return self.call(request).current_config

    def configure(self, args, model_path, device):
        """
        @brief 計測条件を設定して適用する

        Args:
            args: コマンドライン引数
            model_path: モデルのパス、Noneの場合はZenzaiを無効にする
            device: 推論に使うデバイス名 (CPU、Vulkan0等)
        """
        config = self.get_config()
        profile = config.profiles[0]
        profile.zenzai_enable = model_path is not None
        if model_path is not None:
            profile.use_zenzai_custom_weight = True
            profile.zenzai_weight_path = model_path
            profile.zenzai_backend_device_name = device
        profile.zenzai_infer_limit = args.infer_limit
        profile.zenzai_contextual_mode = True
        profile.zenzai_right_context = True
        profile.zenzai_alignment_separator = False
        profile.zenzai_topic = args.topic
        profile.zenzai_style = args.style
        profile.zenzai_preference = args.preference
        profile.use_rich_candidates = False
        profile.use_typo_correction = True
        # 学習で候補と推論の量が変わらないように、履歴を使わず新しい履歴も保存しない
        profile.use_input_history = False
        profile.stop_store_new_history = True
        request = self.pb.RequestEnvelope()
        request.set_config.profiles.extend(config.profiles)
        self.call(request)

    def type_reading(self, item, interval_sec):
        """
        @brief 読みを1文字ずつ入力し、打鍵ごとの候補生成と最後の通常変換を要求する

        Args:
            item: 入力する読み
            interval_sec: 打鍵の間隔 (秒)
        """
        request = self.pb.RequestEnvelope()
        request.new_composing_text.SetInParent()
        self.call(request)
        if item.left or item.right:
            request = self.pb.RequestEnvelope()
            request.set_context.context = item.left + item.right
            # 位置はUnicodeのコードポイント数で数える (Pythonのlenと同じ)
            request.set_context.anchor = len(item.left)
            self.call(request)
        for char in item.reading:
            started = time.monotonic()
            request = self.pb.RequestEnvelope()
            request.input_char.text = char
            self.call(request)
            request = self.pb.RequestEnvelope()
            request.get_candidates.is_suggest = True
            self.call(request)
            time.sleep(max(0.0, interval_sec - (time.monotonic() - started)))
        request = self.pb.RequestEnvelope()
        request.get_candidates.is_suggest = False
        self.call(request)

    def last_seq(self):
        """
        @brief 証跡に記録された最後の通番を返す
        """
        events = read_events(self.perf_path)
        return events[-1]["seq"] if events else 0

    def stop(self):
        """
        @brief 接続を閉じ、サーバのプロセスグループを終了させる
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
    """
    with open(path, encoding="utf-8") as f:
        return [json.loads(line) for line in f if line.strip()]


def check_model_loaded(log_path, device):
    """
    @brief サーバのログから、モデルが指定したデバイスに読み込まれたかを確かめる

    Args:
        log_path: サーバのログ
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
    """
    pattern = os.path.join(build_dir, "hazkey-server/swift-build/out/Products/Release-*/hazkey-server")
    matches = sorted(glob.glob(pattern))
    return matches[0] if matches else None


def run_one(pb, args, server_path, readings, model_path, device, root):
    """
    @brief 1つの組み合わせについてサーバを起動して計測する

    Args:
        pb: 生成したbase_pb2モジュール
        args: コマンドライン引数
        server_path: hazkey-serverの実行ファイル
        readings: 入力する読み
        model_path: モデルのパス、NoneはZenzai OFF
        device: 推論に使うデバイス名
        root: この組み合わせ用の一時ルート

    Returns:
        (Summary、問題の説明) の組、成功した場合の説明はNone
    """
    server = Server(pb, server_path, args.lib_dir, args.dictionary, root)
    try:
        server.configure(args, model_path, device)
        interval = args.interval_ms / 1000
        for item in readings[:args.warmup]:
            server.type_reading(item, interval)
        first_seq = server.last_seq() + 1
        for item in readings:
            server.type_reading(item, interval)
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


def parse_args():
    """
    @brief コマンドライン引数を解釈する
    """
    parser = argparse.ArgumentParser(description="候補生成1回あたりの平均所要時間とニューラル推論の割合を計測する")
    parser.add_argument("--build-dir", default=os.path.join(REPO_ROOT, "build"), help="CMakeのビルドディレクトリ")
    parser.add_argument("--server", help="hazkey-serverの実行ファイル (既定はビルドディレクトリから探す)")
    parser.add_argument("--lib-dir", help="llama.cppの共有ライブラリの場所 (既定は<ビルドディレクトリ>/bin)")
    parser.add_argument("--dictionary",
                        default=os.path.join(REPO_ROOT, "hazkey-server/azooKey_dictionary_storage/Dictionary"))
    parser.add_argument("--models-dir", default=os.path.expanduser("~/.local/share/hazkey-community/zenzai/models"))
    parser.add_argument("--model", action="append", default=[],
                        help="計測するモデルのファイル (複数指定可、既定は文書の表の5モデル)")
    parser.add_argument("--devices", help="計測するデバイス名をカンマ区切りで指定 (既定はサーバが利用できる全デバイス)")
    parser.add_argument("--readings", default=os.path.join(HERE, "readings.tsv"))
    parser.add_argument("--limit", type=int, default=0, help="使う読みの数 (0は全件、動作確認用)")
    parser.add_argument("--warmup", type=int, default=DEFAULT_WARMUP)
    parser.add_argument("--interval-ms", type=float, default=DEFAULT_INTERVAL_MS)
    parser.add_argument("--infer-limit", type=int, default=DEFAULT_INFER_LIMIT)
    parser.add_argument("--topic", default=DEFAULT_TOPIC)
    parser.add_argument("--style", default=DEFAULT_STYLE)
    parser.add_argument("--preference", default=DEFAULT_PREFERENCE)
    parser.add_argument("--no-baseline", action="store_true", help="Zenzai OFFの計測を省く")
    parser.add_argument("--keep", action="store_true", help="一時ルート (ログと証跡) を残す")
    args = parser.parse_args()
    args.lib_dir = args.lib_dir or os.path.join(args.build_dir, "bin")
    return args


def main():
    """
    @brief 計測を行い、文書と同じ形式の表を標準出力へ書く

    Returns:
        終了コード
    """
    args = parse_args()
    server_path = args.server or find_server(args.build_dir)
    if server_path is None or not os.path.isfile(server_path):
        print("hazkey-serverが見つかりません (--build-dirか--serverを指定してください)", file=sys.stderr)
        return 2
    readings = load_readings(args.readings)
    if args.limit > 0:
        readings = readings[:args.limit]

    if args.model:
        models = [(os.path.basename(path), os.path.abspath(path)) for path in args.model]
    else:
        models = [(label, os.path.join(args.models_dir, name)) for label, name in DEFAULT_MODELS]
    missing = [path for _, path in models if not os.path.isfile(path)]
    for path in missing:
        print(f"モデルが無いため省きます : {path}", file=sys.stderr)
    models = [(label, path) for label, path in models if path not in missing]
    if not models:
        print("計測できるモデルがありません", file=sys.stderr)
        return 2

    load = os.getloadavg()[0]
    if load > LOADAVG_WARNING:
        print(f"警告 : 負荷平均が{load:.1f}です (ほかの重い処理があると計測値が乱れます)", file=sys.stderr)

    work_dir = tempfile.mkdtemp(prefix="hzlat-")
    failed = False
    try:
        try:
            pb = load_protocol(os.path.join(work_dir, "protocol"))
        except (RuntimeError, subprocess.CalledProcessError) as error:
            print(error, file=sys.stderr)
            return 2

        # 利用できるデバイスは、サーバ自身の判定 (GPUの隔離プローブを含む) に従う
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
            # 一覧に残っていても実際にはCPUで推論されるため、GPUの行を計測しない
            available = {name: desc for name, desc in available.items() if name == "CPU"}
        # 文書の表と同じく、CPUの行を先頭にする
        devices = args.devices.split(",") if args.devices else ["CPU"] + [d for d in available if d != "CPU"]
        for device in [d for d in devices if d != "CPU" and d not in available]:
            print(f"デバイス{device}は利用できないため省きます (利用可能 : {', '.join(available) or 'CPU'})",
                  file=sys.stderr)
        devices = [d for d in devices if d == "CPU" or d in available]

        cells = {}
        row_labels = []
        run_number = 0
        for device in devices:
            label = device if device == "CPU" else f"{device} ({available[device]})"
            row_labels.append(label)
            for model_label, model_path in models:
                # UNIXソケットのパスは長さに上限があるため、一時ルートの名前は短い通番にする
                run_number += 1
                root = os.path.join(work_dir, str(run_number))
                print(f"計測中 : {device} / {model_label}", file=sys.stderr)
                summary, problem = run_one(pb, args, server_path, readings, model_path, device, root)
                if problem is not None:
                    print(f"  失敗 : {problem}", file=sys.stderr)
                    failed = True
                cells[(label, model_label)] = format_cell(summary)

        print(format_table(row_labels, [label for label, _ in models], cells))
        if not args.no_baseline:
            summary, problem = run_one(pb, args, server_path, readings, None, "CPU",
                                       os.path.join(work_dir, "off"))
            if problem is not None:
                print(f"Zenzai OFFの計測に失敗 : {problem}", file=sys.stderr)
                failed = True
            else:
                print(f"\nZenzai OFF : {format_cell(summary, with_ratio=False)}")
        if summary is not None:
            print(f"\n読み{len(readings)}件、候補生成{summary.count}回の平均", file=sys.stderr)
    finally:
        if args.keep:
            print(f"ログと証跡 : {work_dir}", file=sys.stderr)
        else:
            shutil.rmtree(work_dir, ignore_errors=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
