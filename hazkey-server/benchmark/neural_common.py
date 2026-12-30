#!/usr/bin/env python3
"""
@file neural_common.py
@brief neural_benchmark.pyとneural_diagnose.pyが共通で使用する処理

サーバの起動と操作、インストールの検出、環境情報とクロックの取得、レポートの匿名化をまとめる
サーバは一時ルートで別プロセスとして起動し、一時ルートにはXDGの各ディレクトリを作成する
稼働中のサーバ・利用者の設定・学習データには触れない

使用方法:
同じディレクトリのスクリプトから import neural_common as nc として使用する (単体では実行しない)
"""

import getpass
import glob
import json
import math
import os
import re
import shutil
import signal
import socket
import stat
import struct
import subprocess
import sys
import time
from collections import deque
from dataclasses import dataclass

HERE = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(os.path.dirname(HERE))

DEFAULT_MODELS_DIR = "~/.local/share/hazkey-community/zenzai/models"  # Zenzaiのモデル (gguf) の既定の置き場
SERVER_START_TIMEOUT_SEC = 120  # サーバのソケットが現れるまでの待機時間
LOADAVG_WARNING = 2.0           # 計測値が乱れる可能性を警告する負荷平均の下限

REPORT_FUSION_OFF_ENV = {"GGML_VK_DISABLE_FUSION": "1"}  # Vulkanの要素演算の融合を無効にする環境変数
DEFAULT_GOMP_SPINCOUNT = "100"  # 起動スクリプトが変換サーバへ渡すGOMP_SPINCOUNTの既定値
INSTALL_PREFIXES = ("/usr", "/usr/local")  # 自動で探すインストール先 (パッケージとCMakeの既定)
INSTALL_LIB_DIRS = ("lib64", "lib", "lib/*")  # <prefix>の下でサーバを置くディレクトリ (Debian系のmultiarchはglobで探す)
INSTALL_DICTIONARY = "share/hazkey-community/Dictionary"  # <prefix>の下の変換辞書
SOURCE_DICTIONARY = os.path.join(REPO_ROOT, "hazkey-server/azooKey_dictionary_storage/Dictionary")
DEFAULT_BUILD_DIR = os.path.join(REPO_ROOT, "build")  # サーバを最初に探すビルドディレクトリ

LATENCY_INTERVAL_MS = 60            # 打鍵の間隔 (ミリ秒)
LATENCY_INFER_LIMIT = 8             # 1回の候補生成で行う推論回数の上限
LATENCY_TOPIC = "日常の話題"         # 条件付けの[話題]
LATENCY_STYLE = "です・ます調"       # 条件付けの[文体]
LATENCY_PREFERENCE = "一般的な表記"   # 条件付けの[好み]


# サーバの起動と操作


def apply_default_gomp_spincount(env):
    """
    @brief OpenMPの待機の指定が無い環境へ、GOMP_SPINCOUNTの既定値を加える

    hazkey-server.sh.inを通さない起動も、製品と同じ条件にする
    GOMP_SPINCOUNT、OMP_WAIT_POLICY、OMP_WAIT_POLICY_ALLは、空文字列でも指定ありとする (起動スクリプトと同じ規則)

    Args:
        env: 環境変数の辞書 (書き換える)

    Returns:
        引数の辞書
    """
    if not any(name in env for name in ("GOMP_SPINCOUNT", "OMP_WAIT_POLICY", "OMP_WAIT_POLICY_ALL")):
        env["GOMP_SPINCOUNT"] = DEFAULT_GOMP_SPINCOUNT
    return env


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
                           "python3-protobuf等をインストールしてください (protocと同じバージョンを推奨)") from error
    return base_pb2


class ServerStartError(RuntimeError):
    """
    @class ServerStartError
    @brief 計測用のサーバが待機時間内に起動しなかったことを表す

    exit_code: 起動待機中にサーバが自分で終了した場合の終了コード、まだ動作中ならNone
    log_path: サーバのログのパス
    """

    def __init__(self, log_path, exit_code=None):
        """
        @brief 起動しなかったサーバのログのパスと終了コードを保持する

        Args:
            log_path: サーバのログのパス
            exit_code: 起動待機中にサーバが自分で終了した場合の終了コード、まだ動作中ならNone
        """
        super().__init__(f"サーバが起動しませんでした (ログ : {log_path})")
        self.exit_code = exit_code    # 起動待機中に自分で終了した場合の終了コード
        self.log_path = log_path      # サーバのログのパス


