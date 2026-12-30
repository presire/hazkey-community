#!/usr/bin/env python3
"""
@file test_common.py
@brief neural_common.pyの読みの読み込み・インストールの検出・環境情報・サーバの終了状態を検査する

サーバやモデルを使用せずに、一時ディレクトリと置き換えたコマンドの結果のみで確かめる

使用方法: python3 -m unittest discover -s hazkey-server/benchmark -p 'test_*.py' -v
終了コード: 0 = 全て成功、1 = 失敗またはエラーがある
"""

import argparse
import io
import os
import struct
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import neural_common  # noqa: E402


class ReadingTests(unittest.TestCase):
    """
    @class ReadingTests
    @brief neural_common.pyの読みのファイルの読み込みと分位点の検査
    """

    def test_bundled_readings_match_document(self):
        """
        @brief 同梱の読みが、文書の計測条件 (135種、打鍵753回) と一致する
        """
        readings = neural_common.load_readings(os.path.join(neural_common.HERE, "readings.tsv"))
        self.assertEqual(len(readings), 135)
        self.assertEqual(sum(len(item.reading) for item in readings), 753)

    def test_load_readings_rejects_bad_row(self):
        """
        @brief 列数が3でない行を拒否する
        """
        with tempfile.NamedTemporaryFile("w", suffix=".tsv", encoding="utf-8", delete=False) as f:
            f.write("reading\tleft_context\tright_context\nかな\n")
        try:
            with self.assertRaises(ValueError):
                neural_common.load_readings(f.name)
        finally:
            os.unlink(f.name)

    def test_percentile_interpolates_and_rejects_empty(self):
        """
        @brief 並べ替えた値の間を線形補間して分位点を求め、空の場合はValueErrorにする
        """
        self.assertAlmostEqual(neural_common.percentile([40.0, 10.0, 30.0, 20.0], 0.9), 37.0)
        with self.assertRaises(ValueError):
            neural_common.percentile([], 0.5)


