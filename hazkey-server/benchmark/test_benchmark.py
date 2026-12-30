#!/usr/bin/env python3
"""
@file test_benchmark.py
@brief neural_benchmark.pyの集計と表の整形を検査する

サーバやモデルを使用せずに、証跡の集計と文書の表の形式のみを確かめる

使用方法: python3 -m unittest discover -s hazkey-server/benchmark -p 'test_*.py' -v
終了コード: 0 = 全て成功、1 = 失敗またはエラーがある
"""

import os
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import neural_benchmark  # noqa: E402
import neural_common  # noqa: E402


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
    @brief neural_benchmark.pyのlatencyの集計と整形の検査
    """

    def test_summarize_skips_warmup_and_other_requests(self):
        """
        @brief ウォームアップの要求と、候補生成以外の要求を集計から除く
        """
        events = [
            candidates_event(1, 100.0, 90.0, inference_count=5),
            {"seq": 2, "type": "inputChar", "stages": {}},
            candidates_event(3, 4.0, 2.0, 1.0, inference_count=1),
            candidates_event(4, 6.0, 3.0, 0.0, inference_count=2),
        ]
        summary = neural_benchmark.summarize(events, first_seq=2)
        self.assertEqual(summary.count, 2)
        self.assertAlmostEqual(summary.average_ms, 5.0)
        self.assertAlmostEqual(summary.inference_ratio, 0.5)
        self.assertAlmostEqual(summary.draft_ratio, 0.6)
        self.assertEqual(summary.inference_count, 3)

    def test_summarize_returns_none_without_candidates(self):
        """
        @brief 候補生成の証跡が無い場合はNoneを返す
        """
        self.assertIsNone(neural_benchmark.summarize([{"seq": 1, "type": "inputChar"}], first_seq=1))

    def test_format_table_matches_document(self):
        """
        @brief セルと表が文書の表と同じ形式になる
        """
        summary = neural_benchmark.Summary(888, 6.44, 0.513, 0.6, 100)
        cells = {("CPU", "zenz-v3.2-small"): neural_benchmark.latency_format_cell(summary)}
        table = neural_benchmark.latency_format_table(["CPU", "Vulkan0"], ["zenz-v3.2-small", "jinen"], cells)
        self.assertEqual(table.splitlines(), [
            "| 構成 | zenz-v3.2-small | jinen |",
            "|:---|---:|---:|",
            "| CPU | 約6.4[ms]<br>(約51[%]) | - |",
            "| Vulkan0 | - | - |",
        ])
        self.assertEqual(neural_benchmark.latency_format_cell(summary, with_ratio=False), "約6.4[ms]")


class LongReadingLatencyTests(unittest.TestCase):
    """
    @class LongReadingLatencyTests
    @brief neural_benchmark.pyのlong-readingの、読みの読み込みと表の整形の検査
    """

    def test_bundled_readings_cover_30_to_75_chars(self):
        """
        @brief 同梱の読みが、文書の計測条件 (30〜75文字を5文字刻みの10種) と一致する
        """
        readings = neural_benchmark.load_long_readings(
            os.path.join(neural_benchmark.HERE, "long_readings.tsv"))
        self.assertEqual([len(reading) for reading, _ in readings], list(range(30, 80, 5)))

    def test_format_long_table_sorts_by_length(self):
        """
        @brief 文字数の昇順に並べ、計測していないセルを - にする
        """
        medians = {"zenz": {"かなかな": 18.84, "かな": 7.6}}
        table = neural_benchmark.long_format_table(["かなかな", "かな"], ["zenz", "jinen"], medians)
        self.assertEqual(table.splitlines(), [
            "| 読みの文字数 | zenz | jinen |",
            "|---:|---:|---:|",
            "| 2 | 約7.6[ms] | - |",
            "| 4 | 約18.8[ms] | - |",
        ])


class CpuDecodeTableTests(unittest.TestCase):
    """
    @class CpuDecodeTableTests
    @brief neural_benchmark.pyのcpu-decodeの、集計と整形の検査

    BENCH_OUTPUT: hazkey-decode-benchの標準出力を模した文字列、ヘッダ行とログの混入行を含む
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
        rows = neural_benchmark.parse_bench_tsv(self.BENCH_OUTPUT)
        self.assertEqual(len(rows), 2)
        self.assertEqual(neural_benchmark.select_medians(rows), (1.52, 4.38))
        self.assertIsNone(neural_benchmark.select_medians(rows[:1]))
        with self.assertRaises(ValueError):
            neural_benchmark.parse_bench_tsv("zenz.gguf\tCPU\t1\tall\tx\t1\t1\t1\t30")

    def test_format_markdown_table_matches_document(self):
        """
        @brief 表が文書の表と同じ形式になり、計測できなかったセルを注記する
        """
        table = neural_benchmark.TableData()
        table.cells[("zenz", "AVX2")] = neural_benchmark.CellResult(medians=(1.52, 4.38))
        table.cells[("zenz", "AVX-512")] = neural_benchmark.CellResult(note="非対応")
        self.assertEqual(neural_benchmark.decode_format_table(["zenz"], ["AVX2", "AVX-512"], table).splitlines(), [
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
    @brief neural_benchmark.pyのreportの、集計とレポートの整形の検査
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
        summary = neural_benchmark.summarize_detail(events, first_seq=2)
        self.assertEqual(summary.count, 4)
        self.assertAlmostEqual(summary.average_ms, 25.0)
        self.assertAlmostEqual(summary.p50_ms, 25.0)
        self.assertAlmostEqual(summary.p90_ms, 37.0)
        self.assertAlmostEqual(summary.p99_ms, 39.7)
        self.assertAlmostEqual(summary.max_ms, 40.0)
        self.assertAlmostEqual(summary.inference_ratio, 0.5)
        self.assertEqual(summary.inference_count, 10)
        self.assertEqual(summary.values, [10.0, 20.0, 30.0, 40.0])
        self.assertIsNone(neural_benchmark.summarize_detail([{"seq": 1, "type": "inputChar"}], first_seq=1))

    def test_report_cell_and_environment_table(self):
        """
        @brief レポートのセルにp50・平均・p90と推論の割合、推論1回とトークン1個あたりの時間を載せ、表の値をエスケープする
        """
        events = [
            candidates_event(1, 100.0, 90.0, inference_count=9, fed_tokens=90),
            candidates_event(2, 4.0, 2.0, inference_count=1, fed_tokens=4),
            candidates_event(3, 6.0, 4.0, inference_count=3, fed_tokens=12),
        ]
        summary = neural_benchmark.summarize_detail(events, first_seq=2)
        self.assertEqual((summary.inference_ms, summary.inference_count, summary.fed_tokens), (6.0, 4, 16))
        self.assertEqual(neural_benchmark.report_format_cell(summary),
                         "5.0 / 5.0 / 5.8[ms]<br>(推論 60[%])<br>(推論1回 1.50[ms]、1トークン 0.375[ms])")
        baseline = neural_benchmark.summarize_detail([candidates_event(1, 2.0)], first_seq=1)
        self.assertEqual(neural_benchmark.report_format_cell(baseline), "2.0 / 2.0 / 2.0[ms]<br>(推論 0[%])")
        self.assertEqual(neural_benchmark.report_format_cell(None), "-")
        table = neural_benchmark.format_value_table([("OS", "a|b"), ("CPU", "x\ny")])
        self.assertEqual(table.splitlines(), [
            "| 項目 | 値 |",
            "|:---|:---|",
            "| OS | a\\|b |",
            "| CPU | x y |",
        ])

    def test_report_conditions_record_only_performance_variables(self):
        """
        @brief 計測条件に性能に関わる環境変数のみを載せ、レポートでは伏せ字にする
        """
        args = neural_benchmark.parse_args(["report", "--quick", "--output", "/home/tester/out.md"])
        environ = {"GGML_VK_DISABLE_MMVQ": "1", "HAZKEY_ZENZAI_CPU_THREADS": "4",
                   "VK_DRIVER_FILES": "/home/tester/icd.json", "GITHUB_TOKEN": "secret", "HOME": "/home/tester"}
        conditions = dict(neural_benchmark.report_conditions(args, environ))
        self.assertEqual(conditions["環境変数"], "`GGML_VK_DISABLE_MMVQ=1`, `GOMP_SPINCOUNT=100`, "
                                               "`HAZKEY_ZENZAI_CPU_THREADS=4`, `VK_DRIVER_FILES=/home/tester/icd.json`")
        self.assertNotIn("GOMP_SPINCOUNT", environ)
        self.assertEqual(conditions["コマンド"], "`neural_benchmark.py report --quick --output /home/tester/out.md`")
        self.assertEqual(dict(neural_benchmark.report_conditions(args, {"OMP_WAIT_POLICY": "active"}))["環境変数"],
                         "`OMP_WAIT_POLICY=active`")
        with mock.patch.object(neural_common.os.path, "expanduser", return_value="/home/tester"), \
                mock.patch.object(neural_common.getpass, "getuser", return_value="tester"):
            report = neural_benchmark.build_report([("OS", "test")], [], [], [], [], True, 1,
                                                   conditions=list(conditions.items()))
        self.assertIn("## 計測条件", report)
        self.assertIn("<HOME>/icd.json", report)
        self.assertNotIn("tester", report)
        self.assertNotIn("secret", report)
        # バージョンの書き添えは、パッケージから検出できなかった時のみ求める
        self.assertNotIn("- Hazkey Communityのバージョン", report)
        unknown = neural_benchmark.build_report([("Hazkey Communityのバージョン", "不明")], [], [], [], [], True, 1)
        self.assertIn("- Hazkey Communityのバージョン", unknown)

    def test_build_report_sanitizes_model_labels_and_clock_cells(self):
        """
        @brief 結果表とクロック表の行・列・セルに含まれるユーザー名とホスト名を伏せ字にする
        """
        run = neural_benchmark.ReportRun(
            row="GPU build-box", model="tester-model.gguf", device="Vulkan0", fusion="融合あり",
            model_path="/home/tester/tester-model.gguf",
            clock_before={"cpu_max_mhz": 1000, "build-box_gpu": 500},
            clock_after={"cpu_max_mhz": 1100, "build-box_gpu": 600})
        with mock.patch.object(neural_common.os.path, "expanduser", return_value="/home/tester"), \
                mock.patch.object(neural_common.getpass, "getuser", return_value="tester"), \
                mock.patch.object(neural_common.socket, "gethostname", return_value="build-box"):
            report = neural_benchmark.build_report(
                [("ユーザ", "tester")], [], [run], [("tester-model.gguf", "/home/tester/tester-model.gguf")],
                [], False, 1)
        self.assertNotIn("tester", report)
        self.assertNotIn("build-box", report)
        self.assertIn("<USER>-model.gguf", report)
        self.assertIn("<HOST>_gpu [MHz]", report)

    def test_extract_log_excerpts_selects_new_lines(self):
        """
        @brief Vulkan・融合・DMMVの調整・CPUバックエンド・モデルのバッファの行のみを抜き出す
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
            self.assertEqual(neural_benchmark.extract_log_excerpts([path]), lines[:5])

    def test_clock_table_and_report_failure_section(self):
        """
        @brief クロックの前後を表にし、失敗した計測のログ末尾を伏せ字にしてレポートへ載せる
        """
        run = neural_benchmark.ReportRun(
            row="GPU 0 / 融合OFF", model="m", device="Vulkan0", fusion="融合OFF", model_path="/m.gguf",
            clock_before={"cpu_max_mhz": 4000, "cpu_avg_mhz": 3500, "card0 (pp_dpm_sclk)": 1100},
            clock_after={"cpu_max_mhz": 4100, "card0 (pp_dpm_sclk)": 1200})
        table = neural_benchmark.format_clock_table([run])
        self.assertIn("| 計測 | CPU最大 [MHz] | CPU平均 [MHz] | card0 (pp_dpm_sclk) [MHz] |", table)
        self.assertIn("| GPU 0 / 融合OFF / m | 4000 → 4100 | 3500 → 取得できません | 1100 → 1200 |", table)
        empty = neural_benchmark.ReportRun(
            row="CPU", model="m", device="CPU", fusion="CPU", model_path="/m.gguf")
        self.assertEqual(neural_benchmark.format_clock_table([empty]), "取得できません")

        secret = os.path.join(os.path.expanduser("~"), "secret.log")
        failed = neural_benchmark.ReportRun(
            row="CPU", model="m", device="CPU", fusion="CPU", model_path="/m.gguf",
            problem="サーバが終了しました (ログ : /tmp/hzrep/run1/server.log)",
            log_path="/tmp/hzrep/run1/server.log", log_tail=[secret, "second line"])
        report = neural_benchmark.build_report([("OS", "test")], [], [failed], [("m", "/m.gguf")],
                                               ["excerpt"], False, 5)
        self.assertIn("### 計測前後のクロック", report)
        self.assertIn("## 失敗した組み合わせ", report)
        self.assertIn("ログの末尾:", report)
        self.assertEqual(report.count("/tmp/hzrep/run1/server.log"), 1)
        self.assertIn("<HOME>/secret.log", report)
        self.assertNotIn(secret, report)
        self.assertIn("メモリの種類・速度・チャネル数", report)
        self.assertIn("(自動では取得できません)", report)


class GpuClockTests(unittest.TestCase):
    """
    @class GpuClockTests
    @brief neural_benchmark.pyのGPUのクロック取得の検査
    """

    def test_read_gpu_clocks_formats_amd_i915_and_xe_keys(self):
        """
        @brief AMD・i915・xeのクロックを、カード名と種類からなる既定のキー形式で返す
        """
        with tempfile.TemporaryDirectory() as base:
            for path, text in (
                ("card0/device/pp_dpm_sclk", "0: 500Mhz\n1: 1100Mhz *\n"),
                ("card1/gt_cur_freq_mhz", "900\n"),
                ("card2/device/tile0/gt0/freq0/cur_freq", "1200\n"),
            ):
                full = os.path.join(base, path)
                os.makedirs(os.path.dirname(full), exist_ok=True)
                with open(full, "w", encoding="ascii") as f:
                    f.write(text)
            self.assertEqual(neural_benchmark.read_gpu_clocks(base), {
                "card0 (pp_dpm_sclk)": 1100.0,
                "card1 (gt_cur_freq_mhz)": 900.0,
                "card2 (cur_freq)": 1200.0,
            })

    def test_read_gpu_clocks_skips_suspended_cards_and_connectors(self):
        """
        @brief ランタイムサスペンド中のカードは読まず、カード名でないコネクタの項目は無視する
        """
        with tempfile.TemporaryDirectory() as base:
            files = (
                ("card0/device/power/runtime_status", "suspended\n"),
                ("card0/device/pp_dpm_sclk", "0: 1100Mhz *\n"),
                ("card1/device/power/runtime_status", "active\n"),
                ("card1/device/pp_dpm_sclk", "0: 700Mhz *\n"),
                ("card2/device/power/runtime_status", "suspending\n"),
                ("card2/gt_cur_freq_mhz", "900\n"),
                ("card3/device/power/runtime_status", "unsupported\n"),
                ("card3/gt_cur_freq_mhz", "800\n"),
                ("card4/gt_cur_freq_mhz", "600\n"),
                ("card1-DP-1/device/pp_dpm_sclk", "0: 300Mhz *\n"),
            )
            for path, text in files:
                full = os.path.join(base, path)
                os.makedirs(os.path.dirname(full), exist_ok=True)
                with open(full, "w", encoding="ascii") as f:
                    f.write(text)
            self.assertEqual(neural_benchmark.read_gpu_clocks(base), {
                "card1 (pp_dpm_sclk)": 700.0,
                "card3 (gt_cur_freq_mhz)": 800.0,
                "card4 (gt_cur_freq_mhz)": 600.0,
            })


if __name__ == "__main__":
    unittest.main()
