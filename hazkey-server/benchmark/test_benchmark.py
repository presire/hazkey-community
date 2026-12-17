#!/usr/bin/env python3
"""
@file test_benchmark.py
@brief zenzai_benchmark.pyの集計と表の整形を検査する

サーバやモデルを使わずに、証跡の集計と文書の表の形式だけを確かめる

使い方 : python3 -m unittest discover -s hazkey-server/benchmark -p 'test_*.py' -v
終了コード : 0 = 全て成功、1 = 失敗またはエラーがある
"""

import io
import os
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import zenzai_benchmark  # noqa: E402


def candidates_event(seq, generation_ms, inference_ms=0.0, draft_ms=0.0, inference_count=0, fed_tokens=0):
    """
    @brief 候補生成1回分の証跡を作る

    Args:
        seq: 証跡の通番
        generation_ms: 候補生成の所要時間 (ミリ秒)
        inference_ms: ニューラル推論の所要時間 (ミリ秒)、0の場合は記録しない
        draft_ms: ドラフト生成の所要時間 (ミリ秒)、0の場合は記録しない
        inference_count: ニューラル推論の回数
        fed_tokens: モデルへ送ったトークン数

    Returns:
        証跡のJSONを辞書にしたもの
    """
    stages = {"candidate_generation_ms": generation_ms}
    if inference_ms:
        stages["zenzai_inference_ms"] = inference_ms
    if draft_ms:
        stages["zenzai_draft_ms"] = draft_ms
    return {"seq": seq, "type": "getCandidates", "stages": stages,
            "counters": {"zenzai_inference_count": inference_count, "zenzai_fed_tokens": fed_tokens}}


class CandidateLatencyTests(unittest.TestCase):
    """
    @class CandidateLatencyTests
    @brief zenzai_benchmark.pyのlatencyの集計と整形の検査
    """

    def test_summarize_skips_warmup_and_other_requests(self):
        """
        @brief 慣らしの要求と、候補生成以外の要求を集計から除く
        """
        events = [
            candidates_event(1, 100.0, 90.0, inference_count=5),
            {"seq": 2, "type": "inputChar", "stages": {}},
            candidates_event(3, 4.0, 2.0, 1.0, inference_count=1),
            candidates_event(4, 6.0, 3.0, 0.0, inference_count=2),
        ]
        summary = zenzai_benchmark.summarize(events, first_seq=2)
        self.assertEqual(summary.count, 2)
        self.assertAlmostEqual(summary.average_ms, 5.0)
        self.assertAlmostEqual(summary.inference_ratio, 0.5)
        self.assertAlmostEqual(summary.draft_ratio, 0.6)
        self.assertEqual(summary.inference_count, 3)

    def test_summarize_returns_none_without_candidates(self):
        """
        @brief 候補生成の証跡が無い場合はNoneを返す
        """
        self.assertIsNone(zenzai_benchmark.summarize([{"seq": 1, "type": "inputChar"}], first_seq=1))

    def test_format_table_matches_document(self):
        """
        @brief セルと表が文書の表と同じ形式になる
        """
        summary = zenzai_benchmark.Summary(888, 6.44, 0.513, 0.6, 100)
        cells = {("CPU", "zenz-v3.2-small"): zenzai_benchmark.latency_format_cell(summary)}
        table = zenzai_benchmark.latency_format_table(["CPU", "Vulkan0"], ["zenz-v3.2-small", "jinen"], cells)
        self.assertEqual(table.splitlines(), [
            "| 構成 | zenz-v3.2-small | jinen |",
            "|:---|---:|---:|",
            "| CPU | 約6.4[ms]<br>(約51[%]) | - |",
            "| Vulkan0 | - | - |",
        ])
        self.assertEqual(zenzai_benchmark.latency_format_cell(summary, with_ratio=False), "約6.4[ms]")

    def test_bundled_readings_match_document(self):
        """
        @brief 同梱の読みが、文書の計測条件 (135種、打鍵753回) と一致する
        """
        readings = zenzai_benchmark.load_readings(os.path.join(zenzai_benchmark.HERE, "readings.tsv"))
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
                zenzai_benchmark.load_readings(f.name)
        finally:
            os.unlink(f.name)