class InstallationTests(unittest.TestCase):
    """
    @class InstallationTests
    @brief neural_common.pyのサーバ・共有ライブラリ・辞書の検出の検査
    """

    def test_flatten_lib_dir_links_libraries_and_backends(self):
        """
        @brief libllama/とlibllama/backends/のファイルを、1つのディレクトリへシンボリックリンクで集める
        """
        with tempfile.TemporaryDirectory() as base:
            libllama = os.path.join(base, "libllama")
            backends = os.path.join(libllama, "backends")
            os.makedirs(backends)
            for path in (os.path.join(libllama, "libllama.so.1"), os.path.join(libllama, "libggml.so.0"),
                         os.path.join(backends, "libggml-cpu-haswell.so")):
                open(path, "w", encoding="utf-8").close()
            target = os.path.join(base, "flat")
            self.assertEqual(neural_common.flatten_lib_dir(libllama, target), 3)
            self.assertEqual(sorted(os.listdir(target)),
                             ["libggml-cpu-haswell.so", "libggml.so.0", "libllama.so.1"])
            self.assertTrue(all(os.path.islink(os.path.join(target, name)) for name in os.listdir(target)))

    def test_find_server_accepts_brackets_in_build_dir(self):
        """
        @brief ビルドディレクトリのパスに[]があっても、サーバの実行ファイルと共有ライブラリを見つける
        """
        with tempfile.TemporaryDirectory() as base:
            build_dir = os.path.join(base, "[開発]x", "build")
            products = os.path.join(build_dir, "hazkey-server/swift-build/out/Products/Release-linux-x86_64")
            os.makedirs(products)
            server = os.path.join(products, "hazkey-server")
            open(server, "w", encoding="utf-8").close()
            self.assertEqual(neural_common.find_server(build_dir), server)
            installed = os.path.join(build_dir, "hazkey-server/swift-build/release/hazkey-server")
            os.makedirs(os.path.dirname(installed))
            open(installed, "w", encoding="utf-8").close()
            self.assertEqual(neural_common.find_server(build_dir), installed)
            server = installed
            build_bin = os.path.join(build_dir, "bin")
            os.makedirs(build_bin)
            open(os.path.join(build_bin, "libllama.so.1"), "w", encoding="utf-8").close()
            args = argparse.Namespace(lib_dir=None, build_dir=build_dir)
            self.assertEqual(neural_common.resolve_lib_dir(args, server, base), build_bin)

    def test_first_existing_skips_missing_candidates(self):
        """
        @brief 候補の順に調べ、存在しないものを飛ばして最初の実在するものを返す
        """
        with tempfile.TemporaryDirectory() as base:
            existing = os.path.join(base, "server")
            open(existing, "w", encoding="utf-8").close()
            self.assertEqual(neural_common.first_existing([os.path.join(base, "none"), existing]), existing)
            self.assertIsNone(neural_common.first_existing([os.path.join(base, "none")]))
            self.assertEqual(neural_common.first_existing([base, existing], is_directory=True), base)

    def test_resolve_installation_finds_server_dictionary_and_libraries_under_prefix(self):
        """
        @brief --prefixのインストール先から、サーバ・同じインストール先の辞書・平坦化した共有ライブラリを決める
        """
        with tempfile.TemporaryDirectory() as base:
            prefix = os.path.join(base, "[opt]", "hazkey-community")
            server_dir = os.path.join(prefix, "lib", "x86_64-linux-gnu", "hazkey-community")
            os.makedirs(os.path.join(server_dir, "libllama", "backends"))
            server = os.path.join(server_dir, "hazkey-community-server")
            for path in (server, os.path.join(server_dir, "libllama", "libllama.so.1"),
                         os.path.join(server_dir, "libllama", "backends", "libggml-cpu-haswell.so")):
                open(path, "w", encoding="utf-8").close()
            dictionary = os.path.join(prefix, "share", "hazkey-community", "Dictionary")
            os.makedirs(dictionary)
            args = argparse.Namespace(prefix=prefix, build_dir=None, server=None, lib_dir=None,
                                                       dictionary=None)
            with mock.patch("sys.stderr", io.StringIO()):
                self.assertEqual(neural_common.resolve_installation(args, base, build_first=True), server)
            self.assertEqual(neural_common.install_prefix_of(server), prefix)
            self.assertEqual(args.dictionary, dictionary)
            self.assertEqual(sorted(os.listdir(args.lib_dir)), ["libggml-cpu-haswell.so", "libllama.so.1"])

            # 指定した場所に無ければ、他のインストール先や別の辞書へ進まない
            for missing in (dict(prefix=os.path.join(base, "none")), dict(build_dir=os.path.join(base, "none"))):
                missing_args = argparse.Namespace(**{**vars(args), "prefix": None,
                                                                      "dictionary": None, **missing})
                with mock.patch("sys.stderr", io.StringIO()):
                    self.assertIsNone(neural_common.resolve_installation(missing_args, base, build_first=True))
            os.rmdir(dictionary)
            args.dictionary = None
            with mock.patch("sys.stderr", io.StringIO()):
                self.assertIsNone(neural_common.resolve_installation(args, base, build_first=True))


