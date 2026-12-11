#!/usr/bin/env python3
"""
@file test_benchmark.py
@brief zenzai_benchmark.pyの集計と表の整形を検査する

サーバやモデルを使わずに、証跡の集計と文書の表の形式だけを確かめる

使い方 : python3 -m unittest discover -s hazkey-server/benchmark -p 'test_*.py' -v
終了コード : 0 = 全て成功、1 = 失敗またはエラーがある
"""

import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import zenzai_benchmark  # noqa: E402


def candidates_event(seq, generation_ms, inference_ms=0.0, draft_ms=0.0, inference_count=0):
    """
    @brief 候補生成1回分の証跡を作る

    Args:
        seq: 証跡の通番
        generation_ms: 候補生成の所要時間 (ミリ秒)
        inference_ms: ニューラル推論の所要時間 (ミリ秒)、0の場合は記録しない
        draft_ms: ドラフト生成の所要時間 (ミリ秒)、0の場合は記録しない
        inference_count: ニューラル推論の回数

    Returns:
        証跡のJSONを辞書にしたもの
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


if __name__ == "__main__":
    unittest.main()