class LongReadingLatencyTests(unittest.TestCase):
    """
    @class LongReadingLatencyTests
    @brief zenzai_benchmark.pyのlong-readingの、読みの読み込みと表の整形の検査
    """

    def test_bundled_readings_cover_30_to_75_chars(self):
        """
        @brief 同梱の読みが、文書の計測条件 (30〜75文字を5文字刻みの10種) と一致する
        """
        readings = zenzai_benchmark.load_long_readings(
            os.path.join(zenzai_benchmark.HERE, "long_readings.tsv"))
        self.assertEqual([len(reading) for reading, _ in readings], list(range(30, 80, 5)))

    def test_format_long_table_sorts_by_length(self):
        """
        @brief 文字数の昇順に並べ、計測していないセルを - にする
        """
        medians = {"zenz": {"かなかな": 18.84, "かな": 7.6}}
        table = zenzai_benchmark.long_format_table(["かなかな", "かな"], ["zenz", "jinen"], medians)
        self.assertEqual(table.splitlines(), [
            "| 読みの文字数 | zenz | jinen |",
            "|---:|---:|---:|",
            "| 2 | 約7.6[ms] | - |",
            "| 4 | 約18.8[ms] | - |",
        ])


class CpuDecodeTableTests(unittest.TestCase):
    """
    @class CpuDecodeTableTests
    @brief zenzai_benchmark.pyのcpu-decodeの、集計と整形の検査

    BENCH_OUTPUT : hazkey-decode-benchの標準出力を模した文字列、ヘッダ行とログの混入行を含む
    """

    BENCH_OUTPUT = "\n".join([
        "#model\tdevice\ttokens\tlogits\tmedian_ms\tp90_ms\tmin_ms\tmean_ms\titers",
        "llama_model_loader: ログの混入",
        "zenz.gguf\tCPU\t1\tall\t1.520\t1.600\t1.400\t1.530\t30",
        "zenz.gguf\tCPU\t6\tall\t4.380\t4.500\t4.200\t4.390\t30",
    ])

    def test_parse_bench_tsv_and_select_medians(self):
        """
        @brief ヘッダとログの行を読み飛ばし、トークン数ごとの中央値を取り出す
        """
        rows = zenzai_benchmark.parse_bench_tsv(self.BENCH_OUTPUT)
        self.assertEqual(len(rows), 2)
        self.assertEqual(zenzai_benchmark.select_medians(rows), (1.52, 4.38))
        self.assertIsNone(zenzai_benchmark.select_medians(rows[:1]))
        with self.assertRaises(ValueError):
            zenzai_benchmark.parse_bench_tsv("zenz.gguf\tCPU\t1\tall\tx\t1\t1\t1\t30")

    def test_format_markdown_table_matches_document(self):
        """
        @brief 表が文書の表と同じ形式になり、計測できなかったセルを注記する
        """
        table = zenzai_benchmark.TableData()
        table.cells[("zenz", "AVX2")] = zenzai_benchmark.CellResult(medians=(1.52, 4.38))
        table.cells[("zenz", "AVX-512")] = zenzai_benchmark.CellResult(note="非対応")
        self.assertEqual(zenzai_benchmark.decode_format_table(["zenz"], ["AVX2", "AVX-512"], table).splitlines(), [
            "| モデル (1トークン / 6トークン) | AVX2 | AVX-512 |",
            "|:---|---:|---:|",
            "| zenz | 1.5 / 4.4[ms] | - |",
            "",
            "計測できなかったセル:",
            "- zenz / AVX-512: 非対応",
        ])