class EnvironmentTests(unittest.TestCase):
    """
    @class EnvironmentTests
    @brief neural_common.pyの環境情報の取得と匿名化の検査
    """

    def test_sanitize_replaces_home_and_user(self):
        """
        @brief ホームディレクトリとユーザー名を伏せ字にし、ほかの文字列は変えない
        """
        text = "/home/tester/work/tester.log (openSUSE)"
        self.assertEqual(neural_common.sanitize_text(text, home="/home/tester", user="tester"),
                         "<HOME>/work/<USER>.log (openSUSE)")
        data = {"path": "/home/tester/a", "items": ["tester", 3]}
        self.assertEqual(neural_common.sanitize_data(data, home="/home/tester", user="tester"),
                         {"path": "<HOME>/a", "items": ["<USER>", 3]})

    def test_sanitize_replaces_hostname_but_skips_short_and_localhost(self):
        """
        @brief ホスト名を伏せ字にし、空・localhost・3文字以下は置換しない
        """
        with mock.patch.object(neural_common.socket, "gethostname", return_value="build-box"):
            self.assertEqual(neural_common.sanitize_text(
                "build-box /home/tester tester", home="/home/tester", user="tester"),
                "<HOST> <HOME> <USER>")
            self.assertEqual(neural_common.sanitize_data(
                {"host": "build-box"}, home="/home/tester", user="tester"),
                {"host": "<HOST>"})
        for host in ("", "localhost", "localhost.localdomain", "abc"):
            with mock.patch.object(neural_common.socket, "gethostname", return_value=host):
                self.assertEqual(neural_common.sanitize_text(
                    f"{host} /home/tester", home="/home/tester", user="tester"),
                    f"{host} <HOME>")

    def test_machine_model_joins_dmi_values_and_rejects_placeholders(self):
        """
        @brief DMIのベンダー名と製品名を結合し、汎用のプレースホルダのみの時は不明にする
        """
        self.assertEqual(neural_common.format_machine_model("DELL\n", " Inspiron 5570 "),
                         "DELL Inspiron 5570")
        self.assertEqual(neural_common.format_machine_model("Default string", "System Product Name"),
                         "不明")
        self.assertEqual(neural_common.format_machine_model("To be filled by O.E.M.", "Inspiron 5570"),
                         "Inspiron 5570")

    def test_power_warnings_detect_battery_saver_and_load(self):
        """
        @brief バッテリー駆動・power-saver・高負荷の時のみ警告する
        """
        warnings = neural_common.power_warnings("power-saver", False, 3.0)
        self.assertEqual(len(warnings), 3)
        self.assertIn("バッテリー", warnings[0])
        self.assertIn("power-saver", warnings[1])
        self.assertIn("負荷平均", warnings[2])
        self.assertEqual(neural_common.power_warnings("balanced", True, 0.5), [])
        self.assertEqual(neural_common.power_warnings("balanced", None, 0.5), [])

    def test_mesa_package_version_falls_back(self):
        """
        @brief Mesaのバージョンがvulkaninfoから取れない時、rpmの失敗後に別パッケージやdpkgへ切り替える
        Hazkey Communityのバージョンはパスが一致するパッケージから取る
        """
        def fake_run(command, **kwargs):
            self.assertIn("timeout", kwargs)
            if command[0] == "rpm" and "mesa-vulkan-drivers" in command:
                return mock.Mock(returncode=1, stdout="")
            if command[0] == "rpm":
                return mock.Mock(returncode=0, stdout="25.0.1-2.1")
            return mock.Mock(returncode=0, stdout="25.0.2-1")

        with mock.patch.object(neural_common.shutil, "which", return_value="/usr/bin/tool"), \
                mock.patch.object(neural_common.subprocess, "run", side_effect=fake_run):
            self.assertEqual(neural_common.read_mesa_package_version(), "25.0.1-2.1 (mesa-dri-drivers)")

        def dpkg_run(command, **kwargs):
            self.assertEqual(command[0], "dpkg-query")
            return mock.Mock(returncode=0, stdout="25.0.3-1")

        with mock.patch.object(neural_common.shutil, "which",
                               side_effect=lambda name: "/usr/bin/dpkg-query" if name == "dpkg-query" else None), \
                mock.patch.object(neural_common.subprocess, "run", side_effect=dpkg_run):
            self.assertEqual(neural_common.read_mesa_package_version(), "25.0.3-1 (mesa-vulkan-drivers)")

        # Hazkey Communityのバージョンは、パスが完全に一致する行のパッケージのみから取る
        server = "/opt/h[1]/hazkey-community-server"

        def owner_run(command, **kwargs):
            if command[1] == "-S":
                return mock.Mock(returncode=0, stdout=f"other: /opt/h1/hazkey-community-server\nhazkey:amd64: {server}")
            return mock.Mock(returncode=0, stdout="0.2.51" if command[-1] == "hazkey:amd64" else "9.9.9")

        with mock.patch.object(neural_common.shutil, "which",
                               side_effect=lambda name: "/usr/bin/dpkg-query" if name == "dpkg-query" else None), \
                mock.patch.object(neural_common.os.path, "realpath", side_effect=lambda path: path), \
                mock.patch.object(neural_common.subprocess, "run", side_effect=owner_run):
            self.assertEqual(neural_common.detect_hazkey_version(server), "0.2.51")

    def test_cpu_clock_parses_cpuinfo_and_summarizes_khz(self):
        """
        @brief /proc/cpuinfoの複数のcpu MHz行から値 (MHz) を取り出し、該当行が無い場合は空のリストを返す
        kHzの値は0を除いて最大と平均 (MHz) にまとめる
        """
        text = "processor\t: 0\ncpu MHz\t\t: 3200.5\n\nprocessor\t: 1\ncpu MHz\t\t: 5550\n"
        self.assertEqual(neural_common.parse_cpuinfo_mhz(text), [3200.5, 5550.0])
        self.assertEqual(neural_common.parse_cpuinfo_mhz("processor\t: 0\nBogoMIPS\t: 38.40\n"), [])
        self.assertEqual(neural_common.cpu_clock_stats([1000, 3000, 0]),
                         {"cpu_max_mhz": 3.0, "cpu_avg_mhz": 2.0})

    def test_gpu_runtime_suspended_reads_runtime_status(self):
        """
        @brief runtime_statusがsuspendedまたはsuspendingの場合のみ、電源が切れているとみなす
        """
        with tempfile.TemporaryDirectory() as base:
            for card, status in (("card0", "suspended"), ("card1", "active"), ("card2", "suspending"),
                                 ("card3", "unsupported")):
                power = os.path.join(base, card, "device", "power")
                os.makedirs(power)
                with open(os.path.join(power, "runtime_status"), "w", encoding="ascii") as f:
                    f.write(status + "\n")
            os.makedirs(os.path.join(base, "card4", "device"))
            for card, expected in (("card0", True), ("card1", False), ("card2", True), ("card3", False),
                                   ("card4", False)):
                self.assertEqual(neural_common.gpu_runtime_suspended(os.path.join(base, card, "device")), expected)

    def test_read_log_tail_truncates_and_reports_errors(self):
        """
        @brief 失敗した計測のログ末尾を読み、長い行を切り詰め、読めない場合は理由を返す
        """
        with tempfile.TemporaryDirectory() as base:
            path = os.path.join(base, "server.log")
            with open(path, "w", encoding="utf-8") as f:
                f.write("a\nb\nc\nabcdefgh\n")
            self.assertEqual(neural_common.read_log_tail(path, line_count=2, max_chars=5),
                             ["c", "abcde…"])
            empty = os.path.join(base, "empty.log")
            open(empty, "w", encoding="utf-8").close()
            self.assertEqual(neural_common.read_log_tail(empty), ["(ログが空です)"])
            self.assertEqual(neural_common.read_log_tail(os.path.join(base, "none.log")),
                             ["(ログを読み込めませんでした)"])
            self.assertEqual(neural_common.read_log_tail(None), ["(ログのパスがありません)"])