class Server:
    """
    @class Server
    @brief 隔離した一時ルートで起動した、計測用のhazkey-server

    XDGの各ディレクトリと証跡ファイルを一時ルートに作り、利用者の環境から切り離す
    サーバは別のプロセスグループで起動し、終了時はグループごと止める

    pb: 生成したbase_pb2モジュール
    root: 一時ルートのディレクトリ
    perf_path: 証跡ファイルのパス
    log_path: サーバの標準出力・標準エラーの保存先
    proc: サーバのプロセス
    sock: サーバへの接続
    exit_code: サーバが自分で終了した場合の終了コード、こちらが止めた場合はNone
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
            ServerStartError: 待機時間内にソケットへ接続できなかったか、待機中にサーバが自分で終了した場合
            RuntimeError: サーバを起動できなかった場合
        """
        self.pb = pb                                          # 生成したbase_pb2モジュール
        self.root = root                                      # 一時ルートのディレクトリ
        self.perf_path = os.path.join(root, "perf.jsonl")     # 証跡ファイルのパス
        self.log_path = os.path.join(root, "server.log")      # サーバの出力の保存先
        self.proc = None                                      # サーバのプロセス
        self.sock = None                                      # サーバへの接続
        self.exit_code = None                                 # サーバが自分で終了した場合の終了コード
        self._stop_sent = False                               # サーバへSIGTERMかSIGKILLを送ったかどうか
        dirs = {name: os.path.join(root, name) for name in ("runtime", "data", "config", "state", "cache")}
        for path in dirs.values():
            os.makedirs(path, mode=0o700)
        # サーバは自分が所有する通常ファイルのみを証跡の出力先に受け付けるため、先に0600で作っておく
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
            # 計測条件を変えるための指定 (例: Vulkanの融合の無効化) を、固定の設定より優先する
            env.update(extra_env)
        # extra_envのOMP_WAIT_POLICYを無効にしないよう、反映した後に加える
        apply_default_gomp_spincount(env)
        with open(self.log_path, "wb") as log:
            try:
                self.proc = subprocess.Popen([server_path], env=env, stdout=log, stderr=subprocess.STDOUT,
                                             start_new_session=True)
            except OSError as error:
                # 実行権限が無い等で起動できない場合も、呼び出し側が扱う起動失敗にそろえる
                raise RuntimeError(f"サーバを起動できませんでした : {error}") from error
        socket_path = os.path.join(dirs["runtime"], f"hazkey-community-server.{os.getuid()}.sock")
        deadline = time.monotonic() + SERVER_START_TIMEOUT_SEC
        try:
            while self.sock is None:
                if self.proc.poll() is not None:
                    raise ServerStartError(self.log_path, exit_code=self.proc.returncode)
                if time.monotonic() > deadline:
                    raise ServerStartError(self.log_path)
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
            # 呼び出し側はstopを呼べないため、起動待機で失敗したサーバはここで止める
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

    def stop(self, wait_exit=0.0):
        """
        @brief 接続を閉じ、サーバのプロセスグループを終了させる

        SIGTERMで10秒以内に終わらない場合はSIGKILLで止める
        信号を送る前にサーバ自身が終了していれば、その終了コードをexit_codeへ記録する

        Args:
            wait_exit: SIGTERMを送る前に自然終了を待機する秒数、0の場合は待機しない
        """
        if self.sock is not None:
            self.sock.close()
        if self.proc is None or self._stop_sent:
            return
        if self.proc.poll() is None and wait_exit > 0:
            try:
                self.proc.wait(timeout=wait_exit)
            except subprocess.TimeoutExpired:
                pass
        if self.proc.poll() is not None:
            # 信号を送る前に終了した場合は、サーバ自身の終了コードを記録する
            self.exit_code = self.proc.returncode
            return
        os.killpg(self.proc.pid, signal.SIGTERM)
        self._stop_sent = True
        try:
            self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            os.killpg(self.proc.pid, signal.SIGKILL)
            self.proc.wait()


