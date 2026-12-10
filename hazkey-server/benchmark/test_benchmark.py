#!/usr/bin/env python3
"""
@file test_benchmark.py
@brief 計測スクリプトの集計と表の整形を検査する

サーバやモデルを使わずに、証跡の集計と文書の表の形式だけを確かめる

使い方 : python3 -m unittest discover -s hazkey-server/benchmark -p 'test_*.py' -v
"""

import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import candidate_latency  # noqa: E402
import cpu_decode_table  # noqa: E402


def candidates_event(seq, generation_ms, inference_ms=0.0, draft_ms=0.0, inference_count=0):
    """
    @brief 候補生成1回分の証跡を作る
    """
    stages = {"candidate_generation_ms": generation_ms}
    if inference_ms:
        stages["zenzai_inference_ms"] = inference_ms
    if draft_ms:
        stages["zenzai_draft_ms"] = draft_ms
    return {"seq": seq, "type": "getCandidates", "stages": stages,
            "counters": {"zenzai_inference_count": inference_count}}


class CandidateLatencyTests(unittest.TestCase):
    """
    @class CandidateLatencyTests
    @brief candidate_latency.pyの集計と整形の検査
    """

    def test_summarize_skips_warmup_and_other_requests(self):
        """
        @brief 慣らしの要求と候補生成以外の要求を集計から除く
        """
        events = [
            candidates_event(1, 100.0, 90.0, inference_count=5),
            {"seq": 2, "type": "inputChar", "stages": {}},
            candidates_event(3, 4.0, 2.0, 1.0, inference_count=1),
            candidates_event(4, 6.0, 3.0, 0.0, inference_count=2),
        ]
        summary = candidate_latency.summarize(events, first_seq=2)
        self.assertEqual(summary.count, 2)
        self.assertAlmostEqual(summary.average_ms, 5.0)
        self.assertAlmostEqual(summary.inference_ratio, 0.5)
        self.assertAlmostEqual(summary.draft_ratio, 0.6)
        self.assertEqual(summary.inference_count, 3)

    def test_summarize_returns_none_without_candidates(self):
        """
        @brief 候補生成の証跡が無い場合はNoneを返す
        """
        self.assertIsNone(candidate_latency.summarize([{"seq": 1, "type": "inputChar"}], first_seq=1))

    def test_format_table_matches_document(self):
        """
        @brief セルと表が文書の表と同じ形式になる
        """
        summary = candidate_latency.Summary(888, 6.44, 0.513, 0.6, 100)
        cells = {("CPU", "zenz-v3.2-small"): candidate_latency.format_cell(summary)}
        table = candidate_latency.format_table(["CPU", "Vulkan0"], ["zenz-v3.2-small", "jinen"], cells)
        self.assertEqual(table.splitlines(), [
            "| 構成 | zenz-v3.2-small | jinen |",
            "|:---|---:|---:|",
            "| CPU | 約6.4[ms]<br>(約51[%]) | - |",
            "| Vulkan0 | - | - |",
        ])
        self.assertEqual(candidate_latency.format_cell(summary, with_ratio=False), "約6.4[ms]")

    def test_bundled_readings_match_document(self):
        """
        @brief 同梱の読みが文書の計測条件 (135種、打鍵753回) と一致する
        """
        readings = candidate_latency.load_readings(os.path.join(candidate_latency.HERE, "readings.tsv"))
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
                candidate_latency.load_readings(f.name)
        finally:
            os.unlink(f.name)


class CpuDecodeTableTests(unittest.TestCase):
    """
    @class CpuDecodeTableTests
    @brief cpu_decode_table.pyの集計と整形の検査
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
        rows = cpu_decode_table.parse_bench_tsv(self.BENCH_OUTPUT)
        self.assertEqual(len(rows), 2)
        self.assertEqual(cpu_decode_table.select_medians(rows), (1.52, 4.38))
        self.assertIsNone(cpu_decode_table.select_medians(rows[:1]))
        with self.assertRaises(ValueError):
            cpu_decode_table.parse_bench_tsv("zenz.gguf\tCPU\t1\tall\tx\t1\t1\t1\t30")

    def test_format_markdown_table_matches_document(self):
        """
        @brief 表が文書の表と同じ形式になり、計測できなかったセルを注記する
        """
        table = cpu_decode_table.TableData()
        table.cells[("zenz", "AVX2")] = cpu_decode_table.CellResult(medians=(1.52, 4.38))
        table.cells[("zenz", "AVX-512")] = cpu_decode_table.CellResult(note="非対応")
        self.assertEqual(cpu_decode_table.format_markdown_table(["zenz"], ["AVX2", "AVX-512"], table).splitlines(), [
            "| モデル (1トークン / 6トークン) | AVX2 | AVX-512 |",
            "|:---|---:|---:|",
            "| zenz | 1.5 / 4.4[ms] | - |",
            "",
            "計測できなかったセル:",
            "- zenz / AVX-512: 非対応",
        ])


if __name__ == "__main__":
    unittest.main()