class ReportTests(unittest.TestCase):
    """
    @class ReportTests
    @brief zenzai_benchmark.pyのreportの、集計と検出とレポートの整形の検査
    """

    def test_summarize_detail_reports_percentiles(self):
        """
        @brief 候補生成1回ごとの値から、p50・p90・p99・最大値と推論の割合を求める
        """
        events = [
            candidates_event(1, 100.0, 50.0, inference_count=5),
            candidates_event(2, 10.0, 5.0, inference_count=1),
            candidates_event(3, 20.0, 10.0, inference_count=2),
            candidates_event(4, 30.0, 15.0, inference_count=3),
            candidates_event(5, 40.0, 20.0, inference_count=4),
        ]
        summary = zenzai_benchmark.summarize_detail(events, first_seq=2)
        self.assertEqual(summary.count, 4)
        self.assertAlmostEqual(summary.average_ms, 25.0)
        self.assertAlmostEqual(summary.p50_ms, 25.0)
        self.assertAlmostEqual(summary.p90_ms, 37.0)
        self.assertAlmostEqual(summary.p99_ms, 39.7)
        self.assertAlmostEqual(summary.max_ms, 40.0)
        self.assertAlmostEqual(summary.inference_ratio, 0.5)
        self.assertEqual(summary.inference_count, 10)
        self.assertEqual(summary.values, [10.0, 20.0, 30.0, 40.0])
        self.assertIsNone(zenzai_benchmark.summarize_detail([{"seq": 1, "type": "inputChar"}], first_seq=1))
        with self.assertRaises(ValueError):
            zenzai_benchmark.percentile([], 0.5)

    def test_sanitize_replaces_home_and_user(self):
        """
        @brief ホームディレクトリとユーザー名を伏せ字にし、ほかの文字列は変えない
        """
        text = "/home/tester/work/tester.log (openSUSE)"
        self.assertEqual(zenzai_benchmark.sanitize_text(text, home="/home/tester", user="tester"),
                         "<HOME>/work/<USER>.log (openSUSE)")
        data = {"path": "/home/tester/a", "items": ["tester", 3]}
        self.assertEqual(zenzai_benchmark.sanitize_data(data, home="/home/tester", user="tester"),
                         {"path": "<HOME>/a", "items": ["<USER>", 3]})

    def test_sanitize_replaces_hostname_but_skips_short_and_localhost(self):
        """
        @brief ホスト名を伏せ字にし、空・localhost・3文字以下は置換しない
        """
        with mock.patch.object(zenzai_benchmark.socket, "gethostname", return_value="build-box"):
            self.assertEqual(zenzai_benchmark.sanitize_text(
                "build-box /home/tester tester", home="/home/tester", user="tester"),
                "<HOST> <HOME> <USER>")
            self.assertEqual(zenzai_benchmark.sanitize_data(
                {"host": "build-box"}, home="/home/tester", user="tester"),
                {"host": "<HOST>"})
        for host in ("", "localhost", "localhost.localdomain", "abc"):
            with mock.patch.object(zenzai_benchmark.socket, "gethostname", return_value=host):
                self.assertEqual(zenzai_benchmark.sanitize_text(
                    f"{host} /home/tester", home="/home/tester", user="tester"),
                    f"{host} <HOME>")

    def test_flatten_lib_dir_links_libraries_and_backends(self):
        """
        @brief libllama/とlibllama/backends/のファイルを、1つのディレクトリへsymlinkで集める
        """
        with tempfile.TemporaryDirectory() as base:
            libllama = os.path.join(base, "libllama")
            backends = os.path.join(libllama, "backends")
            os.makedirs(backends)
            for path in (os.path.join(libllama, "libllama.so.1"), os.path.join(libllama, "libggml.so.0"),
                         os.path.join(backends, "libggml-cpu-haswell.so")):
                open(path, "w", encoding="utf-8").close()
            target = os.path.join(base, "flat")
            self.assertEqual(zenzai_benchmark.flatten_lib_dir(libllama, target), 3)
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
            self.assertEqual(zenzai_benchmark.find_server(build_dir), server)
            installed = os.path.join(build_dir, "hazkey-server/swift-build/release/hazkey-server")
            os.makedirs(os.path.dirname(installed))
            open(installed, "w", encoding="utf-8").close()
            self.assertEqual(zenzai_benchmark.find_server(build_dir), installed)
            server = installed
            build_bin = os.path.join(build_dir, "bin")
            os.makedirs(build_bin)
            open(os.path.join(build_bin, "libllama.so.1"), "w", encoding="utf-8").close()
            args = zenzai_benchmark.argparse.Namespace(lib_dir=None, build_dir=build_dir)
            self.assertEqual(zenzai_benchmark.resolve_lib_dir(args, server, base), build_bin)

    def test_first_existing_skips_missing_candidates(self):
        """
        @brief 候補の順に調べ、存在しないものを飛ばして最初の実在するものを返す
        """
        with tempfile.TemporaryDirectory() as base:
            existing = os.path.join(base, "server")
            open(existing, "w", encoding="utf-8").close()
            self.assertEqual(zenzai_benchmark.first_existing([os.path.join(base, "none"), existing]), existing)
            self.assertIsNone(zenzai_benchmark.first_existing([os.path.join(base, "none")]))
            self.assertEqual(zenzai_benchmark.first_existing([base, existing], is_directory=True), base)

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
            args = zenzai_benchmark.argparse.Namespace(prefix=prefix, build_dir=None, server=None, lib_dir=None,
                                                       dictionary=None)
            with mock.patch("sys.stderr", io.StringIO()):
                self.assertEqual(zenzai_benchmark.resolve_installation(args, base, build_first=True), server)
            self.assertEqual(zenzai_benchmark.install_prefix_of(server), prefix)
            self.assertEqual(args.dictionary, dictionary)
            self.assertEqual(sorted(os.listdir(args.lib_dir)), ["libggml-cpu-haswell.so", "libllama.so.1"])

            # 指定した場所に無ければ、他のインストール先や別の辞書へ進まない
            for missing in (dict(prefix=os.path.join(base, "none")), dict(build_dir=os.path.join(base, "none"))):
                missing_args = zenzai_benchmark.argparse.Namespace(**{**vars(args), "prefix": None,
                                                                      "dictionary": None, **missing})
                with mock.patch("sys.stderr", io.StringIO()):
                    self.assertIsNone(zenzai_benchmark.resolve_installation(missing_args, base, build_first=True))
            os.rmdir(dictionary)
            args.dictionary = None
            with mock.patch("sys.stderr", io.StringIO()):
                self.assertIsNone(zenzai_benchmark.resolve_installation(args, base, build_first=True))

    def test_machine_model_joins_dmi_values_and_rejects_placeholders(self):
        """
        @brief DMIのベンダー名と製品名を結合し、汎用のプレースホルダだけのときは不明にする
        """
        self.assertEqual(zenzai_benchmark.format_machine_model("DELL\n", " Inspiron 5570 "),
                         "DELL Inspiron 5570")
        self.assertEqual(zenzai_benchmark.format_machine_model("Default string", "System Product Name"),
                         "不明")
        self.assertEqual(zenzai_benchmark.format_machine_model("To be filled by O.E.M.", "Inspiron 5570"),
                         "Inspiron 5570")

    def test_report_cell_and_environment_table(self):
        """
        @brief レポートのセルがp50・平均・p90と推論の割合、推論1回とトークン1個あたりの時間になり、表の値をエスケープする
        """
        events = [
            candidates_event(1, 100.0, 90.0, inference_count=9, fed_tokens=90),
            candidates_event(2, 4.0, 2.0, inference_count=1, fed_tokens=4),
            candidates_event(3, 6.0, 4.0, inference_count=3, fed_tokens=12),
        ]
        summary = zenzai_benchmark.summarize_detail(events, first_seq=2)
        self.assertEqual((summary.inference_ms, summary.inference_count, summary.fed_tokens), (6.0, 4, 16))
        self.assertEqual(zenzai_benchmark.report_format_cell(summary),
                         "5.0 / 5.0 / 5.8[ms]<br>(推論 60[%])<br>(推論1回 1.50[ms]、1トークン 0.375[ms])")
        baseline = zenzai_benchmark.summarize_detail([candidates_event(1, 2.0)], first_seq=1)
        self.assertEqual(zenzai_benchmark.report_format_cell(baseline), "2.0 / 2.0 / 2.0[ms]<br>(推論 0[%])")
        self.assertEqual(zenzai_benchmark.report_format_cell(None), "-")
        table = zenzai_benchmark.format_value_table([("OS", "a|b"), ("CPU", "x\ny")])
        self.assertEqual(table.splitlines(), [
            "| 項目 | 値 |",
            "|:---|:---|",
            "| OS | a\\|b |",
            "| CPU | x y |",
        ])

    def test_report_conditions_record_only_performance_variables(self):
        """
        @brief 計測条件に性能に関わる環境変数だけを載せ、レポートでは伏せ字にする
        """
        args = zenzai_benchmark.parse_args(["report", "--quick", "--output", "/home/tester/out.md"])
        environ = {"GGML_VK_DISABLE_MMVQ": "1", "HAZKEY_ZENZAI_CPU_THREADS": "4",
                   "VK_DRIVER_FILES": "/home/tester/icd.json", "GITHUB_TOKEN": "secret", "HOME": "/home/tester"}
        conditions = dict(zenzai_benchmark.report_conditions(args, environ))
        self.assertEqual(conditions["環境変数"], "`GGML_VK_DISABLE_MMVQ=1`, `HAZKEY_ZENZAI_CPU_THREADS=4`, "
                                               "`VK_DRIVER_FILES=/home/tester/icd.json`")
        self.assertEqual(conditions["コマンド"], "`zenzai_benchmark.py report --quick --output /home/tester/out.md`")
        self.assertEqual(dict(zenzai_benchmark.report_conditions(args, {}))["環境変数"], "なし")
        with mock.patch.object(zenzai_benchmark.os.path, "expanduser", return_value="/home/tester"), \
                mock.patch.object(zenzai_benchmark.getpass, "getuser", return_value="tester"):
            report = zenzai_benchmark.build_report([("OS", "test")], [], [], [], [], True, 1,
                                                   conditions=list(conditions.items()))
        self.assertIn("## 計測条件", report)
        self.assertIn("<HOME>/icd.json", report)
        self.assertNotIn("tester", report)
        self.assertNotIn("secret", report)
        # バージョンの書き添えは、パッケージから検出できなかった時だけ求める
        self.assertNotIn("- Hazkey Communityのバージョン", report)
        unknown = zenzai_benchmark.build_report([("Hazkey Communityのバージョン", "不明")], [], [], [], [], True, 1)
        self.assertIn("- Hazkey Communityのバージョン", unknown)

    def test_power_warnings_detect_battery_saver_and_load(self):
        """
        @brief バッテリー駆動・power-saver・高負荷のときだけ警告する
        """
        warnings = zenzai_benchmark.power_warnings("power-saver", False, 3.0)
        self.assertEqual(len(warnings), 3)
        self.assertIn("バッテリー", warnings[0])
        self.assertIn("power-saver", warnings[1])
        self.assertIn("負荷平均", warnings[2])
        self.assertEqual(zenzai_benchmark.power_warnings("balanced", True, 0.5), [])
        self.assertEqual(zenzai_benchmark.power_warnings("balanced", None, 0.5), [])

    def test_build_report_sanitizes_model_labels_and_clock_cells(self):
        """
        @brief 結果表とクロック表の行・列・セルに含まれるユーザー名とホスト名を伏せ字にする
        """
        run = zenzai_benchmark.ReportRun(
            row="GPU build-box", model="tester-model.gguf", device="Vulkan0", fusion="融合あり",
            model_path="/home/tester/tester-model.gguf",
            clock_before={"cpu_max_mhz": 1000, "build-box_gpu": 500},
            clock_after={"cpu_max_mhz": 1100, "build-box_gpu": 600})
        with mock.patch.object(zenzai_benchmark.os.path, "expanduser", return_value="/home/tester"), \
                mock.patch.object(zenzai_benchmark.getpass, "getuser", return_value="tester"), \
                mock.patch.object(zenzai_benchmark.socket, "gethostname", return_value="build-box"):
            report = zenzai_benchmark.build_report(
                [("ユーザ", "tester")], [], [run], [("tester-model.gguf", "/home/tester/tester-model.gguf")],
                [], False, 1)
        self.assertNotIn("tester", report)
        self.assertNotIn("build-box", report)
        self.assertIn("<USER>-model.gguf", report)
        self.assertIn("<HOST>_gpu [MHz]", report)

    def test_read_log_tail_truncates_and_reports_errors(self):
        """
        @brief 失敗した計測のログ末尾を読み、長い行を切り詰め、読めない場合は理由を返す
        """
        with tempfile.TemporaryDirectory() as base:
            path = os.path.join(base, "server.log")
            with open(path, "w", encoding="utf-8") as f:
                f.write("a\nb\nc\nabcdefgh\n")
            self.assertEqual(zenzai_benchmark.read_log_tail(path, line_count=2, max_chars=5),
                             ["c", "abcde…"])
            empty = os.path.join(base, "empty.log")
            open(empty, "w", encoding="utf-8").close()
            self.assertEqual(zenzai_benchmark.read_log_tail(empty), ["(ログが空です)"])
            self.assertEqual(zenzai_benchmark.read_log_tail(os.path.join(base, "none.log")),
                             ["(ログを読み込めませんでした)"])
            self.assertEqual(zenzai_benchmark.read_log_tail(None), ["(ログのパスがありません)"])

    def test_extract_log_excerpts_selects_new_lines(self):
        """
        @brief Vulkan・融合・DMMVの調整・CPUバックエンド・モデルのバッファの行だけを抜き出す
        """
        with tempfile.TemporaryDirectory() as base:
            path = os.path.join(base, "server.log")
            lines = [
                "ggml_vulkan: uma: 1 fp16: 1 warp size: 32 shared memory: 65536 int dot: 1 matrix cores: 0",
                "hazkey fusion self-test: passed",
                "hazkey Vulkan DMMV row tuning (Intel Gen9): applied (deviceID 0x5917)",
                "load_backend: loaded CPU backend from /x/libggml-cpu-haswell.so",
                "llama_model_load: model buffer size = 123.45 MiB",
                "unrelated line",
            ]
            with open(path, "w", encoding="utf-8") as f:
                f.write("\n".join(lines + [lines[2]]) + "\n")
            self.assertEqual(zenzai_benchmark.extract_log_excerpts([path]), lines[:5])

    def test_clock_table_and_report_failure_section(self):
        """
        @brief クロックの前後を表にし、失敗した計測のログ末尾を伏せ字にしてレポートへ載せる
        """
        self.assertEqual(zenzai_benchmark.cpu_clock_stats([1000, 3000, 0]),
                         {"cpu_max_mhz": 3.0, "cpu_avg_mhz": 2.0})
        run = zenzai_benchmark.ReportRun(
            row="GPU 0 / 融合OFF", model="m", device="Vulkan0", fusion="融合OFF", model_path="/m.gguf",
            clock_before={"cpu_max_mhz": 4000, "cpu_avg_mhz": 3500, "card0 (pp_dpm_sclk)": 1100},
            clock_after={"cpu_max_mhz": 4100, "card0 (pp_dpm_sclk)": 1200})
        table = zenzai_benchmark.format_clock_table([run])
        self.assertIn("| 計測 | CPU最大 [MHz] | CPU平均 [MHz] | card0 (pp_dpm_sclk) [MHz] |", table)
        self.assertIn("| GPU 0 / 融合OFF / m | 4000 → 4100 | 3500 → 取得できません | 1100 → 1200 |", table)
        empty = zenzai_benchmark.ReportRun(
            row="CPU", model="m", device="CPU", fusion="CPU", model_path="/m.gguf")
        self.assertEqual(zenzai_benchmark.format_clock_table([empty]), "取得できません")

        secret = os.path.join(os.path.expanduser("~"), "secret.log")
        failed = zenzai_benchmark.ReportRun(
            row="CPU", model="m", device="CPU", fusion="CPU", model_path="/m.gguf",
            problem="サーバが終了しました (ログ : /tmp/hzrep/run1/server.log)",
            log_path="/tmp/hzrep/run1/server.log", log_tail=[secret, "second line"])
        report = zenzai_benchmark.build_report([("OS", "test")], [], [failed], [("m", "/m.gguf")],
                                               ["excerpt"], False, 5)
        self.assertIn("### 計測前後のクロック", report)
        self.assertIn("## 失敗した組み合わせ", report)
        self.assertIn("ログの末尾:", report)
        self.assertEqual(report.count("/tmp/hzrep/run1/server.log"), 1)
        self.assertIn("<HOME>/secret.log", report)
        self.assertNotIn(secret, report)
        self.assertIn("メモリの種類・速度・チャネル数", report)
        self.assertIn("(自動では取得できません)", report)

    def test_mesa_package_version_falls_back(self):
        """
        @brief Mesaのバージョンがvulkaninfoから取れないとき、rpmの失敗後に別パッケージやdpkgへ切り替え、Hazkey Communityのバージョンはパスが一致するパッケージから取る
        """
        def fake_run(command, **kwargs):
            self.assertIn("timeout", kwargs)
            if command[0] == "rpm" and "mesa-vulkan-drivers" in command:
                return mock.Mock(returncode=1, stdout="")
            if command[0] == "rpm":
                return mock.Mock(returncode=0, stdout="25.0.1-2.1")
            return mock.Mock(returncode=0, stdout="25.0.2-1")

        with mock.patch.object(zenzai_benchmark.shutil, "which", return_value="/usr/bin/tool"), \
                mock.patch.object(zenzai_benchmark.subprocess, "run", side_effect=fake_run):
            self.assertEqual(zenzai_benchmark.read_mesa_package_version(), "25.0.1-2.1 (mesa-dri-drivers)")

        def dpkg_run(command, **kwargs):
            self.assertEqual(command[0], "dpkg-query")
            return mock.Mock(returncode=0, stdout="25.0.3-1")

        with mock.patch.object(zenzai_benchmark.shutil, "which",
                               side_effect=lambda name: "/usr/bin/dpkg-query" if name == "dpkg-query" else None), \
                mock.patch.object(zenzai_benchmark.subprocess, "run", side_effect=dpkg_run):
            self.assertEqual(zenzai_benchmark.read_mesa_package_version(), "25.0.3-1 (mesa-vulkan-drivers)")

        # Hazkey Communityのバージョンは、パスが完全に一致する行のパッケージだけから取る
        server = "/opt/h[1]/hazkey-community-server"

        def owner_run(command, **kwargs):
            if command[1] == "-S":
                return mock.Mock(returncode=0, stdout=f"other: /opt/h1/hazkey-community-server\nhazkey:amd64: {server}")
            return mock.Mock(returncode=0, stdout="0.2.51" if command[-1] == "hazkey:amd64" else "9.9.9")

        with mock.patch.object(zenzai_benchmark.shutil, "which",
                               side_effect=lambda name: "/usr/bin/dpkg-query" if name == "dpkg-query" else None), \
                mock.patch.object(zenzai_benchmark.os.path, "realpath", side_effect=lambda path: path), \
                mock.patch.object(zenzai_benchmark.subprocess, "run", side_effect=owner_run):
            self.assertEqual(zenzai_benchmark.detect_hazkey_version(server), "0.2.51")


if __name__ == "__main__":
    unittest.main()
