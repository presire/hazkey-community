#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
@file test_build_symbol_dictionary.py
@brief build_symbol_dictionary.pyの記号辞書生成のテスト

固定した優先表とMozcのsymbol.tsvから辞書を生成して、読みの採否・並び順・tierの継承・重複排除・上限の扱いを検証する
コミット済みの辞書が生成規則を満たすことも常に検査する
Mozcの実データが無い環境では、実データを使う検査だけを飛ばす

使い方: python3 -m unittest discover -s hazkey-server/scripts -p 'test_*.py' -v
"""

from __future__ import annotations

import contextlib
import io
import os
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))  # scripts/ をそのままimportするため

import build_symbol_dictionary as builder

SCRIPT_DIR = Path(__file__).resolve().parent                        # このテストの場所
SYMBOL_DIR = SCRIPT_DIR.parent / "SymbolDictionary"                 # 辞書と優先表の置き場
PRIORITY_PATH = SYMBOL_DIR / "symbol_priority.tsv"                  # 手作りの優先表
COMMITTED_DICTIONARY_PATH = SYMBOL_DIR / "symbol_dictionary.tsv"    # コミット済みの辞書

# 辞書に必ず含まれる読み (主要な記号名を取りこぼしていないことの確認用)
REQUIRED_READINGS = (
    "きごう",
    "さんてん",
    "かぎかっこ",
    "にじゅうかっこ",
    "りーだー",
    "たす",
    "やじるし",
)


def mozc_text(*rows: str) -> str:
    """Mozcのsymbol.tsvと同じ列構成の本文を作る"""
    return "".join(f"{row}\n" for row in rows)


def write_priority(directory: Path, text: str) -> Path:
    """一時ディレクトリに優先表を書く"""
    path = directory / "symbol_priority.tsv"
    path.write_text(text, encoding="utf-8")
    return path


def write_mozc(directory: Path, text: str) -> Path:
    """一時ディレクトリにMozcのsymbol.tsvを書く"""
    path = directory / "symbol.tsv"
    path.write_text(text, encoding="utf-8")
    return path


def real_mozc_path() -> Path | None:
    """HAZKEY_MOZC_SYMBOL_TSVで指定されたMozcのsymbol.tsvパスを返す (未設定ならNone)"""
    value = os.environ.get("HAZKEY_MOZC_SYMBOL_TSV")
    return Path(value) if value else None


class ReadingValidationTests(unittest.TestCase):
    """
    @brief 読みの文字集合と長さの判定を固定する
    """

    def test_valid_and_invalid_readings_table(self) -> None:
        valid = ("やじるし", "りーだー", "かっこいい", "から", "あー")
        for reading in valid:
            with self.subTest(reading=reading):
                self.assertTrue(builder.is_valid_reading(reading))
        # 1文字・長音符だけ・空・カタカナ・漢字・英字・記号・空白は読みとして扱わない
        invalid = ("ほ", "ー", "や", "", "ヤジルシ", "矢印", "arrow", "やじるし!", "やじ るし", "→")
        for reading in invalid:
            with self.subTest(reading=reading):
                self.assertFalse(builder.is_valid_reading(reading))
        # 読みの許可文字にU+30FCを入れているため、カタカナの「ー」が同じ符号点であることを固定する
        self.assertEqual("りーだー"[1], "\u30fc")


class MozcParsingTests(unittest.TestCase):
    """
    @brief Mozcのsymbol.tsvの読み飛ばし・読みの展開・除外を固定する
    """

    def test_parses_valid_rows_and_skips_invalid_rows(self) -> None:
        # 空白区切りの読みは展開し、長音符を含む読みはそのまま残す
        self.assertEqual(
            builder.parse_mozc_symbols(mozc_text("記号\t→\tやじるし みぎ ゆびさし")),
            [("やじるし", "→"), ("みぎ", "→"), ("ゆびさし", "→")],
        )
        self.assertEqual(
            builder.parse_mozc_symbols(mozc_text("句読点\t…\tさんてんりーだー りーだー")),
            [("さんてんりーだー", "…"), ("りーだー", "…")],
        )
        # 見出し・コメント・空行・記号の無い行・読みの無い行は読み飛ばす
        self.assertEqual(
            builder.parse_mozc_symbols(
                mozc_text(
                    "POS\tCHAR\tReading (space separated)",
                    "# コメント行",
                    "",
                    "記号\t\tから",
                    "記号\t×",
                    "記号\t○\tまる\t説明",
                )
            ),
            [("まる", "○")],
        )
        # 不正な読みだけを捨て、入力順は保つ
        self.assertEqual(
            builder.parse_mozc_symbols(mozc_text("記号\t↑\tうえ ヤジルシ 矢印 arrow → ほ")),
            [("うえ", "↑")],
        )
        self.assertEqual(
            builder.parse_mozc_symbols(
                mozc_text("記号\t■\tしかく", "記号\t□\tしかく", "記号\t○\tまる")
            ),
            [("しかく", "■"), ("しかく", "□"), ("まる", "○")],
        )


class PriorityParsingTests(unittest.TestCase):
    """
    @brief 手作りの優先表の解釈と不正の拒否を固定する
    """

    def test_parses_rows_and_skips_blank_lines(self) -> None:
        text = "やじるし\t→\tA\nやじるし\t←\tA\n\nきごう\t※\tB\n"
        self.assertEqual(
            builder.parse_priority(text),
            [("やじるし", "→", "A"), ("やじるし", "←", "A"), ("きごう", "※", "B")],
        )

    def test_rejects_malformed_priority_tables(self) -> None:
        malformed = {
            "列が足りない": "やじるし\t→\n",
            "列が多い": "やじるし\t→\tA\textra\n",
            "未知のtier": "やじるし\t→\tC\n",
            "カタカナの読み": "ヤジルシ\t→\tA\n",
            "漢字の読み": "矢印\t→\tA\n",
            "1文字の読み": "ほ\t→\tA\n",
            "記号が空": "やじるし\t\tA\n",
            "同じ読みのtierの矛盾": "やじるし\t→\tA\nやじるし\t←\tB\n",
        }
        for name, text in malformed.items():
            with self.subTest(case=name):
                with self.assertRaises(builder.SymbolDictionaryBuildError):
                    builder.parse_priority(text)


class EntryBuildingTests(unittest.TestCase):
    """
    @brief 優先表とMozcの統合・tierの継承・重複排除・並び順を固定する
    """

    def test_merges_priority_before_mozc_with_inherited_tiers(self) -> None:
        priority = [("うえ", "↑", "A"), ("あい", "あ", "A")]
        mozc = [("あい", "い"), ("うえ", "上"), ("あい", "あ")]
        self.assertEqual(
            builder.build_entries(priority, mozc),
            [
                ("あい", "あ", "A"),
                ("あい", "い", "A"),
                ("うえ", "↑", "A"),
                ("うえ", "上", "A"),
            ],
        )
        # 読みは符号点順、同じ読みの中では優先表の並びが先で、MozcはBになる
        rows = builder.build_entries(
            [("りーだー", "…", "A"), ("ほし", "☆", "B"), ("やじるし", "↓", "A"), ("やじるし", "→", "A")],
            [("あい", "あ"), ("たす", "＋"), ("りーだー", "‥"), ("やじるし", "↑")],
        )
        self.assertEqual(
            [reading for reading, _, _ in rows],
            ["あい", "たす", "ほし", "やじるし", "やじるし", "やじるし", "りーだー", "りーだー"],
        )
        self.assertEqual(
            [symbol for reading, symbol, _ in rows if reading == "やじるし"],
            ["↓", "→", "↑"],
        )
        tiers = {reading: tier for reading, _, tier in rows}
        self.assertEqual(tiers["りーだー"], "A")
        self.assertEqual(tiers["ほし"], "B")
        self.assertEqual(tiers["たす"], "B")
        # 同じ読みと記号の組は優先表のtierを残して1回だけにする
        self.assertEqual(
            builder.build_entries([("あい", "○", "A")], [("あい", "○"), ("あい", "●")]),
            [("あい", "○", "A"), ("あい", "●", "A")],
        )


class RenderTests(unittest.TestCase):
    """
    @brief TSVの書式と上限を固定する
    """

    def test_renders_tsv(self) -> None:
        self.assertEqual(
            builder.render([("あい", "○", "A"), ("たす", "＋", "B")]),
            "あい\t○\tA\nたす\t＋\tB\n".encode("utf-8"),
        )

    def test_enforces_output_limit(self) -> None:
        with self.assertRaises(builder.SymbolDictionaryBuildError):
            builder.render(("あい", f"{index}", "B") for index in range(120_000))
        # サーバの読込上限と同じ1MiBちょうどは許可し、1バイトでも超えたら拒否する
        entry = ("ああ", "abcdef", "A")
        row = builder.render([entry])
        self.assertEqual(len(row), 16)
        count = builder.MAX_OUTPUT_BYTES // len(row)
        self.assertEqual(len(builder.render([entry] * count)), builder.MAX_OUTPUT_BYTES)
        with self.assertRaises(builder.SymbolDictionaryBuildError):
            builder.render([entry] * (count + 1))


class BuildTests(unittest.TestCase):
    """
    @brief 入力ファイルからの生成と失敗時の扱いを固定する
    """

    def test_same_input_produces_identical_bytes(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            mozc = write_mozc(root, mozc_text("記号\t→\tやじるし みぎ", "記号\t↑\tうえ"))
            priority = write_priority(root, "やじるし\t⇔\tA\n")
            first = builder.build(mozc, priority, verify_hash=False)
            second = builder.build(mozc, priority, verify_hash=False)
            self.assertEqual(first, second)
            self.assertEqual(
                first.decode("utf-8"),
                "うえ\t↑\tB\nみぎ\t→\tB\nやじるし\t⇔\tA\nやじるし\t→\tA\n",
            )

    def test_hash_mismatch_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            mozc = write_mozc(root, mozc_text("記号\t→\tやじるし"))
            priority = write_priority(root, "やじるし\t⇔\tA\n")
            with self.assertRaises(builder.SymbolDictionaryBuildError):
                builder.build(mozc, priority)
            # テスト用の入力は固定値と一致しないため、照合を外した経路で生成内容を確認する
            self.assertEqual(
                builder.build(mozc, priority, verify_hash=False),
                "やじるし\t⇔\tA\nやじるし\t→\tA\n".encode("utf-8"),
            )

    def test_main_reports_error_without_writing_output(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            mozc = write_mozc(root, mozc_text("記号\t→\tやじるし"))
            priority = write_priority(root, "やじるし\t⇔\tA\n")
            output = root / "symbol_dictionary.tsv"
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                status = builder.main(
                    [str(mozc), "--priority", str(priority), "--output", str(output)]
                )
            self.assertEqual(status, 1)
            self.assertFalse(output.exists())
            self.assertIn("SHA-256", stderr.getvalue())


class CommittedDictionaryTests(unittest.TestCase):
    """
    @brief コミット済みの辞書が生成規則と上限を満たすことを常に検査する
    """

    @classmethod
    def setUpClass(cls) -> None:
        cls.data = COMMITTED_DICTIONARY_PATH.read_bytes()
        cls.text = cls.data.decode("utf-8")

    def test_rows_are_valid_contiguous_and_complete(self) -> None:
        self.assertLessEqual(len(self.data), builder.MAX_OUTPUT_BYTES)
        self.assertTrue(self.data.endswith(b"\n"))
        rows = self.text.splitlines()
        self.assertTrue(rows)
        tier_by_reading: dict[str, str] = {}
        finished: set[str] = set()
        previous = None
        for line_number, line in enumerate(rows, start=1):
            columns = line.split("\t")
            with self.subTest(line=line_number):
                self.assertEqual(len(columns), 3)
                reading, symbol, tier = columns
                self.assertTrue(builder.is_valid_reading(reading))
                self.assertTrue(symbol)
                self.assertIn(tier, builder.VALID_TIERS)
            if reading != previous:
                if previous is not None:
                    finished.add(previous)
                self.assertNotIn(reading, finished, reading)
                previous = reading
            self.assertEqual(tier_by_reading.setdefault(reading, tier), tier)
        self.assertIsNotNone(previous)
        readings = {line.split("\t")[0] for line in rows}
        for reading in REQUIRED_READINGS:
            with self.subTest(reading=reading):
                self.assertIn(reading, readings)

    def test_priority_rows_are_present(self) -> None:
        symbols_by_reading: dict[str, set[str]] = {}
        for line in self.text.splitlines():
            reading, symbol, _ = line.split("\t")
            symbols_by_reading.setdefault(reading, set()).add(symbol)
        for reading, symbol, _ in builder.parse_priority(
            PRIORITY_PATH.read_text(encoding="utf-8")
        ):
            with self.subTest(reading=reading, symbol=symbol):
                self.assertIn(symbol, symbols_by_reading.get(reading, set()))


class PinnedMozcDataTests(unittest.TestCase):
    """
    @brief 固定したMozcのsymbol.tsvがある環境だけで実データの再生成を検査する
    """

    def setUp(self) -> None:
        self.mozc = real_mozc_path()
        if self.mozc is None or not self.mozc.is_file():
            self.skipTest(
                "HAZKEY_MOZC_SYMBOL_TSV is not set or Mozc symbol.tsv not found: "
                f"{self.mozc}"
            )

    def test_build_and_main_match_the_committed_dictionary(self) -> None:
        self.assertEqual(
            builder.build(self.mozc, PRIORITY_PATH),
            COMMITTED_DICTIONARY_PATH.read_bytes(),
        )
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "symbol_dictionary.tsv"
            status = builder.main(
                [
                    str(self.mozc),
                    "--priority",
                    str(PRIORITY_PATH),
                    "--output",
                    str(output),
                ]
            )
            self.assertEqual(status, 0)
            self.assertEqual(output.read_bytes(), COMMITTED_DICTIONARY_PATH.read_bytes())


if __name__ == "__main__":
    unittest.main()