def describe_exit_code(code):
    """
    @brief プロセスの終了コードを、利用者に分かる説明にする

    perf等のラッパーを挟むと、シグナル終了は128にシグナル番号を足した終了コードになる

    Args:
        code: プロセスの終了コード、Noneは終了していないことを表す

    Returns:
        終了の説明、codeがNoneの場合はNone
    """
    if code is None:
        return None
    if code == 0:
        return "正常終了"
    if code < 0:
        number = -code
        try:
            name = signal.Signals(number).name
        except ValueError:
            return f"シグナル {number} で終了"
        return f"シグナル {name} ({number}) で終了"
    if 129 <= code <= 192:
        number = code - 128
        try:
            name = signal.Signals(number).name
        except ValueError:
            return f"終了コード {code}"
        return f"終了コード {code} (シグナル {name} の可能性)"
    return f"終了コード {code}"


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
        device: 推論に使用するデバイス名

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


def select_devices(pb, args, server_path, work_dir, details=None):
    """
    @brief 計測に使用できるデバイスを、サーバ自身の判定 (GPUの隔離プローブを含む) から決める

    Args:
        pb: 生成したbase_pb2モジュール
        args: コマンドライン引数
        server_path: hazkey-serverの実行ファイル
        work_dir: 一時ルートの親ディレクトリ
        details: GPUの隔離プローブの結果を書き戻す辞書、Noneの場合は書き戻さない

    Returns:
        (計測するデバイス名のリスト、デバイス名から説明への辞書)
    """
    probe_root = os.path.join(work_dir, "probe")
    try:
        probe = Server(pb, server_path, args.lib_dir, args.dictionary, probe_root)
    except RuntimeError as error:
        if details is not None:
            details["probe_log_path"] = os.path.join(probe_root, "server.log")
            details["probe_exit_code"] = error.exit_code if isinstance(error, ServerStartError) else None
        raise
    try:
        config = probe.get_config()
    finally:
        probe.stop()
        if details is not None:
            details["probe_log_path"] = probe.log_path
            details["probe_exit_code"] = probe.exit_code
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


def base_config(server, infer_limit, model_path, device):
    """
    @brief 各計測に共通する条件を設定した設定を作る

    共通の条件は、モデルとデバイス、推論回数の上限、学習の無効化である
    学習による候補や推論の量の変化を防ぐため、履歴を使用せず新しい履歴も保存しない

    Args:
        server: 起動済みのServer
        infer_limit: 1回の候補生成で行う推論回数の上限
        model_path: モデルのパス、Noneの場合はZenzaiを無効にする
        device: 推論に使用するデバイス名 (CPU、Vulkan0等)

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
    @brief 計測に使用するサーバ・共有ライブラリ・変換辞書を指定するオプションを追加する

    Args:
        parser: 追加先のArgumentParser
        server_help: hazkey-serverを探す順の説明
    """
    parser.add_argument("--prefix", help="インストール先 (/opt/hazkey-community等、CMAKE_INSTALL_PREFIXの値)")
    parser.add_argument("--build-dir", help="CMakeのビルドディレクトリ (指定時はその配下のサーバを優先)")
    parser.add_argument("--server", help=f"hazkey-serverの実行ファイル ({server_help})")
    parser.add_argument("--lib-dir", help="llama.cppの共有ライブラリの場所 (既定はサーバの場所から決める)")
    parser.add_argument("--dictionary", help="変換辞書のディレクトリ (既定はサーバと同じインストール先から探す)")


# 読みの読み込みと集計


@dataclass
class Reading:
    """
    @class Reading
    @brief 計測に使用する読みと周辺テキスト
    """
    reading: str    # ひらがなの読み
    left: str       # カーソルより前の文脈
    right: str      # カーソルより後ろの文脈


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


def latency_configure(server, args, model_path, device, learning=False):
    """
    @brief latency (neural_benchmark.py) の計測条件を設定して適用する

    neural_benchmark.pyのreportとneural_diagnose.pyも、この既定の計測条件を共有する
    右文脈と誤字訂正を有効にし、条件付けの話題・文体・好みを指定する

    Args:
        server: 起動済みのServer
        args: コマンドライン引数
        model_path: モデルのパス、Noneの場合はZenzaiを無効にする
        device: 推論に使用するデバイス名 (CPU、Vulkan0等)
        learning: Trueの場合は学習を有効にし、誤字訂正を無効にする (確定直後の計測用)
    """
    config, profile = base_config(server, args.infer_limit, model_path, device)
    profile.zenzai_contextual_mode = True
    profile.zenzai_right_context = True
    profile.zenzai_alignment_separator = False
    profile.zenzai_topic = args.topic
    profile.zenzai_style = args.style
    profile.zenzai_preference = args.preference
    profile.use_rich_candidates = False
    profile.use_typo_correction = not learning
    if learning:
        profile.use_input_history = True
        profile.stop_store_new_history = False
    server.set_config(config)