class ServerTests(unittest.TestCase):
    """
    @class ServerTests
    @brief neural_common.pyのサーバの終了状態の検査
    """

    def test_describe_exit_code_covers_signal_and_code_forms(self):
        """
        @brief 終了コードを、正常終了・シグナル終了・128加算の終了コードの説明にする
        """
        self.assertIsNone(neural_common.describe_exit_code(None))
        self.assertEqual(neural_common.describe_exit_code(0), "正常終了")
        self.assertEqual(neural_common.describe_exit_code(-11), "シグナル SIGSEGV (11) で終了")
        self.assertEqual(neural_common.describe_exit_code(-9), "シグナル SIGKILL (9) で終了")
        self.assertEqual(neural_common.describe_exit_code(-99), "シグナル 99 で終了")
        self.assertEqual(neural_common.describe_exit_code(139), "終了コード 139 (シグナル SIGSEGV の可能性)")
        self.assertEqual(neural_common.describe_exit_code(3), "終了コード 3")

    def test_default_gomp_spincount_keeps_user_choice(self):
        """
        @brief OpenMPの待機の指定が無い場合のみ、GOMP_SPINCOUNT=100を加える (空文字列も指定とする)
        """
        apply = neural_common.apply_default_gomp_spincount
        self.assertEqual(apply({}), {"GOMP_SPINCOUNT": "100"})
        for specified in ({"GOMP_SPINCOUNT": "0"}, {"GOMP_SPINCOUNT": ""},
                          {"OMP_WAIT_POLICY": "active"}, {"OMP_WAIT_POLICY": ""},
                          {"OMP_WAIT_POLICY_ALL": "passive"}):
            self.assertEqual(apply(dict(specified)), specified)

    def test_server_start_error_reports_self_exit_code(self):
        """
        @brief 起動待機中に自分でSIGSEGV終了したサーバは、終了コード-11を持つServerStartErrorになる
        """
        with tempfile.TemporaryDirectory() as base:
            script = os.path.join(base, "fake-server.sh")
            with open(script, "w", encoding="utf-8") as f:
                f.write("#!/bin/sh\nkill -SEGV $$\n")
            os.chmod(script, 0o755)
            root = os.path.join(base, "root")
            with self.assertRaises(neural_common.ServerStartError) as caught:
                neural_common.Server(None, script, "/nonexistent-lib", "/nonexistent-dict", root)
            self.assertEqual(caught.exception.exit_code, -11)
            self.assertEqual(caught.exception.log_path, os.path.join(root, "server.log"))
            self.assertEqual(neural_common.describe_exit_code(caught.exception.exit_code),
                             "シグナル SIGSEGV (11) で終了")


