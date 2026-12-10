#!/usr/bin/env python3
"""
@file cpu_decode_table.py
@brief CPUの命令セットごとに1回の復号の時間を計測しMarkdown表で出力するスクリプト

hazkey-decode-benchを命令セットごとに実行してdocs/neural-conversion.mdの表「CPU: 1回の復号の目安」と同じ形式の表を作る
実行CPUが対応しない命令セットは計測せず、セルを[-]にして理由を表の下に注記する
ビルド済みのlibggml-cpu-<variant>.soが必要 (GGML_CPU_ALL_VARIANTS=ONでビルドする)

使い方:
    ninja hazkey-decode-bench
    python3 hazkey-server/benchmark/cpu_decode_table.py --bench build/bin/hazkey-decode-bench

終了コード:
    0: 1つ以上のセルを計測できた
    1: 引数の誤り、または計測できたセルが1つも無い
"""

import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Tuple

BENCH_NAME = "hazkey-decode-bench"
DEFAULT_MODELS_DIR = "~/.local/share/hazkey-community/zenzai/models"
TOKEN_COUNTS = (1, 6)  # 表のセルに載せるトークン数 (1トークン / 6トークン)
LOAD_WARN_THRESHOLD = 2.0  # これを超える1分平均負荷では計測が乱れるため警告する
EXIT_UNSUPPORTED = 3  # hazkey-decode-benchの終了コード: 指定デバイスが無い (CPUバリアント非対応)
TSV_COLUMNS = 9  # hazkey-decode-benchのTSVの列数

# (表の列見出し, libggml-cpu-<variant>.soのvariant名)
VARIANTS: Tuple[Tuple[str, str], ...] = (
    ("SSE4.2 (Nehalem相当)", "sse42"),
    ("AVX (Sandy Bridge相当)", "sandybridge"),
    ("AVX2 (Haswell相当)", "haswell"),
    ("AVX-512 (Zen 4相当)", "zen4"),
)

# (表の行見出し, ggufのファイル名)
MODELS: Tuple[Tuple[str, str], ...] = (
    ("zenz-v3.2-small", "zenz-v3.2-small.gguf"),
    ("jinen-v2-small (Q5_K_M)", "jinen-v2-small-Q5_K_M.gguf"),
    ("Nagamochi Stage2 (Q5_K_M)", "nagamochi-v1-stage2-Q5_K_M.gguf"),
)


@dataclass
class BenchRow:
    """
    @class BenchRow
    @brief hazkey-decode-benchのTSV 1行分の計測結果
    """

    model: str  # ggufのファイル名
    device: str  # 計測したデバイス名
    tokens: int  # 1回の復号で処理したトークン数
    logits: str  # 実際に使った値 (lastまたはall)
    median_ms: float  # 中央値[ms]
    p90_ms: float  # 90パーセンタイル[ms]
    min_ms: float  # 最小値[ms]
    mean_ms: float  # 平均値[ms]
    iters: int  # 計測回数


@dataclass
class CellResult:
    """
    @class CellResult
    @brief 表の1セル分の結果 (計測値、または計測できなかった理由)
    """

    medians: Optional[Tuple[float, ...]] = None  # TOKEN_COUNTSと同じ並びの中央値[ms]
    note: str = ""  # mediansがNoneのときの理由


@dataclass
class TableData:
    """
    @class TableData
    @brief 表全体の結果
    """

    cells: Dict[Tuple[str, str], CellResult] = field(default_factory=dict)  # (行見出し, 列見出し) -> 結果