# レポートの匿名化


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


# インストールの検出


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

    サーバと同じインストール先 (ビルドツリーのサーバはソースツリー) の辞書のみを使用する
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
    # 選んだサーバに対応する共有ライブラリのみを使用する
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
    @brief 計測に使用するサーバ・変換辞書・共有ライブラリを決める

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


# 環境情報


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
    @brief VulkanドライバのパッケージからMesaのバージョンを読む

    rpmはmesa-vulkan-drivers、無ければmesa-dri-driversを、dpkgはmesa-vulkan-driversを調べる

    Returns:
        バージョンとパッケージ名の文字列、取れない場合はNone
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
        機種名、どちらも使用できない場合は不明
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
        CPUの名前と論理コア数、読めない場合は論理コア数のみ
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

    # 共存する別のインストールのバージョンを載せないため、選んだ実行ファイルを含むパッケージのみを調べる
    path = os.path.realpath(server_path)
    if shutil.which("rpm"):
        version = query(["rpm", "-qf", path, "--queryformat", "%{VERSION}"])
        if version:
            return version
    if shutil.which("dpkg-query"):
        # -Sはパターン検索のため、パスが完全に一致する行の所有パッケージのみを使用する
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


# クロックとログ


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


def parse_cpuinfo_mhz(text):
    """
    @brief /proc/cpuinfoの内容から、CPUごとの現在のクロック (MHz) を抜き出す

    Args:
        text: /proc/cpuinfoの内容

    Returns:
        cpu MHz行の値 (MHz) のリスト、該当する行が無い場合は空のリスト
    """
    values = []
    for line in text.splitlines():
        if line.startswith("cpu MHz"):
            try:
                values.append(float(line.split(":", 1)[1]))
            except (IndexError, ValueError):
                continue
    return values


def read_cpu_clock_mhz():
    """
    @brief CPUの現在のクロックを、/proc/cpuinfoのcpu MHzから読む

    amd-pstate-eppではscaling_cur_freqが実際のクロックと一致しないため、cpu MHzを優先する
    cpu MHzが無い環境では、/sysのscaling_cur_freqから読む

    Returns:
        cpu_clock_statsの辞書、読めない場合は空の辞書
    """
    try:
        with open("/proc/cpuinfo", encoding="utf-8", errors="replace") as f:
            frequencies = [value * 1000 for value in parse_cpuinfo_mhz(f.read())]
    except OSError:
        frequencies = []
    if frequencies:
        return cpu_clock_stats(frequencies)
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


def gpu_runtime_suspended(device_dir):
    """
    @brief GPUのデバイスがランタイムサスペンド中かどうかを調べる

    サスペンド中のGPUのsysfsを読むとGPUが起きてしまうため、クロックを読む前に確認する

    Args:
        device_dir: GPUのデバイスディレクトリ (power/runtime_statusを持つ)

    Returns:
        サスペンド中ならTrue、動作中または判定できない場合はFalse
    """
    try:
        with open(os.path.join(device_dir, "power", "runtime_status"), encoding="ascii") as f:
            return f.read().strip() in ("suspended", "suspending")
    except OSError:
        return False