def _gguf_str(text):
    """@brief合成GGUF用の文字列 (長さ + UTF-8バイト列)"""
    encoded = text.encode("utf-8")
    return struct.pack("<Q", len(encoded)) + encoded


def _gguf_kv(key, value_type, payload):
    """@brief合成GGUF用のメタデータKV"""
    return _gguf_str(key) + struct.pack("<I", value_type) + payload


def _gguf_tensor(name, dims, ggml_type, offset):
    """@brief合成GGUF用のテンソル情報"""
    return (_gguf_str(name) + struct.pack("<I", len(dims))
            + struct.pack(f"<{len(dims)}Q", *dims)
            + struct.pack("<IQ", ggml_type, offset))


def _build_synthetic_gguf(kvs, tensors, version=3, tensor_count=None, kv_count=None):
    """@briefテスト用の合成GGUFバイナリを作成する"""
    header = struct.pack(
        "<4sIQQ",
        b"GGUF",
        version,
        len(tensors) if tensor_count is None else tensor_count,
        len(kvs) if kv_count is None else kv_count,
    )
    return header + b"".join(kvs) + b"".join(tensors)


class GgufSummaryTests(unittest.TestCase):
    """
    @class GgufSummaryTests
    @brief neural_common.read_gguf_summaryの解析と上限検査
    """

    def test_skips_kv_and_summarizes_types_and_tied_embeddings(self):
        """
        @brief 不要なKV (配列・文字列) を読み飛ばし、型ごとの数とバイト数・token_embd・共有の埋め込みを返す
        """
        tokenizer_tokens = struct.pack("<IQ", 8, 2) + _gguf_str("あ") + _gguf_str("い")
        tokenizer_scores = struct.pack("<IQ", 6, 3) + struct.pack("<3f", 1.0, 2.0, 3.0)
        kvs = [
            _gguf_kv("general.architecture", 8, _gguf_str("rwkv7")),
            _gguf_kv("tokenizer.ggml.tokens", 9, tokenizer_tokens),
            _gguf_kv("tokenizer.ggml.scores", 9, tokenizer_scores),
            _gguf_kv("tokenizer.ggml.model", 8, _gguf_str("gpt2")),
            _gguf_kv("general.file_type", 4, struct.pack("<I", 12)),
        ]
        # token_embd.weight: f16 [64, 4] -> 64 * 4 * 2 = 512 bytes
        # blk.0.attn.weight: q4_K [256, 2] -> 144 * 2 = 288 bytes
        # output.weightなし -> tied_output=True
        tensors_tied = [
            _gguf_tensor("token_embd.weight", [64, 4], 1, 0),
            _gguf_tensor("blk.0.attn.weight", [256, 2], 12, 0),
        ]
        with tempfile.TemporaryDirectory() as base:
            tied_path = os.path.join(base, "tied.gguf")
            with open(tied_path, "wb") as f:
                f.write(_build_synthetic_gguf(kvs, tensors_tied))
            summary = neural_common.read_gguf_summary(tied_path)
            self.assertEqual(summary, {
                "file_type": 12,
                "architecture": "rwkv7",
                "types": {
                    "f16": {"count": 1, "bytes": 512},
                    "q4_K": {"count": 1, "bytes": 288},
                },
                "total_bytes": 800,
                "token_embd_bytes": 512,
                "tied_output": True,
            })

            # output.weightあり -> tied_output=False
            # output.weight: q8_0 [32, 4] -> 34 * 4 = 136 bytes
            tensors_untied = tensors_tied + [_gguf_tensor("output.weight", [32, 4], 8, 0)]
            untied_path = os.path.join(base, "untied.gguf")
            with open(untied_path, "wb") as f:
                f.write(_build_synthetic_gguf(kvs, tensors_untied))
            summary_untied = neural_common.read_gguf_summary(untied_path)
            self.assertIsNotNone(summary_untied)
            self.assertFalse(summary_untied["tied_output"])
            self.assertEqual(summary_untied["token_embd_bytes"], 512)
            self.assertEqual(summary_untied["total_bytes"], 936)
            self.assertEqual(summary_untied["types"]["q8_0"], {"count": 1, "bytes": 136})

    def test_returns_none_when_limits_exceeded_or_not_regular_file(self):
        """
        @brief KV数・テンソル数・文字列長・オフセットの上限超過と通常ファイル以外でNoneを返す
        """
        with tempfile.TemporaryDirectory() as base:
            self.assertIsNone(neural_common.read_gguf_summary(base))

            cases = {
                "kv_limit.gguf": _build_synthetic_gguf(
                    [], [], kv_count=neural_common.GGUF_MAX_KV_COUNT + 1),
                "tensor_limit.gguf": _build_synthetic_gguf(
                    [], [], tensor_count=neural_common.GGUF_MAX_TENSOR_COUNT + 1),
                "str_limit.gguf": _build_synthetic_gguf(
                    [struct.pack("<Q", neural_common.GGUF_MAX_STRING_LEN + 1)], [], kv_count=1),
                "offset_limit.gguf": _build_synthetic_gguf(
                    [], [_gguf_tensor("w", [32], 0, 1024 * 1024)]),
                "bad_magic.gguf": b"NOTG" + b"\x00" * 32,
            }
            for name, content in cases.items():
                path = os.path.join(base, name)
                with open(path, "wb") as f:
                    f.write(content)
                self.assertIsNone(neural_common.read_gguf_summary(path), name)


if __name__ == "__main__":
    unittest.main()