def parse_bench_tsv(text: str) -> List[BenchRow]:
    """
    @brief hazkey-decode-benchの標準出力 (TSV) を行ごとに解釈する

    '#'で始まるヘッダ行、空行、列数が合わない行 (ログの混入) は読み飛ばす

    Args:
        text: hazkey-decode-benchの標準出力

    Returns:
        計測結果の行

    Raises:
        ValueError: 列数が合う行に数値として解釈できない値がある場合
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


def select_medians(rows: Sequence[BenchRow], token_counts: Sequence[int] = TOKEN_COUNTS) -> Optional[Tuple[float, ...]]:
    """
    @brief 指定したトークン数ごとの中央値を取り出す

    Args:
        rows: parse_bench_tsvの結果
        token_counts: 取り出すトークン数

    Returns:
        token_countsと同じ並びの中央値[ms]、1つでも欠けていればNone
    """
    by_tokens = {row.tokens: row.median_ms for row in rows}
    if any(count not in by_tokens for count in token_counts):
        return None
    return tuple(by_tokens[count] for count in token_counts)


def format_cell(result: CellResult) -> str:
    """
    @brief 表のセルの文字列を作る

    Args:
        result: セルの結果

    Returns:
        '1.5 / 4.4[ms]'形式、計測できなかったセルは'-'
    """
    if result.medians is None:
        return "-"
    return " / ".join(f"{value:.1f}" for value in result.medians) + "[ms]"


def format_markdown_table(
    models: Sequence[str],
    variants: Sequence[str],
    table: TableData,
    token_counts: Sequence[int] = TOKEN_COUNTS,
) -> str:
    """
    @brief docs/neural-conversion.mdと同じ形式のMarkdown表と注記を作る

    Args:
        models: 行見出し
        variants: 列見出し
        table: 表全体の結果
        token_counts: 左上の見出しに書くトークン数

    Returns:
        Markdownの表。計測できなかったセルがあれば、表の下に理由を箇条書きで付ける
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
            cells.append(format_cell(result))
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
    @brief CPUバリアントを1つに固定して1モデルを計測する

    ggmlはlibdir内のlibggml-cpu-*.soから最高スコアのものを選ぶため
    一時ディレクトリに対象バリアントのsymlinkだけを置いて選択を固定する
    libllama / libggmlは実行ファイルのRUNPATHで解決されるため置かなくてよい

    Args:
        bench: hazkey-decode-benchのパス
        variant_lib: libggml-cpu-<variant>.soのパス
        model_path: ggufのパス
        threads: 推論スレッド数
        iters: 計測回数
        logits: auto・last・allのいずれか (autoはhazkey-decode-benchがモデルに合わせて選ぶ)

    Returns:
        計測結果、計測できなければ理由付きの結果
    """
    with tempfile.TemporaryDirectory(prefix="hazkey-cpu-variant-") as tmp:
        os.symlink(variant_lib.resolve(), Path(tmp) / variant_lib.name)
        command = [
            str(bench),
            "--quiet",
            "--libdir", tmp,
            "--tokens", ",".join(str(count) for count in TOKEN_COUNTS),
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


def build_table(
    bench: Path,
    bin_dir: Path,
    models_dir: Path,
    threads: int,
    iters: int,
    logits: str,
) -> TableData:
    """
    @brief 全モデル × 全命令セットを計測する

    Args:
        bench: hazkey-decode-benchのパス
        bin_dir: libggml-cpu-<variant>.soがあるディレクトリ
        models_dir: ggufがあるディレクトリ
        threads: 推論スレッド数
        iters: 計測回数
        logits: auto・last・allのいずれか (autoはhazkey-decode-benchがモデルに合わせて選ぶ)

    Returns:
        表全体の結果
    """
    table = TableData()
    for model_label, model_file in MODELS:
        model_path = models_dir / model_file
        for variant_label, variant in VARIANTS:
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


def parse_args(argv: Optional[Sequence[str]] = None) -> argparse.Namespace:
    """
    @brief コマンドライン引数を解釈する

    Args:
        argv: 引数列 (Noneならsys.argv)

    Returns:
        解釈した引数
    """
    parser = argparse.ArgumentParser(description="CPUの命令セットごとの1回の復号の時間をMarkdown表で出力する")
    parser.add_argument("--bench", default=default_bench_path(), help=f"{BENCH_NAME}のパス")
    parser.add_argument("--bin-dir", help="libggml-cpu-<variant>.soがあるディレクトリ (既定: --benchと同じディレクトリ)")
    parser.add_argument("--models-dir", default=DEFAULT_MODELS_DIR, help="ggufがあるディレクトリ")
    parser.add_argument("--threads", type=int, default=8, help="推論スレッド数 (既定: 8)")
    parser.add_argument("--iters", type=int, default=30, help="1条件あたりの計測回数 (既定: 30)")
    parser.add_argument(
        "--logits",
        choices=("auto", "last", "all"),
        default="auto",
        help="logitsの要求範囲 (既定: auto。再帰型モデルはlast、それ以外はallをhazkey-decode-benchが選ぶ)",
    )
    args = parser.parse_args(argv)
    if args.threads < 1 or args.iters < 1:
        parser.error("--threadsと--itersには1以上を指定してください")
    return args


def main(argv: Optional[Sequence[str]] = None) -> int:
    """
    @brief 計測して表を標準出力へ書く

    Args:
        argv: 引数列 (Noneならsys.argv)

    Returns:
        終了コード (0: 1セル以上計測できた / 1: 引数の誤りまたは全セル失敗)
    """
    args = parse_args(argv)
    bench = Path(args.bench).expanduser()
    if not bench.is_file():
        print(f"{BENCH_NAME}が見つかりません: {bench} (ninja {BENCH_NAME}で作成するか--benchで指定してください)", file=sys.stderr)
        return 1
    bin_dir = Path(args.bin_dir).expanduser() if args.bin_dir else bench.resolve().parent
    models_dir = Path(args.models_dir).expanduser()

    load = os.getloadavg()[0]
    if load > LOAD_WARN_THRESHOLD:
        print(f"警告: 1分平均負荷が{load:.2f}と高いため計測値が乱れる可能性があります", file=sys.stderr)

    table = build_table(bench, bin_dir, models_dir, args.threads, args.iters, args.logits)
    print(format_markdown_table([m for m, _ in MODELS], [v for v, _ in VARIANTS], table))
    return 0 if any(result.medians is not None for result in table.cells.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