def read_log_tail(path, line_count=20, max_chars=400):
    """
    @brief サーバのログの末尾を読み、長すぎる行を切り詰める

    Args:
        path: ログのパス
        line_count: 読む行数
        max_chars: 1行の長さの上限 (文字数)

    Returns:
        末尾の行のリスト、読めない場合は理由を1行のみ返す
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
    print("システムのpython3-protobufがprotocとバージョンが異なる場合は、仮想環境で pip install protobuf を試してください",
          file=sys.stderr)


# GGUFの要約

GGUF_MAGIC = b"GGUF"
GGUF_SUPPORTED_VERSIONS = (2, 3)
GGUF_MAX_KV_COUNT = 100000
GGUF_MAX_TENSOR_COUNT = 100000
GGUF_MAX_STRING_LEN = 16 * 1024 * 1024
GGUF_MAX_KEY_LEN = 256
GGUF_MAX_ARRAY_COUNT = 16 * 1024 * 1024
GGUF_MAX_ARRAY_DEPTH = 8
GGUF_MAX_DIMS = 16
GGUF_MAX_OFFSET = 1 << 40  # 1 TiB

GGUF_TYPE_STRING = 8
GGUF_TYPE_ARRAY = 9
GGUF_SCALAR_SIZES = {0: 1, 1: 1, 2: 2, 3: 2, 4: 4, 5: 4, 6: 4, 7: 1, 10: 8, 11: 8, 12: 8}
GGUF_INT_FORMATS = {0: "<B", 1: "<b", 2: "<H", 3: "<h", 4: "<I", 5: "<i", 10: "<Q", 11: "<q"}

# ggml_type -> (型名, ブロック要素数, ブロックのバイト数)
GGML_TYPE_INFO = {
    0: ("f32", 1, 4),
    1: ("f16", 1, 2),
    2: ("q4_0", 32, 18),
    3: ("q4_1", 32, 20),
    6: ("q5_0", 32, 22),
    7: ("q5_1", 32, 24),
    8: ("q8_0", 32, 34),
    9: ("q8_1", 32, 36),
    10: ("q2_K", 256, 84),
    11: ("q3_K", 256, 110),
    12: ("q4_K", 256, 144),
    13: ("q5_K", 256, 176),
    14: ("q6_K", 256, 210),
    15: ("q8_K", 256, 292),
    16: ("iq2_xxs", 256, 66),
    17: ("iq2_xs", 256, 74),
    18: ("iq3_xxs", 256, 98),
    19: ("iq1_S", 256, 50),
    20: ("iq4_nl", 32, 18),
    21: ("iq3_s", 256, 110),
    22: ("iq2_s", 256, 82),
    23: ("iq4_xs", 256, 136),
    24: ("i8", 1, 1),
    25: ("i16", 1, 2),
    26: ("i32", 1, 4),
    27: ("i64", 1, 8),
    28: ("f64", 1, 8),
    29: ("iq1_m", 256, 56),
    30: ("bf16", 1, 2),
    34: ("tq1_0", 256, 54),
    35: ("tq2_0", 256, 66),
    39: ("mxfp4", 32, 17),
    40: ("nvfp4", 64, 36),
    41: ("q1_0", 128, 18),
    42: ("q2_0", 64, 18),
    43: ("f8_e4m3", 1, 1),
}


def read_gguf_summary(path):
    """
    @brief GGUFファイルから量子化・アーキテクチャ・テンソルのバイト数の要約を読む

    通常ファイルのみを対象にし、KVはgeneral.file_typeとgeneral.architectureのみ値を読む
    それ以外のKV (tokenizer.*の配列・文字列等) は長さを読んでseekで飛ばす
    KVの数・テンソルの数・文字列長・オフセット等が上限を超えた場合や形式が不正な場合はNoneを返す

    Args:
        path: GGUFファイルのパス

    Returns:
        以下のキーを持つ辞書、読めない場合や上限超過・破損時はNone
        - file_type: intまたはNone (general.file_typeの値)
        - architecture: strまたはNone (general.architectureの値)
        - types: dict (型名 -> {"count": int, "bytes": int}、全テンソルを含む)
        - total_bytes: int (全テンソルのバイト数の合計、token_embd.weightを含む)
        - token_embd_bytes: int (token_embd.weightのバイト数、無ければ0)
        - tied_output: bool (output.weightが無い場合はTrue、ある場合はFalse)
    """
    try:
        fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK)
    except OSError:
        return None
    try:
        info = os.fstat(fd)
        if not stat.S_ISREG(info.st_mode):
            os.close(fd)
            return None
        file_size = info.st_size
        f = os.fdopen(fd, "rb")
    except OSError:
        os.close(fd)
        return None

    with f:
        def read_exact(size):
            if size < 0 or f.tell() + size > file_size:
                return None
            data = f.read(size)
            return data if len(data) == size else None

        def skip_bytes(size):
            if size < 0 or f.tell() + size > file_size:
                return False
            f.seek(size, os.SEEK_CUR)
            return True

        def read_u32():
            data = read_exact(4)
            return struct.unpack("<I", data)[0] if data is not None else None

        def read_u64():
            data = read_exact(8)
            return struct.unpack("<Q", data)[0] if data is not None else None

        def read_string(max_read_len):
            length = read_u64()
            if length is None or length > GGUF_MAX_STRING_LEN:
                return None, False
            if length > max_read_len:
                return None, skip_bytes(length)
            data = read_exact(length)
            if data is None:
                return None, False
            return data.decode("utf-8", errors="replace"), True

        def skip_value(value_type, depth=0):
            if depth > GGUF_MAX_ARRAY_DEPTH:
                return False
            if value_type in GGUF_SCALAR_SIZES:
                return skip_bytes(GGUF_SCALAR_SIZES[value_type])
            if value_type == GGUF_TYPE_STRING:
                length = read_u64()
                if length is None or length > GGUF_MAX_STRING_LEN:
                    return False
                return skip_bytes(length)
            if value_type == GGUF_TYPE_ARRAY:
                elem_type = read_u32()
                count = read_u64()
                if elem_type is None or count is None or count > GGUF_MAX_ARRAY_COUNT:
                    return False
                if elem_type in GGUF_SCALAR_SIZES:
                    return skip_bytes(count * GGUF_SCALAR_SIZES[elem_type])
                for _ in range(count):
                    if not skip_value(elem_type, depth + 1):
                        return False
                return True
            return False

        try:
            magic = read_exact(4)
            if magic != GGUF_MAGIC:
                return None
            version = read_u32()
            tensor_count = read_u64()
            kv_count = read_u64()
            if version not in GGUF_SUPPORTED_VERSIONS:
                return None
            if tensor_count is None or kv_count is None:
                return None
            if tensor_count > GGUF_MAX_TENSOR_COUNT or kv_count > GGUF_MAX_KV_COUNT:
                return None

            file_type = None
            architecture = None
            for _ in range(kv_count):
                key, ok = read_string(GGUF_MAX_KEY_LEN)
                if not ok:
                    return None
                value_type = read_u32()
                if value_type is None:
                    return None
                if key == "general.file_type" and value_type in GGUF_INT_FORMATS:
                    raw = read_exact(GGUF_SCALAR_SIZES[value_type])
                    if raw is None:
                        return None
                    file_type = int(struct.unpack(GGUF_INT_FORMATS[value_type], raw)[0])
                elif key == "general.architecture" and value_type == GGUF_TYPE_STRING:
                    value, ok = read_string(GGUF_MAX_STRING_LEN)
                    if not ok:
                        return None
                    architecture = value
                else:
                    if not skip_value(value_type):
                        return None

            types = {}
            total_bytes = 0
            token_embd_bytes = 0
            has_output_weight = False
            for _ in range(tensor_count):
                name, ok = read_string(GGUF_MAX_KEY_LEN)
                if not ok:
                    return None
                n_dims = read_u32()
                if n_dims is None or n_dims == 0 or n_dims > GGUF_MAX_DIMS:
                    return None
                dims_data = read_exact(n_dims * 8)
                if dims_data is None:
                    return None
                dims = struct.unpack(f"<{n_dims}Q", dims_data)
                ggml_type = read_u32()
                offset = read_u64()
                if ggml_type is None or offset is None:
                    return None
                if offset > file_size or offset > GGUF_MAX_OFFSET:
                    return None
                type_info = GGML_TYPE_INFO.get(ggml_type)
                if type_info is None:
                    return None
                type_name, blck_size, type_size = type_info
                if dims[0] % blck_size != 0:
                    return None
                tensor_bytes = (dims[0] // blck_size) * type_size
                for dim in dims[1:]:
                    tensor_bytes *= dim
                    if tensor_bytes > GGUF_MAX_OFFSET:
                        return None
                if tensor_bytes > GGUF_MAX_OFFSET:
                    return None
                entry = types.setdefault(type_name, {"count": 0, "bytes": 0})
                entry["count"] += 1
                entry["bytes"] += tensor_bytes
                total_bytes += tensor_bytes
                if name == "token_embd.weight":
                    token_embd_bytes += tensor_bytes
                elif name == "output.weight":
                    has_output_weight = True

            return {
                "file_type": file_type,
                "architecture": architecture,
                "types": types,
                "total_bytes": total_bytes,
                "token_embd_bytes": token_embd_bytes,
                "tied_output": not has_output_weight,
            }
        except (OSError, struct.error, ValueError):
            return None
