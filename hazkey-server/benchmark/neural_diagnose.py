#!/usr/bin/env python3
"""
@file neural_diagnose.py
@brief CPU/GPU/iGPUでの変換の不具合 (遅れ・引っ掛かり・異常終了・CPUへの切替・結果の違い) の原因の候補を調べる

neural_common.pyと同じディレクトリ (hazkey-server/benchmark/) に置いて実行する
サーバは一時ディレクトリで別プロセスとして起動し、稼働中のサーバ・利用者の設定・学習データは変更しない

run:
ダウンロード済みの全てのモデルを、CPUと全てのGPU/iGPUで同じ内容で計測してレポートを書く
起動直後、止めた後の1打鍵目、2番目の候補で確定した直後の打鍵を計測し、
異常終了・CPUへの切替・カーネルのログ・CPUとの変換結果の違いも記録する

follow:
普段の入力でサーバが出力する証跡 ([HAZKEY_PERF_EVIDENCE]) を追跡して集計する (--setupで手順を表示)

使用方法:
python3 neural_diagnose.py run [--quick]
python3 neural_diagnose.py follow --setup

終了コード:
0 = 問題なし
1 = 異常終了・タイムアウト・CPUへの切替・推論なし・空の候補・失敗した構成のいずれかがある
2 = 実行できない (サーバ・モデル・依存が無い、rootで実行)
130 = 途中で中断した
"""

import argparse
import bisect
import collections
import ctypes
import datetime
import glob
import gzip
import itertools
import json
import os
import re
import shutil
import signal
import socket
import statistics
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
try:
    import neural_common as nc
except ImportError:
    print("neural_common.pyが見つかりません。"
          "このファイルを hazkey-community/hazkey-server/benchmark/ に置いて実行してください。", file=sys.stderr)
    sys.exit(2)

GAPS = [0.06, 1.0, 2.0, 5.0, 10.0, 20.0]  # 1打鍵目の前に止める時間 (秒)
QUICK_GAPS = [0.06, 2.0, 10.0]
REPEATS = 3
QUICK_REPEATS = 2
STACK_MIN_GAP = 1.0  # スタックを取得する追加の試行の対象にする間隔の下限 (秒)
STARTUP_READINGS = 10
QUICK_STARTUP_READINGS = 6
COMMIT_READINGS = 10
QUICK_COMMIT_READINGS = 6
PROC_PERIOD_SEC = 0.002
POWER_PERIOD_SEC = 0.1
RPC_TIMEOUT_SEC = 180  # 1要求の応答の期限 (初回のモデルの読み込みとウォームアップを含む)
EXIT_WAIT_SEC = 5.0  # 切断の後、サーバの終了状態を読むまで待機する時間 (秒)
SESSION_OVERHEAD_SEC = 15.0  # 見込みの時間に足す1セッション分の起動と設定の時間 (秒)
LOG_TAIL_LINES = 40
SLOW_FACTOR = 3.0
SLOW_MIN_MS = 20.0
MISMATCH_EXAMPLES = 10
PERF_OP_TOP = 10
SESSION_ENV = {"HAZKEY_ZENZAI_DEADLINE_MS": "0"}  # 推論の打ち切りで結果と時間が変わることを防ぐ
CONTROLLED_ENV = ("GGML_VK_KEEPALIVE", "GGML_VK_DISABLE_FUSION", "GGML_VK_PERF_LOGGER",
                  "GGML_VK_PERF_LOGGER_FREQUENCY", "GGML_VK_PIPELINE_STATS", "HAZKEY_ZENZAI_MODEL",
                  "HAZKEY_ZENZAI_DEADLINE_MS")  # セッションごとに指定するため、親の値を引き継がない
PARENT_ENV_PREFIXES = ("GGML_", "HAZKEY_", "VK_", "RADV_", "ANV_", "MESA_", "__GL_", "GOMP_", "OMP_")
KEEPALIVE_ENV = {"GGML_VK_KEEPALIVE": "3"}
GPU_PERF_ENV = {"GGML_VK_PERF_LOGGER": "1", "GGML_VK_PERF_LOGGER_FREQUENCY": "1"}
FUSION_OFF_ENV = dict(nc.REPORT_FUSION_OFF_ENV)
PIPELINE_STATS_ENV = {"GGML_VK_PIPELINE_STATS": "_"}  # 名前に_を含まないのはsleepのみのため、フィルタ_でほぼ全てのコンパイルを記録する
STATS_MARK = "ggml_vulkan: pipeline stats for "
FUSION_MARK = "hazkey fusion self-test"
FUSION_FAILED_MARK = "fusion disabled"
KEEPALIVE_MARK = "GGML_VK_KEEPALIVE=3s on"
FLOAT = r"[0-9.]+(?:e[+-]?[0-9]+)?"
PERF_TOTAL_RE = re.compile(rf"Total time: ({FLOAT}) us\.")
PERF_OP_RE = re.compile(rf"^(.*): (\d+) x ({FLOAT}) us = ({FLOAT}) us")
SPLITS_RE = re.compile(r"graph.*splits = (\d+)(?: / (\d+))?")
OFFLOADED_RE = re.compile(r"offloaded (\d+)/(\d+) layers")
VK_TIMESTAMP_RE = re.compile(
    r"hz_perf enabled on (.+?) \(queue_family=(\d+), timestampValidBits=(\d+), timestampPeriod=([0-9.]+), gpu_spans=(\S+)\)")
# 入力の層 (トークンの埋め込み) は常にCPUで動作するため、全ての層をGPUへ載せても分割数は2になる
NORMAL_GPU_SPLITS = 2
# 診断の内部で設定し、構成の違いを表さない環境変数
INTERNAL_ENV_KEYS = ("__GL_SHADER_DISK_CACHE_PATH", "MESA_SHADER_CACHE_DIR", "GGML_VK_PIPELINE_STATS")
BACKEND_RE = re.compile(r"load_backend: loaded (\S+) backend from (\S+)")
PROBLEM_MARKS = ("no backends are loaded", "device lost on", "device fault on", "failed to allocate",
                 "ggml_vulkan: error", "paused until the setting changes", "keepalive disabled", FUSION_FAILED_MARK,
                 "[GPUCrashGuard]", "Out of memory")
PROBE_MARK = "[BackendProbe]"
COUNTER_KEYS = [  # 打鍵ごとの証跡のうち、セッションの合計を載せるフォーク (改造版サーバ) の計測値
    ("zenzai_inference_count", "推論"), ("zenzai_evaluation_count", "評価"), ("zenzai_redraft_count", "再ドラフト"),
    ("zenzai_retry_count", "再試行"), ("zenzai_draft_count", "ドラフト"),
    ("zenzai_alternative_draft_count", "代替ドラフト"), ("zenzai_rich_inference_count", "rich logits"),
    ("zenzai_reading_state_hit_count", "先読みの使用"),
]
CACHE_KEYS = [("zenzai_evaluation_cache", "評価"), ("zenzai_resolved_conversion_cache", "変換"),
              ("zenzai_draft_cache", "ドラフト"), ("zenzai_prompt_token_cache", "トークン")]
# 要求の合間にサーバが自分で行う処理 (Nagamochi) の証跡の種類と表示名
# 利用者を待たせる要求には数えない
BACKGROUND_TYPES = {"prepareReadingState": "先読み", "rebuildNagamochiHistory": "訂正履歴の積み直し"}
# 重みの一部のみを読むため、全ての重みを読む前提の実効帯域を計算できないアーキテクチャ (zenz-v3.5のMoEとEngramの表)
PARTIAL_READ_ARCHITECTURES = ("zenz-hc4",)
PR_SET_PTRACER = 0x59616D61
SYSCALL_NAMES = {
    "x86_64": {0: "read", 1: "write", 7: "poll", 16: "ioctl", 24: "sched_yield", 45: "recvfrom", 47: "recvmsg",
               74: "fsync", 75: "fdatasync", 202: "futex", 230: "clock_nanosleep", 232: "epoll_wait",
               271: "ppoll", 281: "epoll_pwait"},
    "aarch64": {22: "epoll_pwait", 29: "ioctl", 63: "read", 64: "write", 73: "ppoll", 82: "fsync",
                83: "fdatasync", 98: "futex", 115: "clock_nanosleep", 124: "sched_yield", 207: "recvfrom",
                212: "recvmsg"},
}.get(os.uname().machine, {})
CLK_TCK = os.sysconf("SC_CLK_TCK")
PTRACER_SOURCE = """import ctypes, os, sys
libc = ctypes.CDLL(None, use_errno=True)
libc.prctl.argtypes = [ctypes.c_int, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_ulong]
libc.prctl(0x59616D61, ctypes.c_ulong(-1).value, 0, 0, 0)
os.execv(sys.argv[1], sys.argv[1:])
"""


def log(message):
    """@brief 進捗を標準エラー出力へ書く"""
    print(f"[{datetime.datetime.now():%H:%M:%S}] {message}", file=sys.stderr, flush=True)


def read_text(path, limit=65536):
    """@brief ファイルを読み、読めない場合はNoneを返す"""
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return f.read(limit)
    except OSError:
        return None


def run_text(command, timeout=10):
    """@brief コマンドを実行して標準出力を返し、失敗した場合はNoneを返す"""
    try:
        result = subprocess.run(command, capture_output=True, text=True, timeout=timeout)
    except (OSError, subprocess.SubprocessError):
        return None
    return result.stdout if result.returncode == 0 else None


def median(values):
    """@brief 値の中央値を返し、空の場合はNoneを返す"""
    return statistics.median(values) if values else None


def fmt(value, digits=1):
    """@brief 数値を表の文字列にする"""
    if value is None:
        return "-"
    return f"{value:.{digits}f}"


def pci_path(bdf):
    """@brief PCIの位置 (0000:06:00.0の形) からsysfsのディレクトリを返す"""
    return os.path.join("/sys/bus/pci/devices", bdf)

# ---------------------------------------------------------------- デバイスの特定 (CPU/dGPU/iGPU)

VK_FIELD_RE = re.compile(r"^\s*(deviceName|deviceType|vendorID|deviceID|driverName)\s*=\s*(.+?)\s*$")
VK_PCI_RE = re.compile(r"^\s*pci(Domain|Bus|Device|Function)\s*=\s*(\d+)\s*$")
GGML_DEVICE_RE = re.compile(r"ggml_vulkan: (\d+) = (.*)$")
KERNEL_PATTERNS = re.compile(r"ring .* timeout|GPU reset|page fault|GPU HANG|i915.*reset|Timedout job|NVRM: Xid|"
                             r"Out of memory: Killed process|drm.*\*ERROR\*", re.IGNORECASE)
KERNEL_LINE_LIMIT = 50
CRASH_RECORD_LIMIT = 4096  # 上限を超えるクラッシュ記録は壊れているとみなし、読まない
ISA_FLAGS = ("sse4_2", "avx", "avx2", "fma", "f16c", "avx512f", "avx512_vnni", "avx_vnni",
             "asimd", "asimddp", "sve", "i8mm")
VENDOR_NAMES = (("0x1002", ("amd", "radeon")), ("0x8086", ("intel",)),
                ("0x10de", ("nvidia", "geforce", "quadro", "rtx")))


def parse_vulkaninfo(text):
    """
    @brief vulkaninfoの出力から、GPUごとの名前・種類・ベンダー・PCIの位置を読む

    PCIの値は10進で出力されるため、sysfsと同じ16進の形 (0000:71:00.0) に変換する
    CPUの実装 (llvmpipe等) は除外する

    Returns:
        GPUごとの辞書のリスト (キーはdeviceName・deviceType・vendorID・deviceID・driverName・bdf)
    """
    blocks = []
    for line in text.splitlines():
        if re.match(r"^GPU\d+:\s*$", line):
            blocks.append({"pci": {}})
            continue
        if not blocks:
            continue
        match = VK_FIELD_RE.match(line)
        if match:
            blocks[-1].setdefault(match.group(1), match.group(2))  # 拡張の節に同名の項目があっても最初の値を使用する
            continue
        match = VK_PCI_RE.match(line)
        if match:
            blocks[-1]["pci"][match.group(1)] = int(match.group(2))
    entries = []
    for block in blocks:
        pci = block.pop("pci")
        if not block.get("deviceName") or "PHYSICAL_DEVICE_TYPE_CPU" in block.get("deviceType", ""):
            continue
        block["bdf"] = ("%04x:%02x:%02x.%x" % (pci["Domain"], pci["Bus"], pci["Device"], pci["Function"])
                        if len(pci) == 4 else None)
        if all((e["deviceName"], e["bdf"]) != (block["deviceName"], block["bdf"]) for e in entries):
            entries.append(block)
    return entries


def read_vulkaninfo():
    """@brief vulkaninfoを実行して、(GPUのリスト, 読めない理由) を返す"""
    if not shutil.which("vulkaninfo"):
        return [], "vulkaninfoが無い"
    try:
        result = subprocess.run(["vulkaninfo"], capture_output=True, text=True, errors="replace", timeout=20,
                                env=dict(os.environ, LC_ALL="C"))
    except (OSError, subprocess.SubprocessError) as error:
        return [], f"vulkaninfoを実行できない ({error})"
    if result.returncode != 0:
        return [], f"vulkaninfoが失敗した (終了コード {result.returncode})"
    return parse_vulkaninfo(result.stdout), None


def parse_ggml_vulkan_devices(text):
    """
    @brief サーバのログの[ggml_vulkan: N = 名前 (ドライバ) | uma: 1 | ...]の行を読む

    名前にも括弧が含まれるため、最後の括弧をドライバ名とする

    Returns:
        デバイスごとの辞書のリスト (キーはindex・name・driver・uma・fp16・matrix_cores・line)
    """
    devices = []
    for line in text.splitlines():
        match = GGML_DEVICE_RE.search(line)
        if not match:
            continue
        head, *fields = match.group(2).split(" | ")
        name_match = re.match(r"^(.*) \(([^()]*)\)$", head.strip())
        values = dict(field.split(": ", 1) for field in fields if ": " in field)
        devices.append({
            "index": int(match.group(1)),
            "name": name_match.group(1) if name_match else head.strip(),
            "driver": name_match.group(2) if name_match else None,
            "uma": {"1": True, "0": False}.get(values.get("uma")),
            "fp16": {"1": True, "dot2": True, "0": False}.get(values.get("fp16")),
            "matrix_cores": values.get("matrix cores"),
            "line": line[match.start():].strip(),
        })
    return devices


def list_display_pci_devices(sys_root="/sys"):
    """
    @brief 表示用のPCIデバイス (クラス0x03) を列挙する

    仮想マシンへ渡したGPU (vfio-pci・pci-stub) とドライバの無いGPUは、ホストの変換に使用しないためusableをFalseにする
    """
    devices = []
    for path in sorted(glob.glob(os.path.join(glob.escape(sys_root), "bus", "pci", "devices", "*"))):
        if not (read_text(os.path.join(path, "class")) or "").startswith("0x03"):
            continue
        driver_link = os.path.join(path, "driver")
        driver = os.path.basename(os.path.realpath(driver_link)) if os.path.exists(driver_link) else None

        def value(name):
            return (read_text(os.path.join(path, name)) or "").strip()

        devices.append({
            "bdf": os.path.basename(path), "vendor": value("vendor"), "device": value("device"), "driver": driver,
            "boot_vga": value("boot_vga"), "power_control": value("power/control"),
            "runtime_status": value("power/runtime_status"), "d3cold_allowed": value("d3cold_allowed"),
            "usable": driver not in (None, "vfio-pci", "pci-stub"),
        })
    return devices


def match_devices(available, vk_entries, ggml_devices, pci_devices):
    """
    @brief サーバのVulkanのデバイス (Vulkan0等) を、PCIのデバイスと種類 (dGPU/iGPU) に対応させる

    別のGPUの値を誤って載せないため、名前が一意に一致する場合のみ対応させる
    vulkaninfoが無い場合は、名前から推定したベンダーのGPUが1台のみの時に限って対応させる

    Args:
        available: サーバのデバイス名から説明への辞書
        vk_entries: parse_vulkaninfoの結果
        ggml_devices: parse_ggml_vulkan_devicesの結果
        pci_devices: list_display_pci_devicesの結果

    Returns:
        デバイス名ごとの {"name", "kind", "bdf", "vendor", "driver", "reason"}
    """
    usable = {d["bdf"]: d for d in pci_devices if d["usable"]}
    result = {}
    for device, description in available.items():
        if device == "CPU":
            continue
        index = int(device[len("Vulkan"):]) if re.fullmatch(r"Vulkan\d+", device) else None
        ggml = next((g for g in ggml_devices if g["index"] == index), None)
        entries = [e for e in vk_entries if e["bdf"] in usable
                   and (description == e["deviceName"] or description.startswith(e["deviceName"]))]
        if ggml and ggml["driver"] and len({e["bdf"] for e in entries}) == 1:
            # 同じGPUに複数のICDがある場合は、サーバが使用したドライバの行を選ぶ
            entries = [e for e in entries if e.get("driverName") == ggml["driver"]] or entries
        kind = None
        if entries:
            kind_text = entries[0].get("deviceType", "")
            kind = "iGPU" if "INTEGRATED" in kind_text else "dGPU" if "DISCRETE" in kind_text else None
        if kind is None and ggml and ggml["uma"] is not None:
            kind = "iGPU" if ggml["uma"] else "dGPU"
        bdfs = sorted({e["bdf"] for e in entries})
        reason = None
        if len(bdfs) > 1:
            bdf, reason = None, "同じ名前のGPUが複数あるため対応不明"
        elif bdfs:
            bdf = bdfs[0]
        else:
            lower = description.lower()
            vendor = next((v for v, words in VENDOR_NAMES if any(w in lower for w in words)), None)
            same = [b for b, d in usable.items() if vendor and d["vendor"] == vendor]
            bdf = same[0] if len(same) == 1 else None
            reason = None if bdf else "対応不明"
        result[device] = {"name": description, "kind": kind, "bdf": bdf,
                          "vendor": usable[bdf]["vendor"] if bdf else None,
                          "driver": usable[bdf]["driver"] if bdf else None, "reason": reason}
    return result


def gpu_label(device, info):
    """@brief 表示名 (例: Vulkan1 (dGPU: AMD Radeon RX 550 Series))"""
    if device == "CPU" or not info:
        return device
    return f"{device} ({info.get('kind') or 'GPU'}: {info['name']})"


def parse_dpm_levels(text):
    """@brief AMDのpp_dpm_*の内容から (現在のMHz, 最上位のMHz) を返す"""
    levels = [int(v) for v in re.findall(r"^\s*\d+:\s*(\d+)\s*Mhz", text or "", re.IGNORECASE | re.MULTILINE)]
    current = nc.parse_pp_dpm_sclk(text or "")
    return (int(current) if current is not None else None), (max(levels) if levels else None)


def read_int(path):
    """@brief 整数を書いたファイルを読み、読めない場合はNoneを返す"""
    try:
        return int((read_text(path, 64) or "").strip())
    except ValueError:
        return None


def read_gpu_state(pci_dir, vendor):
    """
    @brief 1台のGPUの状態をsysfsから読む

    電源が切れている間はruntime_statusのみを返す (他のファイルを読むとGPUを起こすため)
    clock_mhzとupper_mhzは、ベンダーによらず今のクロックと上限のクロックを表す

    Args:
        pci_dir: GPUのPCIデバイスのディレクトリ
        vendor: ベンダーID (0x1002等)

    Returns:
        読めた項目の辞書
    """
    if nc.gpu_runtime_suspended(pci_dir):
        return {"runtime_status": "suspended"}
    state = {"runtime_status": (read_text(os.path.join(pci_dir, "power/runtime_status")) or "").strip(),
             "runtime_suspended_time": read_int(os.path.join(pci_dir, "power/runtime_suspended_time")),
             "power_state": (read_text(os.path.join(pci_dir, "power_state")) or "").strip()}
    if vendor == "0x1002":
        state["clock_mhz"], state["upper_mhz"] = parse_dpm_levels(read_text(os.path.join(pci_dir, "pp_dpm_sclk")))
        state["mclk_mhz"], _ = parse_dpm_levels(read_text(os.path.join(pci_dir, "pp_dpm_mclk")))
        state["busy_percent"] = read_int(os.path.join(pci_dir, "gpu_busy_percent"))
        state["perf_level"] = (read_text(os.path.join(pci_dir, "power_dpm_force_performance_level")) or "").strip()
        for name in ("mem_info_vram_used", "mem_info_vram_total", "mem_info_gtt_used"):
            value = read_int(os.path.join(pci_dir, name))
            state[name + "_mib"] = round(value / 1048576, 1) if value is not None else None
    elif vendor == "0x8086":
        xe = os.path.join(pci_dir, "tile0", "gt0", "freq0")
        cards = sorted(glob.glob(os.path.join(glob.escape(pci_dir), "drm", "card[0-9]*")))
        if os.path.isdir(xe):
            names = {"act": "act_freq", "cur": "cur_freq", "min": "min_freq", "max": "max_freq"}
            base = xe
        else:
            names = {"act": "gt_act_freq_mhz", "cur": "gt_cur_freq_mhz", "min": "gt_min_freq_mhz",
                     "max": "gt_max_freq_mhz", "rp0": "gt_RP0_freq_mhz"}
            base = cards[0] if cards else pci_dir
            if read_int(os.path.join(base, names["act"])) is None:
                # 新しいi915はgt/gt0/rps_*_freq_mhzへ移っている
                base = os.path.join(pci_dir, "gt", "gt0")
                names = {key: "rps_" + name[3:] for key, name in names.items()}
        for key, name in names.items():
            state[key + "_mhz"] = read_int(os.path.join(base, name))
        state["clock_mhz"] = state.get("act_mhz") or state.get("cur_mhz")
        state["upper_mhz"] = state.get("rp0_mhz") or state.get("max_mhz")
    return {key: value for key, value in state.items() if value not in (None, "")}


def read_hwmon_once(pci_dir):
    """@brief GPUの電力 (W) と温度 (℃) を1回読む (電源が切れている場合は読まない)"""
    if nc.gpu_runtime_suspended(pci_dir):
        return {}
    hwmons = sorted(glob.glob(os.path.join(glob.escape(pci_dir), "hwmon", "hwmon*")))
    if not hwmons:
        return {}
    power = read_int(os.path.join(hwmons[0], "power1_average"))
    if power is None:
        power = read_int(os.path.join(hwmons[0], "power1_input"))
    temp = read_int(os.path.join(hwmons[0], "temp1_input"))
    result = {}
    if power is not None:
        result["power_w"] = round(power / 1e6, 1)
    if temp is not None:
        result["temp_c"] = round(temp / 1000)
    return result


def query_nvidia_smi(bdf):
    """@brief nvidia-smiで1台のGPUのP-state・クロック・上限のクロック・電力を読む"""
    text = run_text(["nvidia-smi", f"--id={bdf}", "--query-gpu=pstate,clocks.sm,clocks.max.sm,power.draw",
                     "--format=csv,noheader,nounits"], timeout=10) or ""
    parts = [p.strip() for p in (text.strip().splitlines() or [""])[0].split(",")]
    if len(parts) < 4 or not parts[0].startswith("P"):
        return None
    state = {"pstate": parts[0]}
    for key, value in (("clock_mhz", parts[1]), ("upper_mhz", parts[2]), ("power_w", parts[3])):
        try:
            state[key] = float(value)
        except ValueError:
            continue
    return state


def filter_kernel_lines(lines):
    """@brief カーネルのログから、GPUのハング・リセットとメモリ不足の行のみを取り出す"""
    return [line[:300] for line in lines if KERNEL_PATTERNS.search(line)][:KERNEL_LINE_LIMIT]


def read_kernel_log(since_epoch):
    """
    @brief 計測の開始以降のカーネルのログから、GPUとメモリ不足の行を読む

    journalctlは権限が無くても終了コード0で空の結果を返すため、標準エラーの案内で権限不足を判別する

    Returns:
        (行のリスト, 読めない理由)
    """
    env = dict(os.environ, LC_ALL="C")
    if shutil.which("journalctl"):
        try:
            result = subprocess.run(["journalctl", "-k", "--no-pager", "-o", "short-monotonic",
                                     f"--since=@{int(since_epoch)}"], capture_output=True, text=True,
                                    errors="replace", timeout=20, env=env)
            denied = result.returncode != 0 or any(mark in result.stderr for mark in (
                "not seeing messages", "systemd-journal", "Permission denied"))
            if not denied:
                return filter_kernel_lines(result.stdout.splitlines()), None
        except (OSError, subprocess.SubprocessError):
            pass
    if not shutil.which("dmesg"):
        return [], "読めません (コマンドが無い)"
    try:
        result = subprocess.run(["dmesg"], capture_output=True, text=True, errors="replace", timeout=20, env=env)
    except (OSError, subprocess.SubprocessError):
        return [], "読めません (権限)"
    if result.returncode != 0:
        return [], "読めません (権限)"
    try:
        boot = time.time() - float((read_text("/proc/uptime") or "0").split()[0])
    except (ValueError, IndexError):
        boot = None
    lines = []
    for line in result.stdout.splitlines():
        # dmesgには開始時刻の指定が無いため、起動からの秒数で計測中の行に絞る
        match = re.match(r"^\[\s*([0-9.]+)\]", line)
        if boot is None or (match and float(match.group(1)) >= since_epoch - boot):
            lines.append(line)
    return filter_kernel_lines(lines), None


def read_crash_record(path):
    """
    @brief GPUのクラッシュ記録を読む (読むのみで、削除・変更はしない)

    サーバと同じく、シンボリックリンク・通常のファイル以外のもの・大きすぎるファイルは読まない

    Returns:
        (状態, 中身)
    """
    try:
        info = os.lstat(path)
    except FileNotFoundError:
        return "なし", None
    except OSError:
        return "読めません", None
    if not os.path.isfile(path) or os.path.islink(path):
        return "読めません (通常のファイルではない)", None
    if info.st_size > CRASH_RECORD_LIMIT:
        return "読めません (大きすぎる)", None
    return "あり", (read_text(path, CRASH_RECORD_LIMIT) or "").strip()[:200]


def cpu_static_info(cpuinfo_text, sys_root="/sys"):
    """@brief CPUの命令セット・ガバナー・EPP (Energy Performance Preference)・ドライバ・使用できるCPUの数を読む"""
    flags = set()
    for line in cpuinfo_text.splitlines():
        if re.match(r"^(flags|Features)\s*:", line):
            flags.update(line.split(":", 1)[1].split())
    cpufreq = os.path.join(sys_root, "devices", "system", "cpu", "cpu0", "cpufreq")
    return {
        "isa_flags": [flag for flag in ISA_FLAGS if flag in flags],
        "governor": (read_text(os.path.join(cpufreq, "scaling_governor")) or "").strip(),
        "epp": (read_text(os.path.join(cpufreq, "energy_performance_preference")) or "").strip(),
        "scaling_driver": (read_text(os.path.join(cpufreq, "scaling_driver")) or "").strip(),
        "usable_cpus": len(os.sched_getaffinity(0)),
        "logical_cpus": os.cpu_count(),
    }


def read_majflt(pid):
    """@brief プロセスのメジャーフォールト (ディスクからのページの読み込み) の累計を読む"""
    stat = read_text(f"/proc/{pid}/stat", 4096) or ""
    fields = stat[stat.rfind(")") + 2:].split()
    try:
        return int(fields[9])
    except (IndexError, ValueError):
        return None


def parse_schedstat(text):
    """
    @brief /proc/<pid>/task/<tid>/schedstatから (実行時間ns, 実行待ちns) を読む

    読めない場合や形式が不正な場合はNoneを返す
    """
    fields = (text or "").split()
    if len(fields) < 2:
        return None
    try:
        return int(fields[0]), int(fields[1])
    except ValueError:
        return None


def parse_nivcsw(text):
    """
    @brief /proc/<pid>/task/<tid>/statusからnonvoluntary_ctxt_switchesを読む

    読めない場合や該当行が無い場合はNoneを返す
    """
    for line in (text or "").splitlines():
        if line.startswith("nonvoluntary_ctxt_switches:"):
            try:
                return int(line.split(":", 1)[1].strip())
            except ValueError:
                return None
    return None


def read_thread_sched(pid, proc_root="/proc"):
    """
    @brief サーバの全スレッドのschedstatとnonvoluntary_ctxt_switchesを読む

    Returns:
        {"schedstat": {tid: (run_ns, wait_ns)}またはNone,
         "nivcsw": {tid: int}またはNone}
        /proc/<pid>/taskが読めない場合はNone
    """
    task_dir = os.path.join(proc_root, str(pid), "task")
    try:
        tids = os.listdir(task_dir)
    except OSError:
        return None
    schedstat = {}
    nivcsw = {}
    for tid in tids:
        base = os.path.join(task_dir, tid)
        parsed = parse_schedstat(read_text(os.path.join(base, "schedstat"), 256))
        if parsed is not None:
            schedstat[tid] = parsed
        sw = parse_nivcsw(read_text(os.path.join(base, "status"), 8192))
        if sw is not None:
            nivcsw[tid] = sw
    return {
        "schedstat": schedstat if schedstat else None,
        "nivcsw": nivcsw if nivcsw else None,
    }


def diff_thread_sched(before, after, main_tid):
    """
    @brief 打鍵前後のスレッドの統計から、CPU時間・実行待ち・非自発的コンテキストスイッチの差を求める

    tidごとにafter[tid] - before.get(tid, 0) を足し、打鍵中に消えたスレッドで負にしない
    読めない場合は各項目をNoneにする
    """
    result = {"sched_run_ms": None, "sched_wait_ms": None, "nivcsw_main": None, "nivcsw_total": None}
    if not before or not after:
        return result
    before_ss = before.get("schedstat")
    after_ss = after.get("schedstat")
    if before_ss is not None and after_ss is not None:
        run_ns = 0
        wait_ns = 0
        for tid, (a_run, a_wait) in after_ss.items():
            b_run, b_wait = before_ss.get(tid, (0, 0))
            run_ns += max(0, a_run - b_run)
            wait_ns += max(0, a_wait - b_wait)
        result["sched_run_ms"] = run_ns / 1e6
        result["sched_wait_ms"] = wait_ns / 1e6
    before_nv = before.get("nivcsw")
    after_nv = after.get("nivcsw")
    if before_nv is not None and after_nv is not None:
        result["nivcsw_total"] = sum(max(0, a_val - before_nv.get(tid, 0)) for tid, a_val in after_nv.items())
        main_key = str(main_tid)
        if main_key in after_nv:
            result["nivcsw_main"] = max(0, after_nv[main_key] - before_nv.get(main_key, 0))
    return result


def read_max_run_delay_ns(pid, proc_root="/proc"):
    """@brief 全スレッドのschedstatの第2欄 (run_delay) の累計 (ns) を返す"""
    snap = read_thread_sched(pid, proc_root)
    if not snap or snap["schedstat"] is None:
        return None
    return sum(wait_ns for _, wait_ns in snap["schedstat"].values())


def apply_sched_wait_support(ctx):
    """
    @brief contentionを実行したのに実行全体のrun_delayが0のままの場合、sched_wait_msをNoneにする

    未対応のカーネルで0を実測の0msと誤認させないための判定
    """
    ran_contention = any(r.get("test") == "contention" for s in ctx.sessions for r in s.records)
    if not ran_contention:
        return
    any_nonzero = any((r.get("sched_wait_ms") or 0) > 0 for s in ctx.sessions for r in s.records) or any(
        (s.max_run_delay_ns or 0) > 0 for s in ctx.sessions)
    if not any_nonzero:
        ctx.sched_wait_unsupported = True
        for s in ctx.sessions:
            for r in s.records:
                r["sched_wait_ms"] = None


# ---------------------------------------------------------------- 電源と表示の状態

def connected_outputs():
    """@brief PCIの位置ごとに、画面が接続されているDRMのコネクタ名を返す"""
    outputs = collections.defaultdict(list)
    for status_path in glob.glob("/sys/class/drm/card*-*/status"):
        if (read_text(status_path) or "").strip() != "connected":
            continue
        connector = os.path.dirname(status_path)
        bdf = os.path.basename(os.path.realpath(os.path.join(connector, "device", "device")))
        if not re.match(r"^[0-9a-f]{4}:", bdf):
            bdf = os.path.basename(os.path.realpath(os.path.join(os.path.dirname(connector), os.path.basename(connector).split("-")[0], "device")))
        outputs[bdf].append(os.path.basename(connector).split("-", 1)[1])
    return dict(outputs)


def directory_summary(path):
    """@brief ディレクトリの有無・大きさ・ファイル数・最終更新を返す"""
    if not os.path.isdir(path):
        return None
    size = 0
    count = 0
    newest = 0.0
    for root, _, files in os.walk(path):
        for name in files:
            try:
                info = os.stat(os.path.join(root, name))
            except OSError:
                continue
            size += info.st_size
            count += 1
            newest = max(newest, info.st_mtime)
    return {"files": count, "bytes": size,
            "newest": datetime.datetime.fromtimestamp(newest).isoformat(timespec="seconds") if newest else ""}


def public_env_value(name, value):
    """@brief 公開するレポートに載せるため、数値以外の値 (パスや文字列) を伏せる"""
    value = value.strip().strip("'\"")
    return f"{name}={value}" if re.fullmatch(r"-?\d+(\.\d+)?", value) else f"{name}=(値あり)"


def user_settings():
    """@brief 利用者の[env]と[config.json]から、変換のデバイスに関わる設定を読む (読むのみ)"""
    config_home = os.environ.get("XDG_CONFIG_HOME") or os.path.expanduser("~/.config")
    if not os.path.isabs(config_home):
        config_home = os.path.expanduser("~/.config")
    base = os.path.join(config_home, "hazkey-community")
    env_lines = []
    for line in (read_text(os.path.join(base, "env")) or "").splitlines():
        match = re.match(r"^\s*(?:export\s+)?((?:GGML_|HAZKEY_|VK_|RADV_|ANV_|MESA_|__GL_|GOMP_|OMP_)[A-Z0-9_]*)=(.*)$", line)
        if match:
            env_lines.append(public_env_value(match.group(1), match.group(2)))
    found = {}

    def walk(value):
        if isinstance(value, dict):
            for key, item in value.items():
                normalized = key.replace("_", "").lower()
                if normalized in ("zenzaibackenddevicename", "zenzaigpukeepalive", "zenzaigpukeepaliveseconds",
                                  "zenzaicputiledmatmul", "zenzaienable") and key not in found:
                    found[key] = item if isinstance(item, (bool, int, float)) or item is None \
                        else re.sub(r"[^A-Za-z0-9]", "", str(item))[:20]
                elif normalized == "zenzaiweightpath" and key not in found:
                    found[key] = "(指定あり)" if item else ""
                walk(item)
        elif isinstance(value, list):
            for item in value[:1]:  # 先頭のプロファイルのみ
                walk(item)

    try:
        with open(os.path.join(base, "config.json"), encoding="utf-8") as f:
            walk(json.load(f))
    except (OSError, ValueError):
        pass
    return {"env": env_lines, "config": found}


def parent_env():
    """@brief このスクリプトを実行したシェルの変換に関わる環境変数 (値は数値のみ載せる)"""
    return [public_env_value(name, value) for name, value in sorted(os.environ.items())
            if name.startswith(PARENT_ENV_PREFIXES)]


def real_crash_record_path():
    """@brief 利用者の実際のクラッシュ記録のパス (サーバと同じく、相対パスの[XDG_STATE_HOME]は使用しない)"""
    state_home = os.environ.get("XDG_STATE_HOME", "")
    if not os.path.isabs(state_home):
        state_home = os.path.expanduser("~/.local/state")
    return os.path.join(state_home, "hazkey-community", "zenzai_gpu_crash")


def tool_status():
    """@brief スタックの取得と関数への割り当てに使用するツール、およびカーネルの制限の値を読む"""
    status = {
        "perf_event_paranoid": (read_text("/proc/sys/kernel/perf_event_paranoid") or "").strip(),
        "ptrace_scope": (read_text("/proc/sys/kernel/yama/ptrace_scope") or "").strip(),
    }
    for name in ("perf", "eu-stack", "swift-demangle", "vulkaninfo", "nvidia-smi", "journalctl"):
        status[name] = shutil.which(name) or ""
    return status


def collect_power_state():
    """
    @brief 電源と表示の状態を読む

    NVML (NVIDIA Management Library) の初期化と[nvidia-smi]はGPUを起こすため、PCIの電源の状態を先に読む
    """
    pci = list_display_pci_devices()
    state = {
        "pci": pci,
        "nvidia_params": [line for line in (read_text("/proc/driver/nvidia/params") or "").splitlines()
                          if "DynamicPowerManagement" in line],
        "nvidia_gpu_power": {},
        "modprobe": [],
        "outputs": connected_outputs(),
        "session": {key: os.environ.get(key, "") for key in ("XDG_SESSION_TYPE", "XDG_CURRENT_DESKTOP")},
        "user": user_settings(),
        "parent_env": parent_env(),
        "cpu": cpu_static_info(read_text("/proc/cpuinfo", 1 << 20) or ""),
        "caches": {},
        "nvidia_smi": None,
    }
    status, content = read_crash_record(real_crash_record_path())
    state["crash_record"] = {"status": status, "content": content}
    for path in glob.glob("/proc/driver/nvidia/gpus/*/power"):
        state["nvidia_gpu_power"][os.path.basename(os.path.dirname(path))] = (read_text(path) or "").strip()
    for path in sorted(glob.glob("/etc/modprobe.d/*.conf") + glob.glob("/usr/lib/modprobe.d/*.conf")
                       + glob.glob("/run/modprobe.d/*.conf")):
        for line in (read_text(path) or "").splitlines():
            if "NVreg_DynamicPowerManagement" in line and not line.strip().startswith("#"):
                state["modprobe"].append(f"{path}: {line.strip()}")
    cache_home = os.environ.get("XDG_CACHE_HOME") or os.path.expanduser("~/.cache")
    for path in (os.path.join(cache_home, "nvidia", "GLCache"), os.path.expanduser("~/.nv/GLCache"),
                 os.path.join(cache_home, "mesa_shader_cache"), os.path.join(cache_home, "mesa_shader_cache_db")):
        state["caches"][path] = directory_summary(path)
    for device in pci:
        if device["usable"] and not nc.gpu_runtime_suspended(pci_path(device["bdf"])):
            device["hwmon"] = read_hwmon_once(pci_path(device["bdf"]))
    if shutil.which("nvidia-smi") and any(d["vendor"] == "0x10de" and d["usable"] for d in pci):
        state["nvidia_smi"] = run_text([
            "nvidia-smi", "--query-gpu=index,name,driver_version,pstate,clocks.sm,clocks.max.sm,clocks.mem,"
            "power.draw,persistence_mode,pcie.link.gen.current,pcie.link.gen.max", "--format=csv"])
    return state


def sanitize_all(value):
    """@brief nc.sanitize_dataに加えて、辞書のキー (キャッシュのパス等) も伏せる"""
    if isinstance(value, dict):
        return {nc.sanitize_text(str(key), None, None): sanitize_all(item) for key, item in value.items()}
    if isinstance(value, (list, tuple)):
        return [sanitize_all(item) for item in value]
    return nc.sanitize_data(value)


def public_args(args):
    """@brief 生データに載せる引数 (パスの値は載せない)"""
    result = {}
    for key, value in vars(args).items():
        if isinstance(value, str) and ("/" in value or "~" in value):
            value = "(指定あり)"
        elif isinstance(value, list):
            value = ["(指定あり)" if isinstance(v, str) and ("/" in v or "~" in v) else v for v in value]
        result[key] = value
    return result


def kill_group(pgid):
    """
    @brief 隔離サーバのプロセスグループを全て終了させる

    先頭のプロセス (perf等) が先に終了しても、グループに残ったサーバを止める
    """
    for sig, wait in ((signal.SIGTERM, 10.0), (signal.SIGKILL, 5.0)):
        try:
            os.killpg(pgid, sig)
        except (ProcessLookupError, PermissionError):
            return
        deadline = time.monotonic() + wait
        while time.monotonic() < deadline:
            try:
                os.killpg(pgid, 0)
            except ProcessLookupError:
                return
            time.sleep(0.05)


def read_lock_version(runtime_dir):
    """
    @brief 隔離したサーバのロックファイルからバージョンを読む

    rpmやdpkgでインストールしていない環境 (AURや手動のインストール) であってもバージョンを載せるため
    """
    for path in glob.glob(os.path.join(glob.escape(runtime_dir), "*.lock")):
        lines = (read_text(path) or "").splitlines()
        if len(lines) >= 2 and lines[1].strip():
            return lines[1].strip()
    return None


class PowerSampler:
    """
    @brief 表示用のPCIデバイスの電源の状態を100msごとに記録する

    power/runtime_statusとpower/runtime_suspended_timeはGPUを起こさないため、止めている間も読んでよい
    """

    def __init__(self, devices):
        self.paths = [(d["bdf"], pci_path(d["bdf"])) for d in devices if d["usable"] and d["runtime_status"]]
        self.samples = []
        self.lock = threading.Lock()
        self.stop_event = threading.Event()
        self.thread = threading.Thread(target=self._run, daemon=True)

    def start(self):
        if self.paths:
            self.thread.start()

    def stop(self):
        self.stop_event.set()
        if self.thread.is_alive():
            self.thread.join(timeout=1)

    def _run(self):
        while not self.stop_event.is_set():
            now = time.monotonic()
            values = {}
            for bdf, path in self.paths:
                status = (read_text(os.path.join(path, "power/runtime_status")) or "").strip()
                try:
                    suspended = int(read_text(os.path.join(path, "power/runtime_suspended_time")) or "0")
                except ValueError:
                    suspended = 0
                # suspendedはD3hotとD3coldの両方を含むため、カーネルが出していればpower_stateも残す
                power_state = (read_text(os.path.join(path, "power_state")) or "").strip()
                values[bdf] = (status, suspended, power_state)
            with self.lock:
                self.samples.append((now, values))
                if len(self.samples) > 200000:
                    del self.samples[:100000]
            self.stop_event.wait(POWER_PERIOD_SEC)

    def window(self, start, end):
        """
        @brief 区間の電源の状態をまとめる

        Returns:
            PCIの位置ごとの {"before": 区間の直前の状態, "seen": 区間で見えた状態, "suspended_ms": 区間で増えた電源断の時間}
        """
        with self.lock:
            samples = [s for s in self.samples if start - POWER_PERIOD_SEC * 2 <= s[0] <= end]
        result = {}
        for bdf, _ in self.paths:
            values = [s[1][bdf] for s in samples if bdf in s[1]]
            if not values:
                continue
            result[bdf] = {
                "before": values[-1][0],
                "seen": sorted({v[0] for v in values}),
                "power_states": sorted({v[2] for v in values if v[2]}),
                "suspended_ms": values[-1][1] - values[0][1],
            }
        return result


class NvmlSample(ctypes.Structure):
    """@brief nvmlSample_t (時刻と8バイトの値)"""
    _fields_ = [("timeStamp", ctypes.c_ulonglong), ("value", ctypes.c_ubyte * 8)]


class Nvml:
    """
    @brief NVMLをctypesで直接呼び、NVIDIAのGPUの状態をPCIの位置で照会する (照会のみならroot不要)

    初期化はGPUを起こすため、最初の照会 (要求の直後でGPUが起きている時) まで遅らせる
    """
    CLOCK_SM = 1
    PROCESSOR_CLK_SAMPLES = 5

    def __init__(self):
        self.lib = ctypes.CDLL("libnvidia-ml.so.1")
        self.ready = None  # Noneは未初期化
        self.handles = {}
        self.clock_base = ("unknown", 0.0)
        self.sample_error = None
        handle_p = ctypes.POINTER(ctypes.c_void_p)
        self._declare("nvmlInit_v2", [])
        self._declare("nvmlShutdown", [])
        self._declare("nvmlDeviceGetHandleByPciBusId_v2", [ctypes.c_char_p, handle_p])
        self._declare("nvmlDeviceGetPerformanceState", [ctypes.c_void_p, ctypes.POINTER(ctypes.c_int)])
        self._declare("nvmlDeviceGetClockInfo", [ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(ctypes.c_uint)])
        self._declare("nvmlDeviceGetMaxClockInfo", [ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(ctypes.c_uint)])
        self._declare("nvmlDeviceGetPowerUsage", [ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint)])
        self._declare("nvmlDeviceGetSamples", [ctypes.c_void_p, ctypes.c_int, ctypes.c_ulonglong,
                                               ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_uint),
                                               ctypes.POINTER(NvmlSample)])
        self.reasons = self._declare("nvmlDeviceGetCurrentClocksEventReasons",
                                     [ctypes.c_void_p, ctypes.POINTER(ctypes.c_ulonglong)]) \
            or self._declare("nvmlDeviceGetCurrentClocksThrottleReasons",
                             [ctypes.c_void_p, ctypes.POINTER(ctypes.c_ulonglong)])

    def _declare(self, name, argtypes):
        """@brief 引数と戻り値の型を明示した関数を返す (古いドライバに無い関数はNone)"""
        function = getattr(self.lib, name, None)
        if function is not None:
            function.argtypes = argtypes
            function.restype = ctypes.c_int
        return function

    def handle(self, bdf):
        """@brief PCIの位置のGPUのハンドルを返し、初期化または照会に失敗した場合はNoneを返す"""
        if self.ready is None:
            self.ready = self.lib.nvmlInit_v2() == 0
        if not self.ready:
            return None
        if bdf not in self.handles:
            handle = ctypes.c_void_p()
            # NVMLのPCIの位置はドメインが8桁 (00000000:01:00.0の形)
            bus = ("0000" + bdf if len(bdf.split(":")[0]) == 4 else bdf).encode()
            ok = self.lib.nvmlDeviceGetHandleByPciBusId_v2(bus, ctypes.byref(handle)) == 0
            self.handles[bdf] = handle if ok else None
        return self.handles[bdf]

    def close(self):
        if self.ready:
            self.lib.nvmlShutdown()
            self.ready = False

    def _calibrate(self, handle):
        """
        @brief 標本の時刻がどの時計かを、現在の時刻との差で決める

        GPUが止まっていると最新の標本が古いため、差の大小で比べる
        標本が無い場合はunknownを返し、次の照会で決め直す
        """
        samples = self.samples(handle, raw=True)
        if not samples:
            return ("unknown", 0.0)
        newest = max(t for t, _ in samples) / 1e6
        wall = time.time()
        mono = time.monotonic()
        if abs(newest - wall) < abs(newest - mono):
            return ("realtime", wall - mono)
        return ("monotonic", 0.0)

    def samples(self, handle, raw=False):
        """
        @brief ドライバが保持しているSMのクロックの標本の履歴を、(monotonicの時刻, 値) のリストで返す

        取れなかった場合は空のリストを返し、理由をsample_errorに残す
        """
        value_type = ctypes.c_int()
        count = ctypes.c_uint()
        sample_type = self.PROCESSOR_CLK_SAMPLES
        result = self.lib.nvmlDeviceGetSamples(handle, sample_type, 0, ctypes.byref(value_type),
                                               ctypes.byref(count), None)
        if result != 0 or count.value == 0:
            self.sample_error = f"nvmlDeviceGetSamples={result} count={count.value}"
            return []
        buffer = (NvmlSample * count.value)()
        result = self.lib.nvmlDeviceGetSamples(handle, sample_type, 0, ctypes.byref(value_type),
                                               ctypes.byref(count), buffer)
        if result != 0:
            self.sample_error = f"nvmlDeviceGetSamples={result}"
            return []
        self.sample_error = None
        values = []
        for sample in buffer[:count.value]:
            data = bytes(sample.value)
            kind = value_type.value
            if kind == 0:
                value = ctypes.c_double.from_buffer_copy(data).value
            elif kind in (1, 5):
                value = int.from_bytes(data[:4], "little", signed=kind == 5)
            elif kind == 6:
                value = int.from_bytes(data[:2], "little")
            else:
                value = int.from_bytes(data, "little", signed=kind == 4)
            values.append((sample.timeStamp, value))
        if raw:
            return values
        if self.clock_base[0] == "unknown":
            self.clock_base = self._calibrate(handle)
        mode, offset = self.clock_base
        if mode == "unknown":
            self.sample_error = "標本の時計が不明"
            return []  # 時計が不明な標本は打鍵の時刻に割り当てられない
        return [(t / 1e6 - offset, v) for t, v in values]

    def query(self, bdf):
        """@brief P-state・クロック・上限のクロック・電力・要因と、クロックの標本の履歴を照会する"""
        handle = self.handle(bdf)
        if handle is None:
            return None
        pstate = ctypes.c_int()
        clock = ctypes.c_uint()
        upper = ctypes.c_uint()
        power = ctypes.c_uint()
        reasons = ctypes.c_ulonglong()
        state = {}
        if self.lib.nvmlDeviceGetPerformanceState(handle, ctypes.byref(pstate)) == 0:
            state["pstate"] = f"P{pstate.value}"
        if self.lib.nvmlDeviceGetClockInfo(handle, self.CLOCK_SM, ctypes.byref(clock)) == 0:
            state["clock_mhz"] = clock.value
        if self.lib.nvmlDeviceGetMaxClockInfo(handle, self.CLOCK_SM, ctypes.byref(upper)) == 0:
            state["upper_mhz"] = upper.value
        if self.lib.nvmlDeviceGetPowerUsage(handle, ctypes.byref(power)) == 0:
            state["power_w"] = power.value / 1000
        if self.reasons and self.reasons(handle, ctypes.byref(reasons)) == 0:
            state["reasons"] = hex(reasons.value)
        state["clock_samples"] = self.samples(handle)
        if not state["clock_samples"]:
            state["clock_error"] = self.sample_error
        return state


class GpuObserver:
    """
    @brief 試行の後に、測るGPUのみの状態を照会する

    PCIの位置が分かったGPUのみを読み、電源が切れているGPUは読まない (読むとGPUを起こすため)
    NVIDIAはNVML (無い場合は[nvidia-smi])、AMDとIntelはsysfsを読む
    """

    def __init__(self, nvml):
        self.nvml = nvml
        self.info = None
        self.backend = "none"

    def set_device(self, device, info):
        self.info = info if device != "CPU" else None
        self.backend = "none"
        if not self.info or not self.info.get("bdf"):
            return
        if self.info.get("vendor") == "0x10de":
            self.backend = "nvml" if self.nvml else ("nvidia-smi" if shutil.which("nvidia-smi") else "sysfs")
        else:
            self.backend = "sysfs"

    def query(self, window_start, measured_start, measured_end):
        """
        @brief 試行の直後に1回のみ照会する

        Args:
            window_start: 止め始めた時刻 (monotonic)
            measured_start: 測った打鍵を送った時刻
            measured_end: 測った打鍵の応答の時刻
        """
        if self.backend == "none":
            return {}
        bdf = self.info["bdf"]
        if nc.gpu_runtime_suspended(pci_path(bdf)):
            return {"runtime_status": "suspended"}
        state = read_gpu_state(pci_path(bdf), self.info.get("vendor"))
        if self.backend == "nvml":
            nvml_state = self.nvml.query(bdf)
            if nvml_state is None:
                self.backend = "nvidia-smi" if shutil.which("nvidia-smi") else "sysfs"
            else:
                samples = nvml_state.pop("clock_samples", [])
                before = [v for t, v in samples if measured_start - 0.25 <= t < measured_start]
                during = [v for t, v in samples if measured_start <= t <= measured_end + 0.02]
                idle = [v for t, v in samples if window_start <= t < measured_start]
                nvml_state["clock_before_mhz"] = min(before) if before else None
                nvml_state["clock_during_mhz"] = [min(during), max(during)] if during else None
                nvml_state["clock_idle_min_mhz"] = min(idle) if idle else None
                state.update(nvml_state)
                return state
        if self.backend == "nvidia-smi":
            state.update(query_nvidia_smi(bdf) or {})
        return state


# ---------------------------------------------------------------- スレッドの状態

class ProcSampler:
    """@brief 計測対象の要求中のみ、サーバの全スレッドの/procを2msごとに読み取る"""

    def __init__(self):
        self.pid = None
        self.armed = threading.Event()
        self.stop_event = threading.Event()
        self.samples = []
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()
        self.comms = {}

    def attach(self, pid):
        self.pid = pid
        self.comms = {}

    def arm(self):
        self.samples = []
        self.armed.set()

    def disarm(self):
        self.armed.clear()
        time.sleep(0)
        return self.samples

    def stop(self):
        self.stop_event.set()
        self.armed.set()

    def _run(self):
        while not self.stop_event.is_set():
            self.armed.wait()
            if self.stop_event.is_set():
                return
            pid = self.pid
            tids = []
            try:
                tids = os.listdir(f"/proc/{pid}/task")
            except OSError:
                pass
            now = time.monotonic()
            for tid in tids:
                base = f"/proc/{pid}/task/{tid}"
                stat = read_text(base + "/stat", 1024)
                if not stat:
                    continue
                fields = stat[stat.rfind(")") + 2:].split()
                if len(fields) < 13:
                    continue
                state = fields[0]
                wchan = ""
                syscall = ""
                if state != "R":
                    wchan = (read_text(base + "/wchan", 128) or "").strip()
                    text = (read_text(base + "/syscall", 256) or "").split()
                    if text and text[0].lstrip("-").isdigit():
                        number = int(text[0])
                        syscall = SYSCALL_NAMES.get(number, str(number))
                if tid not in self.comms:
                    self.comms[tid] = (read_text(base + "/comm", 64) or "").strip()
                self.samples.append((now, tid, state, int(fields[11]), int(fields[12]), wchan, syscall))
            time.sleep(PROC_PERIOD_SEC)


def read_gpu_clock_mhz(pci_dir, vendor):
    """
    @brief AMDまたはIntelのGPUの現在のクロック (MHz) のみを読む

    呼び出し元が事前にpower/runtime_statusを確認すること
    """
    if vendor == "0x1002":
        current, _ = parse_dpm_levels(read_text(os.path.join(pci_dir, "pp_dpm_sclk"), 4096))
        return current
    if vendor == "0x8086":
        xe = os.path.join(pci_dir, "tile0", "gt0", "freq0")
        if os.path.isdir(xe):
            return read_int(os.path.join(xe, "act_freq")) or read_int(os.path.join(xe, "cur_freq"))
        cards = sorted(glob.glob(os.path.join(glob.escape(pci_dir), "drm", "card[0-9]*")))
        base = cards[0] if cards else pci_dir
        act = read_int(os.path.join(base, "gt_act_freq_mhz"))
        if act is not None:
            return act or read_int(os.path.join(base, "gt_cur_freq_mhz"))
        base = os.path.join(pci_dir, "gt", "gt0")
        return read_int(os.path.join(base, "rps_act_freq_mhz")) or read_int(os.path.join(base, "rps_cur_freq_mhz"))
    return None


class GpuClockSampler:
    """
    @brief get_candidatesの送信から応答までのみ、AMD/IntelのGPUクロックを2msごとに読む

    毎回の読み取りの直前にruntime_statusがactiveかunsupportedであることを確かめる
    停止時はロックで進行中の読み取りの完了を待機し、最小・最大・標本数のみを返す
    """

    def __init__(self, period_sec=PROC_PERIOD_SEC, reader=None):
        self.period_sec = period_sec
        self._reader = reader or read_gpu_clock_mhz
        self.pci_dir = None
        self.vendor = None
        self.enabled = False
        self._lock = threading.Lock()
        self._cond = threading.Condition(self._lock)
        self._active = False
        self._in_read = False
        self._stop_requested = False
        self._samples = []
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()

    def configure(self, device, info):
        """@brief 計測対象のGPUを設定する (AMD/IntelのGPUかつPCIの位置が判明している場合のみ有効)"""
        self.stop_window()
        with self._lock:
            if device != "CPU" and info and info.get("bdf") and info.get("vendor") in ("0x1002", "0x8086"):
                self.pci_dir = pci_path(info["bdf"])
                self.vendor = info["vendor"]
                self.enabled = True
            else:
                self.pci_dir = None
                self.vendor = None
                self.enabled = False

    def configure_path(self, pci_dir, vendor):
        """@brief テスト向けにPCIディレクトリを直接指定して有効化する"""
        self.stop_window()
        with self._lock:
            if pci_dir and vendor in ("0x1002", "0x8086"):
                self.pci_dir = pci_dir
                self.vendor = vendor
                self.enabled = True
            else:
                self.pci_dir = None
                self.vendor = None
                self.enabled = False

    def start_window(self):
        """@brief 計測区間を開始する"""
        with self._lock:
            if not self.enabled:
                return
            self._samples = []
            self._active = True
            self._cond.notify_all()

    def stop_window(self):
        """
        @brief 計測区間を停止し、進行中の読み取りの完了を待機して集計結果を返す

        Returns:
            {"gpu_clock_during_min_mhz", "gpu_clock_during_max_mhz", "gpu_clock_samples"}、標本が無い場合は{}
        """
        with self._lock:
            self._active = False
            self._cond.notify_all()
            while self._in_read:
                self._cond.wait()
            values = list(self._samples)
            self._samples = []
        if not values:
            return {}
        return {
            "gpu_clock_during_min_mhz": min(values),
            "gpu_clock_during_max_mhz": max(values),
            "gpu_clock_samples": len(values),
        }

    def stop(self):
        """@brief 標本のスレッドを終了する"""
        with self._lock:
            self._active = False
            self._stop_requested = True
            self._cond.notify_all()
        if self._thread.is_alive():
            self._thread.join(timeout=2)

    def _sample_once(self, pci_dir, vendor, reader):
        status = (read_text(os.path.join(pci_dir, "power", "runtime_status"), 64) or "").strip()
        if status not in ("active", "unsupported"):
            return None
        return reader(pci_dir, vendor)

    def _run(self):
        while True:
            with self._lock:
                while not self._active and not self._stop_requested:
                    self._cond.wait()
                if self._stop_requested:
                    return
                self._in_read = True
                pci_dir = self.pci_dir
                vendor = self.vendor
                reader = self._reader
            value = None
            try:
                value = self._sample_once(pci_dir, vendor, reader)
            finally:
                with self._lock:
                    if value is not None:
                        self._samples.append(value)
                    self._in_read = False
                    self._cond.notify_all()
            with self._lock:
                if not self._active or self._stop_requested:
                    continue
                self._cond.wait(timeout=self.period_sec)


def summarize_proc(samples, pid, comms):
    """
    @brief スレッドごとに、CPUで実行中だった標本数・CPU時間・待機場所をまとめる

    Returns:
        メインスレッドを優先し、実行中標本数・CPU時間の多い順に並べた要約 (最大4件)
    """
    threads = collections.defaultdict(list)
    for sample in samples:
        threads[sample[1]].append(sample)
    summary = []
    for tid, items in threads.items():
        states = collections.Counter(s[2] for s in items)
        waits = collections.Counter(f"{s[5] or '?'}/{s[6] or '?'}" for s in items if s[2] in ("S", "D"))
        cpu_ms = ((items[-1][3] + items[-1][4]) - (items[0][3] + items[0][4])) * 1000 / CLK_TCK
        summary.append({
            "tid": int(tid), "comm": comms.get(tid, ""), "main": str(tid) == str(pid),
            "samples": len(items), "running": states.get("R", 0), "disk": states.get("D", 0),
            "cpu_ms": cpu_ms, "waits": waits.most_common(3),
        })
    summary.sort(key=lambda s: (not s["main"], -s["running"], -s["cpu_ms"]))
    return summary[:4]


def describe_threads(summary):
    """@brief スレッドの要約を1行にする"""
    parts = []
    for item in summary:
        if not item["samples"]:
            continue
        name = "main" if item["main"] else (item["comm"] or str(item["tid"]))
        text = f"{name}: R {item['running']}/{item['samples']}"
        if item["disk"]:
            text += f" D {item['disk']}"
        if item["waits"]:
            text += " " + ",".join(f"{w}×{n}" for w, n in item["waits"][:2])
        parts.append(text)
    return "; ".join(parts)


# ---------------------------------------------------------------- スタックとperf

class Stacker:
    """@brief eu-stackでメインスレッドのスタックを取る"""

    def __init__(self, enabled):
        self.tool = shutil.which("eu-stack") if enabled else None

    def warm(self, pid):
        """@brief 初回はデバッグ情報の読み込みで約1秒かかるため、計測前に1回空打ちする"""
        if self.tool:
            run_text([self.tool, "-p", str(pid), "-1", "-n", "3"], timeout=20)

    def capture(self, pid):
        if self.tool:
            return run_text([self.tool, "-p", str(pid), "-1", "-m", "-n", "30"], timeout=5) or ""
        return ""


def stack_frames(text, limit=14):
    """@brief スタックの出力から、関数名と共有ライブラリ名のみを抽出する"""
    frames = []
    for line in text.splitlines():
        match = re.match(r"^#\d+\s+0x[0-9a-f]+\s+(?:in\s+)?(.+?)(?:\s+-\s+(\S+)|\s+from\s+(\S+)|\s+at\s+\S+)?\s*$", line)
        if not match:
            continue
        symbol = match.group(1).strip()
        library = os.path.basename(match.group(2) or match.group(3) or "")
        frames.append(f"{symbol} ({library})" if library else symbol)
        if len(frames) >= limit:
            break
    return frames


def perf_usable(work_dir):
    """@brief perfでユーザー空間の標本を取得できるかを、[true]コマンドを計測して確認する"""
    perf = shutil.which("perf")
    if not perf:
        return None, "perfが無い"
    output = os.path.join(work_dir, "perf-check.data")
    try:
        result = subprocess.run([perf, "record", "-q", "-e", "cpu-clock:u", "--all-user", "-k", "CLOCK_MONOTONIC",
                                 "-F", "999", "-o", output, "--", "true"], capture_output=True, text=True, timeout=30)
    except (OSError, subprocess.SubprocessError) as error:
        return None, f"perfを実行できない ({error})"
    finally:
        if os.path.exists(output):
            os.remove(output)
    if result.returncode != 0:
        return None, "perf recordが失敗した: " + (result.stderr.strip().splitlines() or [""])[-1][:200]
    return perf, ""


PERF_LINE_RE = re.compile(r"^\s*(\d+)\s+(\d+\.\d+):\s+(?:[0-9a-f]+\s+)?(.*?)\s+\(([^()]*)\)\s*$")


def parse_perf_script(text):
    """@brief perf scriptの出力を (時刻, tid, 関数, 共有ライブラリ) のリストにする"""
    samples = []
    for line in text.splitlines():
        match = PERF_LINE_RE.match(line)
        if match:
            samples.append((float(match.group(2)), int(match.group(1)), match.group(3) or "[unknown]",
                            os.path.basename(match.group(4))))
    return samples


def demangle_all(texts):
    """@brief Swiftのシンボル名をswift-demangleで復元する (利用できない場合はそのまま返す)"""
    tool = shutil.which("swift-demangle")
    if not tool or not texts:
        return texts
    joined = "\n".join(t.replace("\n", " ") for t in texts)
    try:
        result = subprocess.run([tool, "--simplified"], input=joined, capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.SubprocessError):
        return texts
    lines = result.stdout.split("\n")
    return lines[:len(texts)] if result.returncode == 0 and len(lines) >= len(texts) else texts


# ---------------------------------------------------------------- サーバのログ

def analyze_log(text):
    """
    @brief サーバのログから、異常・プローブ・デバイス・融合テスト・バックエンド・グラフ分割数・演算時間・keepaliveの情報を抽出する

    Returns:
        {"problems", "probe", "devices", "fusion", "backends", "splits_max", "ops", "op_counts", "keepalive",
         "offloaded_layers", "vk_timestamp"}
    """
    result = {"problems": [], "probe": [], "devices": [], "fusion": [], "backends": [], "splits_max": None,
              "ops": collections.Counter(), "op_counts": collections.Counter(), "keepalive": False,
              "offloaded_layers": [], "vk_timestamp": []}
    in_timings = False
    for line in text.splitlines():
        if line.startswith("Vulkan Timings:"):
            in_timings = True
            continue
        if in_timings:
            if line.startswith("Total time:"):
                in_timings = False
                continue
            match = PERF_OP_RE.match(line)
            if match:
                result["ops"][match.group(1)] += float(match.group(4))
                result["op_counts"][match.group(1)] += int(match.group(2))
            continue
        if PROBE_MARK in line:
            result["probe"].append(line.strip()[:300])
        if any(mark in line for mark in PROBLEM_MARKS):
            result["problems"].append(line.strip()[:300])
        if FUSION_MARK in line:
            result["fusion"].append(line.strip()[:300])
        if KEEPALIVE_MARK in line:
            result["keepalive"] = True
        match = BACKEND_RE.search(line)
        if match:
            result["backends"].append(f"{match.group(1)}: {os.path.basename(match.group(2))}")
        match = SPLITS_RE.search(line)
        if match:
            counts = [int(value) for value in match.groups() if value]
            result["splits_max"] = max([result["splits_max"] or 0] + counts)
        match = OFFLOADED_RE.search(line)
        if match:
            entry = {"offloaded": int(match.group(1)), "total": int(match.group(2))}
            if entry not in result["offloaded_layers"]:
                result["offloaded_layers"].append(entry)
        match = VK_TIMESTAMP_RE.search(line)
        if match:
            entry = {"device": match.group(1).strip(), "queue_family": int(match.group(2)),
                     "valid_bits": int(match.group(3)), "period": float(match.group(4)),
                     "gpu_spans": match.group(5)}
            if entry not in result["vk_timestamp"]:
                result["vk_timestamp"].append(entry)
    result["devices"] = parse_ggml_vulkan_devices(text)
    result["problems"] = list(dict.fromkeys(result["problems"]))[:20]
    result["probe"] = list(dict.fromkeys(result["probe"]))[:10]
    result["fusion"] = list(dict.fromkeys(result["fusion"]))[:10]
    result["backends"] = list(dict.fromkeys(result["backends"]))
    return result


class LogTail:
    """@brief サーバのログの追記分を読み取る"""

    def __init__(self, path):
        self.path = path
        self.offset = 0

    def read(self):
        try:
            with open(self.path, "rb") as f:
                f.seek(self.offset)
                data = f.read()
        except OSError:
            return ""
        self.offset += len(data)
        return data.decode("utf-8", errors="replace")


class EvidenceTail:
    """@brief 証跡ログの追記行をJSONとして読み取る (サーバは応答前に1行ずつ出力する)"""

    def __init__(self, path):
        self.file = open(path, encoding="utf-8")
        self.buffer = ""

    def read(self):
        self.buffer += self.file.read()
        lines = self.buffer.split("\n")
        self.buffer = lines.pop()
        events = []
        for line in lines:
            if line.strip():
                try:
                    events.append(json.loads(line))
                except ValueError:
                    continue
        return events

    def close(self):
        self.file.close()


def find_server_pid(root_pid, server_path):
    """@brief 起動用のスクリプト (perf等) の子孫から、実際のサーバのPIDを探す"""
    target = os.path.realpath(server_path)
    pending = [root_pid]
    while pending:
        pid = pending.pop(0)
        try:
            if os.path.realpath(f"/proc/{pid}/exe") == target:
                return pid
        except OSError:
            pass
        for task in glob.glob(f"/proc/{pid}/task/*/children"):
            pending.extend(int(c) for c in (read_text(task) or "").split())
    return root_pid


def shlex_quote(text):
    """@brief シェルの引数用に文字列をクォートする"""
    return "'" + str(text).replace("'", "'\"'\"'") + "'"


# ---------------------------------------------------------------- 計測の本体

class Session:
    """
    @brief 1つの隔離サーバと、その要求ごとの記録を扱う

    サーバが異常終了した・応答しない場合も計測全体は止めず、終了状態・ログ末尾・クラッシュ記録を残す
    """

    def __init__(self, ctx, name, device, model_label, model_path, extra_env, estimate, variant=""):
        self.ctx = ctx
        self.name = name
        self.device = device
        self.model_label = model_label
        self.model_path = model_path
        self.variant = variant
        self.kind = None
        self.learning = False
        self.hwmon_end = None
        self.estimate = estimate
        self.records = []
        self.problems = []
        self.finals = {}  # 読みから通常変換の先頭候補への辞書 (CPUとの照合用)
        self.stats_supported = None
        self.configure_ms = None
        self.configure_compiles = None
        self.max_run_delay_ns = None
        self.pgid = None
        self.server = None
        self.finished = False
        self.failure = None
        self.timed_out = False
        self.timeout_stack = []
        self.exit_code = None
        self.log_tail = []
        self.crash_record = None
        self.analysis = analyze_log("")
        # ソケットのパスは108バイトまでのため、ディレクトリ名は番号のみにする
        self.root = os.path.join(ctx.work_dir, "r", f"{len(ctx.sessions):02d}")
        os.makedirs(self.root, exist_ok=True)
        self.log_path = os.path.join(self.root, "server", "server.log")
        self.perf_data = os.path.join(self.root, "perf.data") if ctx.perf else None
        launcher = os.path.join(self.root, "launch.sh")
        prefix = ""
        if self.perf_data:
            prefix = (f"{shlex_quote(ctx.perf)} record -q -e cpu-clock:u --all-user -k CLOCK_MONOTONIC -F 999 "
                      f"-o {shlex_quote(self.perf_data)} -- ")
        with open(launcher, "w", encoding="utf-8") as f:
            f.write("#!/bin/sh\n")
            f.write(f"exec {prefix}{shlex_quote(sys.executable)} {shlex_quote(ctx.ptracer)} "
                    f"{shlex_quote(ctx.server_path)}\n")
        os.chmod(launcher, 0o700)
        env = dict(SESSION_ENV)
        env.update(extra_env)
        if device != "CPU":
            env.update(PIPELINE_STATS_ENV)
        # 親の指定か既定値として実際に渡る空回りの回数を、構成ごとの環境変数としてレポートに残す
        spin_count = nc.apply_default_gomp_spincount({**os.environ, **env}).get("GOMP_SPINCOUNT")
        if spin_count is not None:
            env["GOMP_SPINCOUNT"] = spin_count
        self.env = env
        ctx.sessions.append(self)
        ctx.progress(self)
        try:
            self.server = nc.Server(ctx.pb, launcher, ctx.args.lib_dir, ctx.args.dictionary,
                                    os.path.join(self.root, "server"), env)
        except RuntimeError as error:
            self.failure = f"サーバが起動しませんでした ({error})"
            self.exit_code = getattr(error, "exit_code", None)
            self._finish()
            raise
        self.pgid = self.server.proc.pid
        # サーバの応答停止で計測全体が止まるのを防ぐため、要求ごとに期限を設ける
        self.server.sock.settimeout(RPC_TIMEOUT_SEC)
        self.pid = find_server_pid(self.server.proc.pid, ctx.server_path)
        self.log = LogTail(self.server.log_path)
        self.evidence = EvidenceTail(self.server.perf_path)
        ctx.procs.attach(self.pid)
        ctx.gpu.set_device(device, ctx.device_info.get(device))
        ctx.gpu_clock.configure(device, ctx.device_info.get(device))
        if ctx.server_version is None:
            ctx.server_version = read_lock_version(os.path.join(self.root, "server", "runtime"))

    def configure(self, learning=False):
        """
        @brief latencyと同じ条件をサーバに適用する

        learningがTrueの場合は学習を有効にし、誤字訂正を無効にする
        """
        self.learning = bool(learning)
        started = time.monotonic()
        self._guard(lambda: nc.latency_configure(self.server, self.ctx.args, self.model_path, self.device, learning))
        self.configure_ms = (time.monotonic() - started) * 1000
        self.evidence.read()
        text = self.log.read()
        if self.device != "CPU":
            # 設定適用時のウォームアップで必ずコンパイルが起きるため、0件なら統計拡張に非対応と判定する
            self.stats_supported = STATS_MARK in text
            self.configure_compiles = text.count(STATS_MARK) if self.stats_supported else None
        self.ctx.stacker.warm(self.pid)

    def _guard(self, function):
        """@brief サーバとの通信失敗を記録してから再送出する (タイムアウト時はスタックも取得する)"""
        try:
            return function()
        except (OSError, RuntimeError) as error:
            if isinstance(error, socket.timeout) and not self.timed_out:
                self.timed_out = True
                self.timeout_stack = stack_frames(self.ctx.stacker.capture(self.pid), 30)
            if self.failure is None:
                self.failure = "応答がありません (タイムアウト)" if self.timed_out else str(error)
            raise

    def call(self, request):
        """@brief 要求を1件送り、応答・開始時刻・終了時刻・証跡を返す"""
        started = time.monotonic()
        response = self._guard(lambda: self.server.call(request))
        ended = time.monotonic()
        return response, started, ended, self.evidence.read()

    def keystroke(self, char, info, detail=True, stack=False):
        """
        @brief 1打鍵 (input_charとget_candidates(is_suggest=True)) を送って記録する

        Args:
            char: 入力する文字
            info: 記録に付ける試験名等の辞書
            detail: スレッドの状態を記録するか
            stack: get_candidatesの実行中にスタックを取得するか
        """
        pb = self.ctx.pb
        record = dict(info)
        record.update({"session": self.name, "device": self.device, "model": self.model_label})
        record["cpu_mhz"] = nc.read_cpu_clock_mhz().get("cpu_avg_mhz")
        majflt = read_majflt(self.pid)
        self.log.read()
        sched_before = read_thread_sched(self.pid)
        if detail:
            self.ctx.procs.arm()
        request = pb.RequestEnvelope()
        request.input_char.text = char
        _, start1, end1, events1 = self.call(request)
        request = pb.RequestEnvelope()
        request.get_candidates.is_suggest = True
        stacks = []
        clock_active = detail and self.device != "CPU" and self.ctx.gpu_clock.enabled
        clock_stats = {}
        if clock_active:
            self.ctx.gpu_clock.start_window()
        try:
            if stack and self.ctx.stacker.tool:
                box = {}
                worker = threading.Thread(target=lambda: box.update(result=self._safe_call(request)))
                start2 = time.monotonic()
                worker.start()
                while worker.is_alive() and len(stacks) < 5:
                    captured = self.ctx.stacker.capture(self.pid)
                    if worker.is_alive() or captured:
                        # 生のスタックはパスを含むため、関数名と共有ライブラリ名のみを残す
                        stacks.append({"at_ms": (time.monotonic() - start2) * 1000,
                                       "frames": stack_frames(captured, 30)})
                worker.join()
                end2 = time.monotonic()
                if isinstance(box.get("result"), Exception):
                    raise box["result"]
                events2 = self.evidence.read()
            else:
                _, start2, end2, events2 = self.call(request)
        finally:
            if clock_active:
                clock_stats = self.ctx.gpu_clock.stop_window()
        sched_after = read_thread_sched(self.pid)
        samples = self.ctx.procs.disarm() if detail else []
        text = self.log.read()
        after_majflt = read_majflt(self.pid)
        input_event = next((e for e in events1 if e.get("type") == "inputChar"), {})
        candidate_event = next((e for e in events2 if e.get("type") == "getCandidates"), {})
        stages = candidate_event.get("stages", {})
        counters = candidate_event.get("counters", {})
        record.update({
            "t_start": start1, "t_end": end2,
            "rt_input_ms": (end1 - start1) * 1000, "rt_candidates_ms": (end2 - start2) * 1000,
            "rt_ms": (end1 - start1 + end2 - start2) * 1000,
            "server_input_ms": input_event.get("total_ms"), "server_candidates_ms": candidate_event.get("total_ms"),
            "candidate_ms": stages.get("candidate_generation_ms"),
            "inference_ms": stages.get("zenzai_inference_ms", 0.0),
            "draft_ms": stages.get("zenzai_draft_ms"), "vocab_scan_ms": stages.get("zenzai_vocab_scan_ms"),
            "inference_count": counters.get("zenzai_inference_count", 0),
            "fed_tokens": counters.get("zenzai_fed_tokens"), "reused_tokens": counters.get("zenzai_reused_tokens"),
            "stages": stages, "counters": counters,
            "input_stages": input_event.get("stages", {}), "input_counters": input_event.get("counters", {}),
            "input_zenzai": input_event.get("zenzai"), "zenzai": candidate_event.get("zenzai"),
            "majflt": (after_majflt - majflt) if majflt is not None and after_majflt is not None else None,
            "compiles": text.count(STATS_MARK), "fusion_tests": text.count(FUSION_MARK),
            "gpu_exec_us": sum(float(v) for v in PERF_TOTAL_RE.findall(text)) if "Total time" in text else None,
            "stack_trial": bool(stack),
            "background_ms": background_ms(events1, "inputChar") + background_ms(events2, "getCandidates"),
        })
        if record["server_input_ms"] is not None and record["server_candidates_ms"] is not None:
            record["server_ms"] = record["server_input_ms"] + record["server_candidates_ms"]
        else:
            record["server_ms"] = None
        record.update(diff_thread_sched(sched_before, sched_after, self.pid))
        if clock_stats:
            record.update(clock_stats)
        if detail:
            record["threads"] = summarize_proc(samples, self.pid, self.ctx.procs.comms)
        if stacks:
            record["stacks"] = stacks
        record["layer_invalid"] = layer_violations(record)
        self.records.append(record)
        return record

    def _safe_call(self, request):
        try:
            return self._guard(lambda: self.server.call(request))
        except Exception as error:  # 呼び出し元のスレッドで再送出する
            return error

    def simple(self, kind, **fields):
        """@brief 記録しない要求を送る"""
        request = self.ctx.pb.RequestEnvelope()
        if kind == "new":
            request.new_composing_text.SetInParent()
        elif kind == "context":
            request.set_context.context = fields["context"]
            request.set_context.anchor = fields["anchor"]
        elif kind == "convert":
            request.get_candidates.is_suggest = False
        response, _, _, _ = self.call(request)
        return response

    def convert(self, item, info):
        """@brief 通常変換 (is_suggest=False) を送り、phase="convert"として記録して先頭候補を保存する"""
        request = self.ctx.pb.RequestEnvelope()
        request.get_candidates.is_suggest = False
        response, started, ended, events = self.call(request)
        event = next((e for e in events if e.get("type") == "getCandidates"), {})
        stages = event.get("stages", {})
        counters = event.get("counters", {})
        record = dict(info or {})
        record.update({"session": self.name, "device": self.device, "model": self.model_label,
                       "phase": "convert", "t_start": started, "t_end": ended,
                       "rt_input_ms": 0.0, "rt_candidates_ms": (ended - started) * 1000,
                       "rt_ms": (ended - started) * 1000,
                       "server_input_ms": 0.0, "server_candidates_ms": event.get("total_ms"),
                       "server_ms": event.get("total_ms"),
                       "candidate_ms": stages.get("candidate_generation_ms"),
                       "inference_ms": stages.get("zenzai_inference_ms", 0.0),
                       "draft_ms": stages.get("zenzai_draft_ms"),
                       "vocab_scan_ms": stages.get("zenzai_vocab_scan_ms"),
                       "inference_count": counters.get("zenzai_inference_count", 0),
                       "fed_tokens": counters.get("zenzai_fed_tokens"),
                       "reused_tokens": counters.get("zenzai_reused_tokens"),
                       "stages": stages, "counters": counters,
                       "input_stages": {}, "input_counters": {}, "input_zenzai": None,
                       "zenzai": event.get("zenzai"),
                       "majflt": None, "compiles": 0, "fusion_tests": 0, "gpu_exec_us": None,
                       "stack_trial": False, "background_ms": background_ms(events, "getCandidates")})
        record["layer_invalid"] = layer_violations(record)
        self.records.append(record)
        candidates = list(response.candidates.candidates)
        if candidates and item is not None:
            key = (item.reading, item.left, item.right) if (item.left or item.right) else item.reading
            self.finals.setdefault(key, candidates[0].text)
        return response

    def type_reading(self, item, info, detail=True):
        """@brief 読みをinterval_ms間隔 (既定60ms) で入力し、最後に通常変換を要求する"""
        interval = self.ctx.args.interval_ms / 1000
        self.simple("new")
        if item.left or item.right:
            self.simple("context", context=item.left + item.right, anchor=len(item.left))
        records = []
        for index, char in enumerate(item.reading):
            started = time.monotonic()
            records.append(self.keystroke(char, dict(info, index=index), detail=detail))
            time.sleep(max(0.0, interval - (time.monotonic() - started)))
        response = self.convert(item, info)
        if not response.candidates.candidates:
            self.problems.append(f"通常変換の候補が空でした (読み: {item.reading})")
        return records

    def stop(self):
        """@brief サーバを止め、終了状態・ログの問題・perfの標本を記録に加える"""
        if self.finished:
            return
        # 切断時はサーバが終了処理中の可能性があるため、終了状態を取得できるまで少し待機する
        if self.pid:
            self.max_run_delay_ns = read_max_run_delay_ns(self.pid)
        wait = EXIT_WAIT_SEC if self.failure and not self.timed_out else 0.0
        self.server.stop(wait_exit=wait)
        self.exit_code = self.server.exit_code
        kill_group(self.pgid)
        self.pgid = None  # PIDが別プロセスへ再利用された際の誤停止を防ぐ
        self.evidence.close()
        problem = nc.check_model_loaded(self.server.log_path, self.device)
        if problem:
            self.problems.append(problem)
        if self.records and not any(r.get("inference_count") for r in self.records):
            self.problems.append("推論が1回も行われませんでした")
        if self.perf_data and os.path.exists(self.perf_data):
            self._attribute_perf()
            if not self.ctx.args.keep:
                os.remove(self.perf_data)  # 1セッションで数百MBになり得るため、集計の直後に消す
        self._finish()

    def _finish(self):
        """@brief ログ・クラッシュ記録を読み、異常があれば末尾のログを残す"""
        if self.device != "CPU" and self.hwmon_end is None:
            bdf = (self.ctx.device_info.get(self.device) or {}).get("bdf")
            if bdf:
                self.hwmon_end = read_hwmon_once(pci_path(bdf))
        self.finished = True
        text = read_text(self.log_path, 1 << 26) or ""
        self.analysis = analyze_log(text)
        if self.records and self.env.get("GGML_VK_KEEPALIVE") and not self.analysis["keepalive"]:
            self.problems.append("keepaliveが効いていません (ログに GGML_VK_KEEPALIVE=3s on がありません)")
        status, content = read_crash_record(os.path.join(self.root, "server", "state", "hazkey-community",
                                                         "zenzai_gpu_crash"))
        if status != "なし":
            self.crash_record = f"{status}: {content}" if content else status
        if self.abnormal():
            self.log_tail = nc.read_log_tail(self.log_path, LOG_TAIL_LINES)
        self.ctx.session_done(self)

    def abnormal(self):
        """@brief 異常終了・タイムアウト・起動の失敗・クラッシュ記録のいずれかがあればTrue"""
        return bool(self.failure or self.timed_out or self.crash_record
                    or (self.exit_code is not None and self.exit_code != 0))

    def _attribute_perf(self):
        """@brief perfの標本を打鍵の区間に割り当てる"""
        text = run_text([self.ctx.perf, "script", "-i", self.perf_data, "-F", "tid,time,ip,sym,dso", "--ns"],
                        timeout=600) or ""
        samples = parse_perf_script(text)
        if not samples:
            self.problems.append("perfの標本を読めませんでした")
            return
        samples.sort()
        times = [s[0] for s in samples]
        for record in self.records:
            if "threads" not in record:
                continue
            lo = bisect.bisect_left(times, record["t_start"])
            hi = bisect.bisect_right(times, record["t_end"])
            counter = collections.Counter(f"{s[2]} ({s[3]})" for s in samples[lo:hi])
            record["perf_top"] = counter.most_common(6)
            record["perf_samples"] = hi - lo


class Context:
    """@brief 実行全体の状態"""

    def __init__(self, args, work_dir):
        self.args = args
        self.work_dir = work_dir
        self.sessions = []
        self.server_version = None
        self.pb = None
        self.commands = None
        self.server_path = None
        self.available = {}
        self.device_info = {}
        self.perf = None
        self.perf_reason = ""
        self.stacker = Stacker(not args.no_stacks)
        self.procs = ProcSampler()
        self.gpu_clock = GpuClockSampler()
        self.sched_schedstats = None
        self.sched_wait_unsupported = False
        self.gguf = {}
        self.ptracer = os.path.join(work_dir, "ptracer.py")
        with open(self.ptracer, "w", encoding="utf-8") as f:
            f.write(PTRACER_SOURCE)
        self.gpu = None
        self.power = None
        self.tests = []
        self.cache_growth = {}
        self.environment_rows = []
        self.mismatches = {}
        self.nvml = None
        self.probe_details = {}
        self.probe_lines = []
        self.probe_tail = []
        self.kernel_lines = []
        self.kernel_reason = None
        self.vulkaninfo_error = None
        self.environment_warnings = []
        self.observed_max_clock = {}
        self.interrupted = False
        self.started_mono = time.monotonic()
        self.total = 0
        self.remaining_estimate = 0.0
        self.done_estimate = 0.0

    def plan(self, count, estimate):
        """@brief 実行するセッション数と見込み時間 (秒) を加える"""
        self.total += count
        self.remaining_estimate += estimate

    def progress(self, session):
        """@brief セッション開始時に、進捗と残りの見込み時間を表示する"""
        elapsed = time.monotonic() - self.started_mono
        # 見込みと実際の比で残りを補正する (遅いGPUほど見込みより延びるため)
        scale = elapsed / self.done_estimate if self.done_estimate > 0 else 1.0
        log(f"[{len(self.sessions)}/{self.total}] {session.name} "
            f"(経過 {elapsed / 60:.0f}分 / 残り約 {self.remaining_estimate * scale / 60:.0f}分)")

    def session_done(self, session):
        """@brief 終了したセッションの見込み時間を、残りから完了へ移す"""
        self.done_estimate += session.estimate
        self.remaining_estimate = max(0.0, self.remaining_estimate - session.estimate)


# ---------------------------------------------------------------- 読みの割り当て

def allocate_readings(readings, quick):
    """
    @brief 試験ごとに重ならない読みを割り当てる

    変換器のメモ化キャッシュは組成を跨いで残るため、同じサーバで同じ読みを2回使用しない
    """
    count = QUICK_STARTUP_READINGS if quick else STARTUP_READINGS
    plain = [r for r in readings if not r.left and not r.right] or readings
    by_length = sorted(plain, key=lambda r: (len(r.reading), r.reading))
    first = []
    second = []
    used = set()
    for i in range(count):
        target = by_length[min(len(by_length) - 1, i * (len(by_length) - 1) // max(1, count - 1))]
        if target.reading in used:
            continue
        first.append(target)
        used.add(target.reading)
    for predicate in (lambda r: bool(r.left), lambda r: bool(r.right)):
        item = next((r for r in readings if predicate(r) and r.reading not in used), None)
        if item is not None:
            first.append(item)
            used.add(item.reading)
    for item in first:
        # 同じか近い長さの別の読みを2周目に割り当てる
        candidates = sorted((r for r in by_length if r.reading not in used),
                            key=lambda r: abs(len(r.reading) - len(item.reading)))
        if candidates:
            second.append(candidates[0])
            used.add(candidates[0].reading)
    idle = []
    prefixes = set()
    for item in sorted(plain, key=lambda r: (-len(r.reading), r.reading)):
        if item.reading in used or len(item.reading) < 4 or item.reading[:4] in prefixes:
            continue
        idle.append(item)
        prefixes.add(item.reading[:4])
    commit = [r for r in plain if 3 <= len(r.reading) <= 8]
    return {"startup1": first, "startup2": second, "idle": idle, "commit": commit}


# ---------------------------------------------------------------- 試験

def run_startup(session, pool, stage):
    """@brief 起動直後の打鍵を全て記録する"""
    for item in pool:
        session.type_reading(item, {"test": "startup", "stage": stage})


def run_idle(session, pool, gaps, repeats, stacks):
    """
    @brief 入力を止めた後の1打鍵目と、続く最大2打鍵を計測する

    止めている間はGPUを起こす照会をしない (電源の状態のみを記録する)
    """
    interval = session.ctx.args.interval_ms / 1000
    items = iter(pool)
    for item in [next(items, None), next(items, None)]:
        if item:
            session.type_reading(item, {"test": "warmup"}, detail=False)
    # 読みの長さと止めた時間の組が偏らないよう、反復ごとに読みの割り当てと止める順をずらす
    remaining = list(items)
    plan = []
    for repeat in range(repeats):
        block = remaining[repeat * len(gaps):(repeat + 1) * len(gaps)]
        order = gaps[repeat % len(gaps):] + gaps[:repeat % len(gaps)]
        for position, gap in enumerate(order):
            index = (position + repeat) % len(gaps)
            plan.append((gap, repeat, False, block[index] if index < len(block) else None))
    extra = remaining[repeats * len(gaps):]
    if stacks and session.ctx.stacker.tool and session.device != "CPU":
        stack_gaps = [gap for gap in gaps if gap >= STACK_MIN_GAP]
        plan += [(gap, 0, True, extra[i] if i < len(extra) else None) for i, gap in enumerate(stack_gaps)]
    for gap, repeat, stack, item in plan:
        if item is None:
            session.problems.append("止めた後の1打鍵目の試験に使用する読みが足りません")
            return
        info = {"test": "idle", "gap": gap, "repeat": repeat, "reading_length": len(item.reading)}
        session.simple("new")
        for index in range(3):
            started = time.monotonic()
            last = session.keystroke(item.reading[index], dict(info, phase="prefix", index=index), detail=False)
            time.sleep(max(0.0, interval - (time.monotonic() - started)))
        gap_start = time.monotonic()
        time.sleep(max(0.0, gap - interval))
        measured = session.keystroke(item.reading[3], dict(info, phase="first", index=3), stack=stack)
        measured["idle_actual_s"] = measured["t_start"] - last["t_end"]
        for index in range(4, min(6, len(item.reading))):
            time.sleep(max(0.0, interval - (time.monotonic() - measured["t_end"])))
            session.keystroke(item.reading[index], dict(info, phase="after", index=index), detail=False)
        measured["power"] = session.ctx.power.window(gap_start, measured["t_start"])
        measured["gpu"] = session.ctx.gpu.query(gap_start, measured["t_start"], measured["t_end"])
        session.convert(item, info)


CPU_LOAD_SOURCE = """import ctypes, os, signal, sys, time

PR_SET_PDEATHSIG = 1
libc = ctypes.CDLL(None, use_errno=True)
libc.prctl.argtypes = [ctypes.c_int, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_ulong, ctypes.c_ulong]


def bind_parent(expected_ppid):
    if libc.prctl(PR_SET_PDEATHSIG, signal.SIGKILL, 0, 0, 0) != 0:
        os._exit(2)
    if os.getppid() != expected_ppid:
        os._exit(0)

parent_pid = int(sys.argv[1])
workers = int(sys.argv[2])
deadline_sec = int(sys.argv[3])
ready_path = sys.argv[4] if len(sys.argv) > 4 else ""

bind_parent(parent_pid)
monitor_pid = os.getpid()
children = []
for _ in range(workers):
    pid = os.fork()
    if pid == 0:
        bind_parent(monitor_pid)
        end = time.monotonic() + deadline_sec
        x = 0
        while time.monotonic() < end:
            for _ in range(10000):
                x += 1
        os._exit(0)
    children.append(pid)

if ready_path:
    tmp = ready_path + ".tmp"
    with open(tmp, "w", encoding="ascii") as f:
        f.write(" ".join(str(p) for p in [monitor_pid] + children) + "\\n")
    os.replace(tmp, ready_path)

end = time.monotonic() + deadline_sec
try:
    while time.monotonic() < end:
        for pid in children:
            waited, _ = os.waitpid(pid, os.WNOHANG)
            if waited != 0:
                os._exit(3)
        time.sleep(0.05)
finally:
    os.killpg(0, signal.SIGKILL)
os._exit(0)
"""


class CpuLoad:
    """
    @brief CPU競合の負荷を1つのプロセスグループ (監視用の子とワーカー群) で管理する

    監視用の子と各ワーカーはnice 0で動作し、prctl(PR_SET_PDEATHSIG, SIGKILL) の直後に
    os.getppid() を確かめることで、親がSIGKILLされても残らないようにする
    """

    def __init__(self, workers, deadline_sec, ready_path=None):
        self.workers = max(1, int(workers))
        self.deadline_sec = int(deadline_sec)
        self._owns_ready = ready_path is None
        self._ready_dir = None
        if ready_path is None:
            self._ready_dir = tempfile.mkdtemp(prefix="hzload-")
            ready_path = os.path.join(self._ready_dir, "pids")
        self.ready_path = ready_path
        self.proc = None
        self.pids = []
        self.exited_before_stop = False
        self._stopped = False

    def start(self, wait_timeout=10.0):
        """
        @brief 監視用の子と全ワーカーを起動し、準備完了まで有限の期限で待機する

        Returns:
            全ワーカーの起動を確認できたらTrue、早期終了または時間切れはFalse
        """
        parent_pid = os.getpid()
        self.proc = subprocess.Popen(
            [sys.executable, "-c", CPU_LOAD_SOURCE,
             str(parent_pid), str(self.workers), str(self.deadline_sec), self.ready_path],
            start_new_session=True,
            close_fds=True,
        )
        deadline = time.monotonic() + wait_timeout
        while time.monotonic() < deadline:
            if os.path.isfile(self.ready_path):
                text = (read_text(self.ready_path, 4096) or "").strip()
                if text:
                    try:
                        self.pids = [int(p) for p in text.split()]
                    except ValueError:
                        self.pids = []
                    if len(self.pids) >= self.workers + 1:
                        return True
            if self.proc.poll() is not None:
                self.exited_before_stop = True
                return False
            time.sleep(0.02)
        self.stop()
        return False

    def stop(self):
        """@brief 負荷のプロセスグループをSIGKILLで即時に終了し、一時ファイルを片付ける"""
        if self._stopped:
            return
        self._stopped = True
        if self.proc is not None:
            self.exited_before_stop = self.proc.poll() is not None
            try:
                os.killpg(self.proc.pid, signal.SIGKILL)
            except (ProcessLookupError, PermissionError):
                pass
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                pass
        if self._owns_ready and self._ready_dir:
            shutil.rmtree(self._ready_dir, ignore_errors=True)


def run_contention(session, pool, gaps, repeats):
    """
    @brief CPUを使い切る負荷の下で、止めた後の1打鍵目を計測する

    通常のidleの先頭2つの間隔 (gaps[:2]) を使用し、負荷はウォームアップの後の計測区間のみ動かす
    """
    interval = session.ctx.args.interval_ms / 1000
    items = iter(pool)
    for item in [next(items, None), next(items, None)]:
        if item:
            session.type_reading(item, {"test": "warmup"}, detail=False)
    remaining = list(items)
    contention_gaps = gaps[:2]
    plan = []
    for repeat in range(repeats):
        block = remaining[repeat * len(contention_gaps):(repeat + 1) * len(contention_gaps)]
        order = contention_gaps[repeat % len(contention_gaps):] + contention_gaps[:repeat % len(contention_gaps)]
        for position, gap in enumerate(order):
            index = (position + repeat) % len(contention_gaps)
            plan.append((gap, repeat, block[index] if index < len(block) else None))
    if any(item is None for _, _, item in plan):
        session.problems.append("CPU競合の試験に使用する読みが足りません")
        return
    workers = max(1, len(os.sched_getaffinity(0)))
    deadline_sec = max(300, int(session.estimate * 10))
    log("CPU競合の計測を開始します (数十秒間CPUを使い切るため、PCの操作が重くなります)")
    load = CpuLoad(workers, deadline_sec)
    started = False
    try:
        started = load.start()
        if not started:
            session.problems.append("CPU競合の負荷の子プロセスを起動できませんでした")
            return
        for gap, repeat, item in plan:
            info = {"test": "contention", "gap": gap, "repeat": repeat, "reading_length": len(item.reading)}
            session.simple("new")
            for index in range(3):
                started_at = time.monotonic()
                last = session.keystroke(item.reading[index], dict(info, phase="prefix", index=index), detail=False)
                time.sleep(max(0.0, interval - (time.monotonic() - started_at)))
            gap_start = time.monotonic()
            time.sleep(max(0.0, gap - interval))
            measured = session.keystroke(item.reading[3], dict(info, phase="first", index=3))
            measured["idle_actual_s"] = measured["t_start"] - last["t_end"]
            for index in range(4, min(6, len(item.reading))):
                time.sleep(max(0.0, interval - (time.monotonic() - measured["t_end"])))
                session.keystroke(item.reading[index], dict(info, phase="after", index=index), detail=False)
            measured["power"] = session.ctx.power.window(gap_start, measured["t_start"])
            measured["gpu"] = session.ctx.gpu.query(gap_start, measured["t_start"], measured["t_end"])
            session.convert(item, dict(info, phase="convert"))
    finally:
        load.stop()
        if started and load.exited_before_stop:
            session.problems.append("CPU競合の計測の途中で負荷の子プロセスが終了しました")


def correction_files(session):
    """@brief 隔離ルートのNagamochiの訂正ごとの状態ファイルの集合 (Nagamochi以外は常に空)"""
    return set(glob.glob(os.path.join(glob.escape(session.server.root), "state", "**", "nagamochi-history-v2", "**",
                                      "checkpoints", "*.bin"), recursive=True))


def run_commit(session, pool, count):
    """
    @brief 2番目の候補または先頭候補で確定した直後の打鍵を計測する

    確定の後はnew_composing_textを送らず、次の読みのinput_charを直接送る (学習の反映処理がその要求に含まれる)
    2番目の候補の確定 (Nagamochiは訂正履歴に記録される) と先頭候補の確定 (対照実験) を交互に行う
    """
    pb = session.ctx.pb
    commands = session.ctx.commands
    interval = session.ctx.args.interval_ms / 1000
    session.type_reading(pool[0], {"test": "warmup"}, detail=False)
    session.simple("new")
    previous = None
    files = correction_files(session)
    for index, item in enumerate(pool[1:count + 2]):
        info = {"test": "commit", "after": previous}
        for position, char in enumerate(item.reading):
            started = time.monotonic()
            record = session.keystroke(char, dict(info, index=position), detail=position < 3)
            if position == 0:
                now = correction_files(session)
                # 訂正し直した語の古いファイルは消えるため、件数ではなく新しいファイルの有無で判定する
                # ファイルの後に書く索引等に失敗した場合を除くため、サーバの記録の成否も確認する
                record["correction_recorded"] = bool(
                    now - files and record["input_counters"].get("nagamochi_record_ok"))
                files = now
            time.sleep(max(0.0, interval - (time.monotonic() - started)))
        if index >= count:
            break
        candidates = list(session.convert(item, dict(info, phase="convert")).candidates.candidates)
        want_second = index % 2 == 0
        choice = None
        if want_second:
            choice = next((i for i, c in enumerate(candidates) if i > 0 and not c.sub_hiragana
                           and not c.is_typo_correction and c.text != candidates[0].text), None)
        if choice is None and candidates and not candidates[0].sub_hiragana:
            choice = 0
        if choice is None:
            session.simple("new")
            previous = None
            continue
        request = pb.RequestEnvelope()
        request.commit_composition.kind = commands.COMMIT_CANDIDATE
        request.commit_composition.candidate_index = choice
        request.commit_composition.committed_text = candidates[choice].text
        try:
            response, start, end, events = session.call(request)
        except RuntimeError as error:
            session.problems.append(f"確定に失敗しました: {error}")
            session.simple("new")
            previous = None
            continue
        if not response.commit_composition_result.is_full_commit:
            session.simple("new")
            previous = None
            continue
        previous = "second" if choice > 0 else "top"
        time.sleep(0.3)


# ---------------------------------------------------------------- 集計

def compile_count(ctx, records):
    """@brief 打鍵中のコンパイル回数を返す (統計出力に非対応のGPUでは判別不可)"""
    unsupported = {s.name for s in ctx.sessions if s.stats_supported is False}
    if any(r["session"] in unsupported for r in records):
        return "判別不可"
    return sum(r["compiles"] for r in records)


def slow_threshold(records):
    """@brief 遅い打鍵のしきい値 (中央値の3倍かつ20ms以上)"""
    middle = median([r["rt_ms"] for r in records]) or 0.0
    return max(SLOW_FACTOR * middle, SLOW_MIN_MS)


LAYER_COMM = "通信・起床"
LAYER_BODY = "本体"
LAYER_AKKC = "AKKC非ニューラル"
LAYER_NEURAL = "AKKCニューラル制御"
LAYER_OTHER = "AKKCその他"
LAYER_CPU = "llama.cppのCPU側"
LAYER_WAIT = "計測済みのホスト待機"
LAYER_NAMES = [LAYER_COMM, LAYER_BODY, LAYER_AKKC, LAYER_NEURAL, LAYER_CPU, LAYER_WAIT]
LLAMA_PHASES = ["batch", "reserve", "memory_update", "output_reserve", "set_inputs",
                "build", "alloc", "compute", "output", "get_logits", "state_io"]
AKKC_L3_KEYS = ("akkc_dicdata_update_ms", "akkc_lattice_ms", "akkc_process_result_ms")
LAYER_EPS = 1e-6


def _record_durations(record):
    """@brief 記録から往復・サーバ内の時間を返す (inputCharを伴わない記録は入力を0とする)"""
    if record.get("phase") == "convert":
        rt_input = 0.0
        server_input = 0.0
        rt_candidates = record.get("rt_candidates_ms")
        rt = rt_input + rt_candidates if rt_candidates is not None else record.get("rt_ms")
        server = record.get("server_candidates_ms")
    else:
        rt_input = record.get("rt_input_ms")
        rt_candidates = record.get("rt_candidates_ms")
        if rt_input is not None and rt_candidates is not None:
            rt = rt_input + rt_candidates
        else:
            rt = record.get("rt_ms")
        server_input = record.get("server_input_ms")
        server_candidates = record.get("server_candidates_ms")
        if server_input is not None and server_candidates is not None:
            server = server_input + server_candidates
        else:
            server = record.get("server_ms")
    return rt, server


def _frame_active(stages, counters, prefix):
    if prefix == "":
        return bool(stages) or bool(counters)
    return any(key.startswith(prefix) for key in stages) or any(key.startswith(prefix) for key in counters)


def _frame_metrics(stages, counters, prefix, zenzai, is_main):
    """@brief 1つの枠 (本変換またはaux_) のAKKC・llama・待機の時間を返す"""
    if not _frame_active(stages, counters, prefix):
        return None
    active = True
    akkc = float(stages.get(prefix + "akkc_call_ms", 0.0) or 0.0)
    l3 = sum(float(stages.get(prefix + key, 0.0) or 0.0) for key in AKKC_L3_KEYS)
    llama_key = prefix + "llama_api_ms"
    llama_present = llama_key in stages
    aux_inference = (
        any(key.startswith(prefix + "zenzai_") for key in stages)
        or any(key.startswith(prefix + "zenzai_") for key in counters)
        or (prefix + "llama_memory_op_ms" in stages)
    )
    llama_missing = False
    wait_unmeasured = False
    if is_main and zenzai == "on" and not llama_present:
        llama_missing = True
    elif not is_main and not llama_present and aux_inference:
        llama_missing = True
    if llama_missing:
        llama = None
        wait = None
    elif llama_present:
        api = float(stages.get(prefix + "llama_api_ms", 0.0) or 0.0)
        memory_op = float(stages.get(prefix + "llama_memory_op_ms", 0.0) or 0.0)
        llama = api + memory_op
        wait_key = prefix + "llama_wait_ms"
        measured = counters.get(prefix + "llama_wait_measured", 1)
        if wait_key in stages and measured != 0:
            wait = float(stages.get(wait_key, 0.0) or 0.0)
        else:
            wait = None
            wait_unmeasured = True
    else:
        llama = 0.0
        wait = 0.0
    return {"active": active, "akkc": akkc, "l3": l3, "llama": llama, "wait": wait,
            "llama_missing": llama_missing, "wait_unmeasured": wait_unmeasured}


def _layer_metrics(record):
    """@brief 6層の値 (丸めない)・検査の違反・GPU区間の参考値を計算する"""
    if "stages" not in record and "input_stages" not in record and "layer_invalid" not in record:
        rt = record.get("rt_ms") or 0.0
        server = record.get("server_ms") if record.get("server_ms") is not None else rt
        candidate = record.get("candidate_ms") if record.get("candidate_ms") is not None else server
        inference = record.get("inference_ms") or 0.0
        l4 = LAYER_OTHER if record.get("zenzai") == "off" else LAYER_NEURAL
        return ({LAYER_COMM: rt - server, LAYER_BODY: server - candidate, LAYER_AKKC: candidate - inference,
                 l4: 0.0, LAYER_CPU: inference, LAYER_WAIT: None},
                [], None)
    rt, server = _record_durations(record)
    candidate_stages = record.get("stages") or {}
    candidate_counters = record.get("counters") or {}
    input_stages = record.get("input_stages") or {}
    input_counters = record.get("input_counters") or {}
    zenzai = record.get("zenzai")
    input_zenzai = record.get("input_zenzai")
    rpcs = [("candidate", candidate_stages, candidate_counters, zenzai, record.get("server_candidates_ms")),
            ("input", input_stages, input_counters, input_zenzai, record.get("server_input_ms"))]
    violations = []
    frames = []
    active_any = False
    for rpc, stages, counters, mode, server_rpc in rpcs:
        rpc_akkc = 0.0
        rpc_active = False
        for frame_prefix, label, is_main in (("", "main", True), ("aux_", "aux", False)):
            metrics = _frame_metrics(stages, counters, frame_prefix, mode, is_main)
            if metrics is None:
                continue
            rpc_active = True
            active_any = True
            frames.append(metrics)
            rpc_akkc += metrics["akkc"]
            if metrics["llama"] is not None:
                if metrics["l3"] + metrics["llama"] > metrics["akkc"] + LAYER_EPS:
                    violations.append(f"{rpc}:{label}:l3+llama>akkc")
                if metrics["wait"] is not None and metrics["wait"] > metrics["llama"] + LAYER_EPS:
                    violations.append(f"{rpc}:{label}:wait>llama")
        if rpc_active and server_rpc is not None and rpc_akkc > server_rpc + LAYER_EPS:
            violations.append(f"{rpc}:akkc>server")
    l4_name = LAYER_OTHER if zenzai == "off" else LAYER_NEURAL
    if not active_any:
        values = {LAYER_COMM: rt - server if rt is not None and server is not None else None,
                  LAYER_BODY: None, LAYER_AKKC: None, l4_name: None, LAYER_CPU: None, LAYER_WAIT: None}
        return values, violations, None
    akkc = sum(f["akkc"] for f in frames)
    l3 = sum(f["l3"] for f in frames)
    llama_missing = any(f["llama_missing"] for f in frames)
    wait_unmeasured = any(f["wait_unmeasured"] for f in frames)
    if llama_missing:
        llama = None
        wait = None
    else:
        llama = sum(f["llama"] for f in frames)
        wait = None if wait_unmeasured else sum(f["wait"] for f in frames)
    values = {
        LAYER_COMM: rt - server if rt is not None and server is not None else None,
        LAYER_BODY: server - akkc if server is not None else None,
        LAYER_AKKC: l3,
        l4_name: (akkc - l3 - llama) if (akkc is not None and llama is not None) else None,
        LAYER_CPU: (llama - wait) if (llama is not None and wait is not None) else None,
        LAYER_WAIT: wait,
    }
    missing = 0
    for bucket in (candidate_counters, input_counters):
        for key in ("llama_gpu_spans_missing", "aux_llama_gpu_spans_missing"):
            missing += bucket.get(key, 0) or 0
    spans = []
    for bucket in (candidate_stages, input_stages):
        for key in ("llama_gpu_span_ms", "aux_llama_gpu_span_ms"):
            if key in bucket and bucket[key] is not None:
                spans.append(float(bucket[key]))
    gpu_span = sum(spans) if spans and missing == 0 else None
    return values, violations, gpu_span


def layer_table(record):
    """@brief 1打鍵の記録を6層 (名前 -> msまたはNone) に分ける (負の値も丸めない)"""
    return _layer_metrics(record)[0]


def layer_violations(record):
    """@brief 層の検査に違反した名前の一覧を返す"""
    return _layer_metrics(record)[1]


def layer_gpu_span(record):
    """@brief GPU区間の参考値 (ms) を返す (欠測時はNone)"""
    return _layer_metrics(record)[2]


def _layer_value(values, name):
    """@brief 層名から値を取得する (L4の列はAKKCニューラル制御が無い場合にAKKCその他を使用する)"""
    value = values.get(name)
    if value is None and name == LAYER_NEURAL:
        return values.get(LAYER_OTHER)
    return value


def _layer_name_present(names, name):
    """@brief 層の集合に該当する層があるかを返す (L4の列はAKKCその他も含める)"""
    if name in names:
        return True
    return name == LAYER_NEURAL and LAYER_OTHER in names


def _fmt_signed(value, digits=1):
    """@brief 数値を表の文字列にする (負の値は0へ丸めないよう小数3桁で出す)"""
    if value is None:
        return "-"
    if value < 0:
        return f"{value:.3f}"
    return fmt(value, digits)


def layer_invalid_names(record):
    """@brief 「不正」と表示する層の名前の集合を返す"""
    values, violations, _ = _layer_metrics(record)
    invalid = {name for name, value in values.items() if value is not None and value < -LAYER_EPS}
    for violation in violations:
        if violation.endswith(":l3+llama>akkc"):
            invalid.add(LAYER_NEURAL if record.get("zenzai") != "off" else LAYER_OTHER)
        elif violation.endswith(":wait>llama"):
            invalid.add(LAYER_CPU)
        elif violation.endswith(":akkc>server"):
            invalid.add(LAYER_BODY)
    return invalid


def layer_growth(record, baseline):
    """@brief 基準 (中央値の打鍵) から最も時間が増えた層と、その増分 (ms) を返す"""
    now = layer_table(record)
    base = layer_table(baseline) if baseline else {}
    growth = {}
    for name, value in now.items():
        if value is None:
            continue
        base_value = base.get(name)
        growth[name] = value - (base_value if base_value is not None else 0.0)
    if not growth:
        return "-", 0.0
    key = max(growth, key=growth.get)
    return key, growth[key]


def _effective_bandwidth_eligible(record, stages, counters, offloaded_layers):
    """@brief 実効帯域の対象になる打鍵かを判定し、(推論回数, 経過時間ms) を返す"""
    inference_count = counters.get("zenzai_inference_count")
    if not inference_count or inference_count <= 0:
        return None
    ubatch_count = counters.get("llama_ubatch_count")
    if ubatch_count != inference_count:
        return None
    if record.get("device") != "CPU":
        if counters.get("llama_gpu_spans_missing") != 0:
            return None
        span = stages.get("llama_gpu_span_ms")
        if not span or span <= 0:
            return None
        if not offloaded_layers or any(entry["offloaded"] != entry["total"] for entry in offloaded_layers):
            return None
        cpu_splits = counters.get("llama_cpu_split_count")
        # 入力の層 (トークンの埋め込み) はubatchごとにCPUで1回動くため、ubatch数以下を許容する
        if cpu_splits is None or cpu_splits > ubatch_count:
            return None
        return inference_count, span
    compute = stages.get("llama_compute_ms")
    if not compute or compute <= 0:
        return None
    return inference_count, compute


def effective_bandwidth(record, gguf, offloaded_layers=None):
    """@brief 実効帯域の参考値 (GB/s) を返す (条件を満たさない打鍵はNone)"""
    if not gguf or gguf.get("architecture") in PARTIAL_READ_ARCHITECTURES:
        return None
    stages = record.get("stages") or {}
    counters = record.get("counters") or {}
    eligible = _effective_bandwidth_eligible(record, stages, counters, offloaded_layers)
    if eligible is None:
        return None
    inference_count, elapsed_ms = eligible
    total = gguf.get("total_bytes")
    if not total:
        return None
    weights = total if gguf.get("tied_output") else total - (gguf.get("token_embd_bytes") or 0)
    if weights <= 0:
        return None
    return weights * inference_count / (elapsed_ms / 1000.0) / 1e9


def background_ms(events, kind):
    """
    @brief 要求より前に終わった、要求の合間の処理の時間 (ms) を合計する

    要求と重なった時間は証跡に無いため、要求を待たせた時間の上限として扱う

    Args:
        events: 要求の応答の後に読んだ証跡 (出力順)
        kind: 要求の種類

    Returns:
        合計時間 (要求の行より後の処理は、その要求を待たせないため含めない)
    """
    before = itertools.takewhile(lambda e: e.get("type") != kind, events)
    return sum(e.get("total_ms") or 0.0 for e in before if e.get("type") in BACKGROUND_TYPES)


def valid_idle(record):
    """@brief 推論が走り、コンパイルもスタック取得も起きていない試行のみを統計対象にする"""
    return record.get("inference_count", 0) > 0 and not record.get("compiles") and not record.get("stack_trial")


def gpu_clock(record):
    """@brief 打鍵時のGPUクロック (NVMLの処理中標本、無い場合は試行後の値) と上限クロックを返す"""
    gpu = record.get("gpu") or {}
    during = gpu.get("clock_during_mhz")
    return (during[0] if during else gpu.get("clock_mhz")), gpu.get("upper_mhz")


def slow_factors(ctx, record, baseline):
    """
    @brief 遅い打鍵の要因の候補を、記録の事実のみから挙げる

    Args:
        ctx: 実行全体の状態
        record: 遅い打鍵の記録
        baseline: 同じセッションの中央値の打鍵

    Returns:
        要因の候補のリスト
    """
    factors = []
    bdf = (ctx.device_info.get(record["device"]) or {}).get("bdf")
    power = record.get("power")
    if power is None and bdf and ctx.power:
        power = ctx.power.window(record["t_start"] - 1.0, record["t_start"])
    if bdf and power and bdf in power and (power[bdf]["suspended_ms"] > 0 or "suspended" in power[bdf]["seen"]):
        factors.append("GPUの電源断からの復帰")
    clock, upper = gpu_clock(record)
    upper = upper or ctx.observed_max_clock.get(record["device"])
    if clock and upper and clock < upper / 2:
        factors.append("低クロック")
    if record.get("compiles"):
        factors.append("シェーダーのコンパイル")
    if record.get("majflt"):
        factors.append("モデルのページアウト")
    layer, growth = layer_growth(record, baseline)
    if layer == LAYER_COMM:
        # サーバは要求の合間の処理を終えてから次の要求を読むため、その待ち時間も通信・起床に入る
        # 実際に待った時間は証跡に無いため、可能性として挙げる
        factors.append("先読み等の完了待ちの可能性" if record.get("background_ms", 0.0) >= growth / 2 else "サーバの外")
    return factors


def slow_records(ctx):
    """@brief セッションごとのしきい値以上の打鍵と、各セッションの (中央値の打鍵, しきい値) の辞書を返す"""
    detailed = [r for s in ctx.sessions for r in s.records if "threads" in r and not r.get("stack_trial")]
    baselines = {}
    for name in dict.fromkeys(r["session"] for r in detailed):
        group = sorted((r for r in detailed if r["session"] == name), key=lambda r: r["rt_ms"])
        baselines[name] = (group[len(group) // 2], slow_threshold(group))
    slow = [r for r in detailed if r["rt_ms"] >= baselines[r["session"]][1]]
    slow.sort(key=lambda r: -r["rt_ms"])
    return slow, baselines


def compare_finals(reference, target):
    """@brief 同じ読みの先頭候補を比較し、異なる読みを (読み, 基準, 対象) のリストで返す"""
    return [(reading, text, target[reading]) for reading, text in reference.items()
            if reading in target and target[reading] != text]


def _session_kind(session):
    """@brief セッションの試験の種類を返す (kind属性が無い場合は記録から判定する)"""
    kind = getattr(session, "kind", None)
    if kind:
        return kind
    tests = {r.get("test") for r in getattr(session, "records", [])}
    if "fusion_check" in tests:
        return "fusion"
    if "startup" in tests:
        return "startup"
    if "idle" in tests:
        return "idle"
    if "commit" in tests:
        return "commit"
    return None


def _session_learning(session):
    learning = getattr(session, "learning", None)
    if learning is not None:
        return bool(learning)
    return any(r.get("test") == "commit" for r in getattr(session, "records", []))


def finals_of(ctx, model, device, variant=""):
    """@brief 同じモデル・デバイス・条件の学習OFFのstartup系セッションの先頭候補をまとめる"""
    merged = {}
    for s in ctx.sessions:
        if s.model_label != model or s.device != device or s.variant != variant:
            continue
        if _session_kind(s) not in ("startup", "fusion") or _session_learning(s):
            continue
        for reading, text in s.finals.items():
            merged.setdefault(reading, text)
    return merged


def pair_sessions(ctx):
    """@brief セッションを (デバイス, モデル) ごとにまとめる"""
    pairs = collections.OrderedDict()
    for s in ctx.sessions:
        pairs.setdefault((s.device, s.model_label), []).append(s)
    return pairs


def pair_verdict(ctx, device, model, sessions, slow, baselines):
    """
    @brief 診断のまとめの1行 (判定・続けて入力した時・止めた後・起動直後・不一致・要因) を作る

    Returns:
        表のセルのリスト
    """
    records = [r for s in sessions for r in s.records if r.get("phase") != "convert"]
    idle = [r for r in records if r.get("test") == "idle" and r.get("phase") == "first" and valid_idle(r)
            and "+" not in r["session"]]
    continuous = median([r["rt_ms"] for r in idle if r["gap"] == min(r2["gap"] for r2 in idle)]) if idle else None
    if continuous is None:
        continuous = median([r["rt_ms"] for r in records if r.get("test") == "startup" and r.get("stage") == 2])
    worst = None
    for gap in sorted({r["gap"] for r in idle}):
        value = median([r["rt_ms"] for r in idle if r["gap"] == gap])
        if worst is None or value > worst[1]:
            worst = (gap, value)
    startup = [r["rt_ms"] for r in records if r.get("test") == "startup"]
    tags = []
    if any(s.abnormal() for s in sessions):
        tags.append("異常終了")
    if any(s.crash_record or any("Switched" in line for line in s.analysis["problems"]) for s in sessions):
        tags.append("CPUへ切替")
    if worst and continuous and worst[1] >= max(SLOW_FACTOR * continuous, continuous + SLOW_MIN_MS):
        tags.append("遅れあり")
    mismatch = ctx.mismatches.get((model, device))
    if mismatch and mismatch["count"]:
        tags.append("結果の不一致")
    if not tags and any(s.problems for s in sessions):
        tags.append("問題あり")
    factors = collections.Counter(f for r in slow if r["device"] == device and r["model"] == model
                                  for f in slow_factors(ctx, r, baselines[r["session"]][0]))
    mismatch_text = "-"
    if mismatch:
        mismatch_text = f"{mismatch['count']}/{mismatch['total']}"
        if mismatch.get("fusion_off") is not None:
            mismatch_text += f" (融合OFFで{mismatch['fusion_off']})"
    return [gpu_label(device, ctx.device_info.get(device)) + f" / {model}", "・".join(tags) or "正常",
            fmt(continuous), f"{fmt(worst[1])} ({worst[0]:g}s)" if worst else "-",
            fmt(max(startup) if startup else None), mismatch_text,
            ", ".join(f"{k}×{n}" for k, n in factors.most_common()) or "-"]


def gpu_state_text(record):
    """@brief GPUの状態を1行の文字列にまとめる"""
    gpu = record.get("gpu") or {}
    parts = []
    if gpu.get("runtime_status") == "suspended":
        parts.append("試行後も電源断")
    if gpu.get("pstate"):
        parts.append(gpu["pstate"])
    if gpu.get("clock_mhz") is not None:
        parts.append(f"試行後{gpu['clock_mhz']:g}MHz" + (f" (上限{gpu['upper_mhz']:g})" if gpu.get("upper_mhz") else ""))
    if gpu.get("clock_before_mhz") is not None:
        parts.append(f"直前{gpu['clock_before_mhz']}MHz")
    if gpu.get("clock_during_mhz"):
        parts.append(f"処理中{gpu['clock_during_mhz'][0]}-{gpu['clock_during_mhz'][1]}MHz")
    if gpu.get("clock_error"):
        parts.append(f"クロックの履歴なし ({gpu['clock_error']})")
    if gpu.get("busy_percent") is not None:
        parts.append(f"使用率{gpu['busy_percent']}%")
    for bdf, power in (record.get("power") or {}).items():
        if "suspended" in power["seen"] or power["suspended_ms"] > 0:
            states = "/".join(power.get("power_states") or []) or "D状態不明"
            parts.append(f"{bdf[-7:]}: ランタイム停止 {power['suspended_ms']}ms ({states}、直前 {power['before']})")
    return " ".join(parts)


def counter_sum(records, key):
    """@brief 打鍵の証跡のカウンタの合計"""
    return sum(r.get("counters", {}).get(key, 0) or 0 for r in records)


def stage_sum(records, key):
    """@brief 打鍵の証跡にある指定段階の合計時間 (ms)"""
    return sum(r.get("stages", {}).get(key, 0.0) or 0.0 for r in records)


def stage_total_or_none(record, key):
    """@brief 打鍵の記録の本変換とaux_、候補取得と入力の段階を合計する (ms、欠測時はNone)"""
    total = 0.0
    found = False
    for bucket in ("stages", "input_stages"):
        stages = record.get(bucket) or {}
        for name in (key, "aux_" + key):
            if name in stages and stages[name] is not None:
                found = True
                total += float(stages[name] or 0.0)
    return total if found else None


def _l2_stage_value(record, key):
    """@brief L2の1段階の排他的な値と重複の有無 ((msまたはNone, 重複あり)) を返す"""
    if key == "main_conversion_ms":
        total = 0.0
        found = False
        for bucket_name in ("stages", "input_stages"):
            bucket = record.get(bucket_name) or {}
            if bucket.get(key) is None or bucket.get("akkc_call_ms") is None:
                continue
            found = True
            total += float(bucket[key]) - float(bucket["akkc_call_ms"])
        return (total if found else None), False
    if key in ("typo_correction_ms", "commit_settle_ms"):
        total = 0.0
        found = False
        overlap = False
        other = "commit_settle_ms" if key == "typo_correction_ms" else "typo_correction_ms"
        for bucket_name in ("stages", "input_stages"):
            bucket = record.get(bucket_name) or {}
            if bucket.get(key) is None:
                continue
            val = float(bucket[key])
            other_val = bucket.get(other)
            has_other = other_val is not None and float(other_val) > 0.0
            aux = float(bucket.get("aux_akkc_call_ms") or 0.0)
            found = True
            if has_other:
                if val > 0.0:
                    overlap = True
                total += val
            else:
                total += val - aux
        return (total if found else None), overlap
    return stage_total_or_none(record, key), False


def _llama_cpu_phase_value(record, phase):
    """@brief 1打鍵の記録からllama.cppの段階のCPU側時間 (待機を除外、ms) を返す (待機欠測時はNone)"""
    total = 0.0
    found = False
    for stages_key, counters_key in (("stages", "counters"), ("input_stages", "input_counters")):
        stages = record.get(stages_key) or {}
        counters = record.get(counters_key) or {}
        for prefix in ("", "aux_"):
            phase_key = prefix + "llama_" + phase + "_ms"
            if phase_key not in stages or stages[phase_key] is None:
                continue
            wait_key = prefix + "llama_wait_" + phase + "_ms"
            measured = counters.get(prefix + "llama_wait_measured", 1)
            if wait_key not in stages or stages[wait_key] is None or measured == 0:
                return None
            found = True
            total += float(stages[phase_key]) - float(stages[wait_key])
    return total if found else None


def _record_clock_during(record):
    """@brief 打鍵中のGPUクロックの (最小MHz, 最大MHz) を返す (AMD/Intelを優先し、無い場合はNVMLを使用する)"""
    low = record.get("gpu_clock_during_min_mhz")
    high = record.get("gpu_clock_during_max_mhz")
    if low is not None and high is not None:
        return low, high
    during = (record.get("gpu") or {}).get("clock_during_mhz")
    if isinstance(during, (list, tuple)) and len(during) == 2 and during[0] is not None and during[1] is not None:
        return during[0], during[1]
    return low, high


def _is_baseline_session(session):
    """@brief 比較用の変種でない本来の構成のセッションかを返す"""
    if getattr(session, "variant", ""):
        return False
    if "+" in getattr(session, "name", ""):
        return False
    env = getattr(session, "env", None) or {}
    if any(env.get(key) for key in ("GGML_VK_DISABLE_FUSION", "GGML_VK_PERF_LOGGER", "GGML_VK_KEEPALIVE")):
        return False
    return True


# ---------------------------------------------------------------- レポート

def report_summary(ctx, lines):
    """@brief 診断のまとめの表を追加する"""
    slow, baselines = slow_records(ctx)
    lines += ["## 診断のまとめ", "",
              "「続けて入力」は60ms間隔の打鍵、「止めた後」は止めた時間ごとの1打鍵目の中央値のうち最も遅いものです (往復の時間)。  ",
              "「要因の候補」は、遅い打鍵 (同じセッションの中央値の3倍かつ20ms以上) ごとに記録から挙げた候補の件数です。  ", "",
              "| 構成 | 判定 | 続けて入力 [ms] | 止めた後 [ms] | 起動直後の最大 [ms] | 結果の不一致 | 要因の候補 |",
              "|:---|:---|---:|---:|---:|---:|:---|"]
    for (device, model), sessions in pair_sessions(ctx).items():
        lines.append("| " + " | ".join(pair_verdict(ctx, device, model, sessions, slow, baselines)) + " |")
    if ctx.probe_details.get("fallback"):
        lines.append("")
        lines.append("- 起動時のGPUの確認 (隔離プローブ) に失敗したため、サーバはGPUを外してCPUのみを使用しています。  ")
    lines.append("")


def report_devices(ctx, state, lines):
    """@brief デバイスの対応表とCPUの情報を追加する"""
    lines += ["## デバイス", "",
              "| デバイス | 種類 | PCI | ベンダー:デバイス | ドライバ | 画面 | 状態の読み取り | 対応できない理由 |",
              "|:---|:---|:---|:---|:---|:---|:---|:---|"]
    pci = {d["bdf"]: d for d in state["pci"]}
    for device, info in ctx.device_info.items():
        d = pci.get(info["bdf"] or "", {})
        reader = "-"
        if info["bdf"]:
            reader = "NVML" if info["vendor"] == "0x10de" and ctx.nvml else \
                "nvidia-smi" if info["vendor"] == "0x10de" else "sysfs"
        lines.append(f"| {device} | {info['kind'] or '不明'} ({info['name']}) | {info['bdf'] or '-'} | "
                     f"{d.get('vendor', '-')}:{d.get('device', '-')} | {info['driver'] or '-'} | "
                     f"{','.join(state['outputs'].get(info['bdf'] or '', [])) or '-'} | {reader} | {info['reason'] or '-'} |")
    if not ctx.device_info:
        lines.append("| (GPU / iGPU は使用できません) | | | | | | | |")
    lines.append("")
    if ctx.vulkaninfo_error:
        lines.append(f"- vulkaninfo : {ctx.vulkaninfo_error} (サーバのログとベンダーから対応させました)  ")
    cpu = state["cpu"]
    backends = list(dict.fromkeys(b for s in ctx.sessions for b in s.analysis["backends"]))
    lines.append(f"- CPU : 命令セット {' '.join(cpu['isa_flags']) or '不明'}、ガバナー {cpu['governor'] or '不明'}、"
                 f"EPP {cpu['epp'] or '-'}、ドライバ {cpu['scaling_driver'] or '-'}、"
                 f"使用できるCPU {cpu['usable_cpus']}/{cpu['logical_cpus']}  ")
    lines.append(f"- 読み込んだバックエンド : {', '.join(backends) or '不明'}  ")
    lines.append(f"- 実行したシェルの環境変数 : {'; '.join(state['parent_env']) or '無し'}  ")
    lines.append(f"- 診断で指定した環境変数 : {', '.join(f'{k}={v}' for k, v in SESSION_ENV.items())} (全て)、"
                 f"{', '.join(CONTROLLED_ENV)} は親の値を引き継がずにセッションごとに指定  ")
    lines.append("")


def report_power(state, lines):
    """@brief 電源と表示の状態を追加する"""
    lines += ["## 電源と表示の状態", ""]
    lines.append(f"- NVIDIA のパラメータ : {'; '.join(state['nvidia_params']) or '無し'}  ")
    lines.append(f"- modprobe の指定 : {'; '.join(state['modprobe']) or '無し'}  ")
    for gpu, text in state["nvidia_gpu_power"].items():
        lines.append(f"- /proc/driver/nvidia/gpus/{gpu}/power : {' / '.join(text.splitlines())}  ")
    lines.append(f"- セッション : {state['session'].get('XDG_SESSION_TYPE')} / {state['session'].get('XDG_CURRENT_DESKTOP')}  ")
    lines.append(f"- 利用者の env : {'; '.join(state['user']['env']) or '無し'}  ")
    lines.append(f"- 利用者の config.json : {json.dumps(state['user']['config'], ensure_ascii=False)}  ")
    lines.append("")
    lines.append("| PCI | ベンダー | ドライバ | boot_vga | 画面 | power/control | runtime_status | d3cold_allowed | 電力・温度 |")
    lines.append("|:---|:---|:---|:---|:---|:---|:---|:---|:---|")
    for d in state["pci"]:
        hwmon = d.get("hwmon") or {}
        lines.append(f"| {d['bdf']} | {d['vendor']}:{d['device']} | {d['driver'] or '-'} | {d['boot_vga']} | "
                     f"{','.join(state['outputs'].get(d['bdf'], [])) or '-'} | {d['power_control']} | "
                     f"{d['runtime_status']} | {d['d3cold_allowed']} | "
                     f"{' '.join(f'{v}{u}' for v, u in ((hwmon.get('power_w'), 'W'), (hwmon.get('temp_c'), '℃')) if v is not None) or '-'} |")
    lines.append("")
    if state["nvidia_smi"]:
        lines += ["```", state["nvidia_smi"].strip(), "```", ""]
    caches = [f"{path}: {info['files']}件 {info['bytes'] // 1024}KiB" + (f" ({info['newest']})" if info["newest"] else "")
              for path, info in state["caches"].items() if info]
    lines.append(f"- シェーダーのキャッシュ : {'; '.join(caches) or '無し'}  ")
    lines.append("")


def _short_idle_groups(records):
    """@brief デバイスとモデルごとに、最も短い間隔のidleの1打鍵目 (有効な試行) をまとめる"""
    idle = [r for r in records if r.get("test") == "idle" and r.get("phase") == "first"
            and valid_idle(r) and "+" not in r["session"]]
    groups = collections.OrderedDict()
    for r in idle:
        groups.setdefault((r["device"], r["model"]), {}).setdefault(r["gap"], []).append(r)
    result = collections.OrderedDict()
    for key, by_gap in groups.items():
        short = min(by_gap)
        result[key] = (short, by_gap[short], by_gap)
    return result


def _median_layer(group, name):
    values = [_layer_value(layer_table(r), name) for r in group]
    values = [v for v in values if v is not None]
    return median(values) if values else None


def _median_stage(records, key):
    values = [stage_total_or_none(r, key) for r in records]
    values = [v for v in values if v is not None]
    return median(values) if values else None


def _median_l2_stage(records, key):
    values = []
    overlap = False
    for r in records:
        value, has_overlap = _l2_stage_value(r, key)
        if has_overlap:
            overlap = True
        if value is not None:
            values.append(value)
    return (median(values) if values else None), overlap


def _stage_cell(group, key):
    """@brief 補助の表の1セル (段階の中央値、欠測は "-") を返す"""
    value = _median_stage(group, key)
    return fmt(value) if value is not None else "-"


def _l2_stage_cell(group, key):
    """@brief L2内訳表の1セル (AKKCの外の段階の中央値、欠測は "-"、重複ありは注記付き) を返す"""
    value, overlap = _median_l2_stage(group, key)
    if value is None:
        return "-"
    text = _fmt_signed(value)
    return f"{text} (参考・重複あり)" if overlap else text


def _l5_stage_cell(group, phase):
    """@brief L5内訳表の1セル (待機を除いた段階の中央値、欠測は "-") を返す"""
    values = [_llama_cpu_phase_value(r, phase) for r in group]
    values = [v for v in values if v is not None]
    return _fmt_signed(median(values)) if values else "-"


def _layer_groups(records):
    """@brief 層の表の行 (セッションと試験の種類) ごとに記録をまとめる"""
    groups = collections.OrderedDict()
    for r in records:
        if r.get("phase") == "convert":
            if r.get("test") in ("contention", "warmup") or "+" in r["session"]:
                continue
            groups.setdefault((r["session"], "通常変換"), []).append(r)
        elif (r.get("test") == "idle" and r.get("phase") == "first" and valid_idle(r)
              and "+" not in r["session"]):
            groups.setdefault((r["session"], f"止めた後{r['gap']:g}s"), []).append(r)
    return groups


def _layer_row(group, name):
    if any(_layer_name_present(layer_invalid_names(r), name) for r in group):
        return "不正"
    values = [_layer_value(layer_table(r), name) for r in group]
    values = [v for v in values if v is not None]
    if not values:
        return "-"
    return _fmt_signed(median(values))


def _format_layer_evidence(values, layer_names, unit=""):
    """@brief 検査違反の根拠に表示する層の値 (小数3桁) を組み立てる"""
    parts = []
    for name in layer_names:
        actual_name = name
        value = values.get(name)
        if value is None and name == LAYER_NEURAL and values.get(LAYER_OTHER) is not None:
            actual_name = LAYER_OTHER
            value = values.get(LAYER_OTHER)
        if value is not None:
            parts.append(f"{actual_name}={value:.3f}{unit}")
    return ", ".join(parts)


def _format_layer_violations(records, layer_names):
    """@brief 層の検査違反の一覧行を返す (違反が無い場合は空リスト)"""
    invalid = [r for r in records if layer_violations(r) or layer_invalid_names(r)]
    if not invalid:
        return []
    parts = []
    for r in invalid[:20]:
        evidence = _format_layer_evidence(layer_table(r), layer_names)
        violations = layer_violations(r)
        reason = ",".join(violations) or ("負の層 " + ",".join(sorted(layer_invalid_names(r))))
        parts.append(f"{r.get('session', '?')} {reason} (根拠: {evidence})")
    return ["- 検査の違反 : " + "; ".join(parts) + "  ", ""]


def report_layers(ctx, records, lines):
    """@brief 6層の表・補助の内訳・実効帯域の参考値を追加する"""
    groups = _layer_groups(records)
    if not groups:
        return
    lines += ["## 層ごとの時間[ms]", "",
              "1打鍵を6つの層に分けた中央値です。負の値は丸めず、検査に違反した層は「不正」と表示します。  ",
              "「通信・起床」には、Nagamochiの先読み等 (要求の合間に行う処理) の完了を待った時間を含みます。  ",
              "「AKKCニューラル制御」には、ニューラル変換がOFFの場合の「AKKCその他」を含みます。  ",
              "「-」は計測できなかったことを表し、0とは異なります。  ",
              "「GPU区間」はGPUのタイムスタンプによる参考値で、他の層と重なるため合計には含めません。  ", "",
              "| 構成 | 試験 | 件数 | 往復 | " + " | ".join(LAYER_NAMES) + " | GPU区間 (参考) |",
              "|:---|:---|---:|---:|" + "---:|" * len(LAYER_NAMES) + "---:|"]
    for (session, label), group in groups.items():
        cells = [_layer_row(group, name) for name in LAYER_NAMES]
        rt = median([r["rt_ms"] for r in group if r.get("rt_ms") is not None])
        spans = [layer_gpu_span(r) for r in group]
        spans = [v for v in spans if v is not None]
        span_text = fmt(median(spans)) if spans else "-"
        lines.append(f"| {session} | {label} | {len(group)} | {fmt(rt)} | " + " | ".join(cells) + f" | {span_text} |")
    lines.append("")
    lines += _format_layer_violations([r for group in groups.values() for r in group], LAYER_NAMES)

    l5_cols = [(p, p) for p in LLAMA_PHASES] + [
        ("CPU split", "stage:llama_cpu_split_ms"),
        ("メモリ操作", "stage:llama_memory_op_ms"),
        ("その他", "other"),
    ]
    lines.append("### 内訳: llama.cppのCPU側 (L5)")
    lines.append("")
    lines.append("各段階と「その他」は、待機が測れている場合に待機時間を除いたCPU側の時間です (待機が欠測の場合は「-」)。  ")
    lines.append("「CPU split」はcomputeの一部 (内数) です。  ")
    lines.append("")
    lines.append("| 構成 | 試験 | " + " | ".join(c[0] for c in l5_cols) + " |")
    lines.append("|:---|:---|" + "---:|" * len(l5_cols))
    for (session, label), group in groups.items():
        cells = [_stage_cell(group, k[len("stage:"):]) if k.startswith("stage:") else _l5_stage_cell(group, k)
                 for _, k in l5_cols]
        lines.append(f"| {session} | {label} | " + " | ".join(cells) + " |")
    lines.append("")

    l6_cols = [("待機 " + p, "llama_wait_" + p + "_ms") for p in LLAMA_PHASES] + [("待機その他", "llama_wait_other_ms")]
    lines.append("### 内訳: 計測済みのホスト待機 (L6)")
    lines.append("")
    lines.append("| 構成 | 試験 | " + " | ".join(c[0] for c in l6_cols) + " |")
    lines.append("|:---|:---|" + "---:|" * len(l6_cols))
    for (session, label), group in groups.items():
        cells = [_stage_cell(group, k) for _, k in l6_cols]
        lines.append(f"| {session} | {label} | " + " | ".join(cells) + " |")
    lines.append("")

    l4_cols = [("モデル取得", "akkc_model_load_ms"), ("草稿", "zenzai_draft_ms"), ("語彙走査", "zenzai_vocab_scan_ms"),
               ("トークン化", "akkc_tokenize_ms"), ("組み立て", "akkc_rich_assemble_ms"),
               ("チェックポイント", "akkc_checkpoint_ms"), ("ニューラル予測", "akkc_neural_prediction_ms"),
               ("訂正履歴の選択 (参考)", "akkc_nagamochi_terms_ms"),
               ("探索全体 (参考)", "akkc_zenzai_search_ms"), ("制約の作成", "akkc_constraint_ms"),
               ("ラティスの準備", "akkc_lattice_prepare_ms"), ("候補の作成", "akkc_candidate_build_ms"),
               ("評価全体 (参考)", "akkc_evaluation_ms")]
    lines.append("### 内訳: AKKCニューラル制御 / AKKCその他 (L4)")
    lines.append("")
    lines.append("チェックポイント・ニューラル予測・訂正履歴の選択 (語の照合と状態の復元) はllama.cppの時間を含む参考値です。  ")
    lines.append("探索全体は草稿・制約の作成・ラティスの準備・候補の作成・評価全体を含み、評価全体もllama.cppの時間を含みます。  ")
    lines.append("")
    lines.append("| 構成 | 試験 | " + " | ".join(c[0] for c in l4_cols) + " |")
    lines.append("|:---|:---|" + "---:|" * len(l4_cols))
    for (session, label), group in groups.items():
        cells = [_stage_cell(group, k) for _, k in l4_cols]
        lines.append(f"| {session} | {label} | " + " | ".join(cells) + " |")
    lines.append("")

    l2_cols = [("本体の変換 (AKKCの外)", "main_conversion_ms"),
               ("誤字訂正 (AKKCの外)", "typo_correction_ms"),
               ("学習の注釈", "learning_annotation_ms"),
               ("特殊な候補", "special_candidates_ms"),
               ("完全一致", "exact_match_ms"),
               ("確定の反映 (AKKCの外)", "commit_settle_ms"),
               ("辞書の再読込", "user_dictionary_reload_ms")]
    lines.append("### 内訳: 本体 (L2)")
    lines.append("")
    lines.append("| 構成 | 試験 | " + " | ".join(c[0] for c in l2_cols) + " |")
    lines.append("|:---|:---|" + "---:|" * len(l2_cols))
    for (session, label), group in groups.items():
        cells = [_l2_stage_cell(group, k) for _, k in l2_cols]
        lines.append(f"| {session} | {label} | " + " | ".join(cells) + " |")
    lines.append("")

    session_by_name = {s.name: s for s in ctx.sessions}
    bw_rows = collections.OrderedDict()
    bw_tokens = collections.OrderedDict()
    for (session, label), group in groups.items():
        s = session_by_name.get(session)
        if not s or not _is_baseline_session(s):
            continue
        gguf = ctx.gguf.get(s.model_label)
        offloaded = (s.analysis or {}).get("offloaded_layers") or []
        for r in group:
            if r.get("test") in ("contention", "warmup", "fusion_check"):
                continue
            value = effective_bandwidth(r, gguf, offloaded)
            if value is not None:
                key = (s.device, s.model_label)
                bw_rows.setdefault(key, []).append(value)
                counters = r.get("counters") or {}
                fed = counters.get("zenzai_fed_tokens")
                ubatches = counters.get("llama_ubatch_count")
                if fed is not None and ubatches and ubatches > 0:
                    bw_tokens.setdefault(key, []).append(fed / ubatches)
    lines += ["### 実効帯域 (参考値)", "",
              "条件を満たす打鍵のみの参考値です (GPU区間は転送の待ちを含み得ます)。  ",
              "zenz-v3.5は1回の推論で重みの一部のみを読むため、対象外です。  ", "",
              "| 構成 | 打鍵 | 1 ubatchあたりのトークン数 | 中央値[GB/s] | 最小[GB/s] | 最大[GB/s] |",
              "|:---|---:|---:|---:|---:|---:|"]
    for (device, model), values in bw_rows.items():
        tokens_text = fmt(median(bw_tokens.get((device, model), [])))
        lines.append(f"| {device} / {model} | {len(values)} | {tokens_text} | "
                     f"{fmt(median(values))} | {fmt(min(values))} | {fmt(max(values))} |")
    if not bw_rows:
        lines.append("| (条件を満たす打鍵はありませんでした) | | | | | |")
    lines.append("")


def report_hints(ctx, records, lines):
    """@brief レポートの先頭に最適化の手掛かりを追加する"""
    groups = _short_idle_groups(records)
    if not groups:
        return
    lines += ["## 最適化の手掛かり", "",
              "モデルとデバイスごとに、通常の打鍵の中央値から見た候補です (しきい値は初期値です)。  ", ""]
    contention = [r for r in records if r.get("test") == "contention" and r.get("phase") == "first"]
    for (device, model), (short, group, by_gap) in groups.items():
        layer_medians = {name: _median_layer(group, name) for name in LAYER_NAMES}
        rt = median([r["rt_ms"] for r in group])
        lines.append(f"### {gpu_label(device, ctx.device_info.get(device))} / {model}")
        lines.append("")
        candidates = [(name, value) for name, value in layer_medians.items() if value is not None]
        if candidates and rt:
            top_name, top_value = max(candidates, key=lambda item: item[1])
            if top_name == LAYER_NEURAL and all(layer_table(r).get(LAYER_NEURAL) is None for r in group):
                top_name = LAYER_OTHER
            lines.append(f"- 最も長い層 : {top_name} {fmt(top_value)}ms ({top_value * 100 / rt:.0f}%)")
        l6 = layer_medians.get(LAYER_WAIT)
        l5 = layer_medians.get(LAYER_CPU)
        l2 = layer_medians.get(LAYER_BODY)
        l3 = layer_medians.get(LAYER_AKKC)
        clocks_min = []
        clocks_max = []
        for r in group:
            c_min, c_max = _record_clock_during(r)
            if c_min is not None:
                clocks_min.append(c_min)
            if c_max is not None:
                clocks_max.append(c_max)
        clock_min = median(clocks_min) if clocks_min else None
        clock_max = median(clocks_max) if clocks_max else None
        gap_text = ", ".join(f"{gap:g}s={fmt(median([r['rt_ms'] for r in items]))}ms"
                             for gap, items in sorted(by_gap.items()))
        long_slow = any(gap != short and median([r["rt_ms"] for r in items]) >= 2 * rt
                        for gap, items in by_gap.items()) if rt else False
        rule3 = False
        if l6 is not None and rt and l6 >= rt * 0.5:
            low_clock = clock_min is not None and clock_max and clock_min < clock_max / 2
            if low_clock or long_slow:
                lines.append(f"- 起床・低クロック (計測済みのホスト待機{l6 * 100 / rt:.0f}%) : "
                             f"推論中のクロック{fmt(clock_min, 0)}-{fmt(clock_max, 0)}MHz、間隔ごとの1打鍵目{gap_text}")
            else:
                span_values = [layer_gpu_span(r) for r in group]
                span_values = [v for v in span_values if v is not None]
                lines.append(f"- GPUの実行または待ち (計測済みのホスト待機{l6 * 100 / rt:.0f}%) : "
                             f"GPU区間{fmt(median(span_values)) if span_values else '-'}ms、"
                             "実効帯域と演算の内訳は層の表を参照")
        if device != "CPU" and l5 is not None and rt and l5 >= rt * 0.3:
            rule3 = True
            split_ms = _median_stage(group, "llama_cpu_split_ms")
            builds = median([r.get("counters", {}).get("llama_graph_build_count", 0) or 0 for r in group])
            reuses = median([r.get("counters", {}).get("llama_graph_reuse_count", 0) or 0 for r in group])
            splits = median([r.get("counters", {}).get("llama_split_count", 0) or 0 for r in group])
            cpu_splits = median([r.get("counters", {}).get("llama_cpu_split_count", 0) or 0 for r in group])
            lines.append(f"- llama.cppのCPU側 (llama.cppのCPU側{l5 * 100 / rt:.0f}%) : "
                         f"CPU split {fmt(split_ms)}ms、graph_build {fmt(builds, 0)}回、reuse {fmt(reuses, 0)}回、"
                         f"split {fmt(splits, 0)}回、CPU splitの回数{fmt(cpu_splits, 0)}回 (内訳は補助表を参照)")
        if rt and ((l2 is not None and l2 >= rt * 0.3) or (l3 is not None and l3 >= rt * 0.3)):
            if l3 is not None and (l2 is None or l3 > l2):
                layer_name, share = LAYER_AKKC, l3
                stage_stats = [(label, _median_stage(group, key), False) for key, label in [
                    ("akkc_dicdata_update_ms", "辞書の更新"), ("akkc_lattice_ms", "格子"),
                    ("akkc_process_result_ms", "後処理")]]
            else:
                layer_name, share = LAYER_BODY, l2 or 0.0
                stage_stats = [(label, *_median_l2_stage(group, key)) for key, label in [
                    ("main_conversion_ms", "本体の変換 (AKKCの外)"),
                    ("typo_correction_ms", "誤字訂正 (AKKCの外)"),
                    ("learning_annotation_ms", "学習の注釈"),
                    ("special_candidates_ms", "特殊な候補"),
                    ("exact_match_ms", "完全一致"),
                    ("commit_settle_ms", "確定の反映 (AKKCの外)"),
                    ("user_dictionary_reload_ms", "辞書の再読込")]]
            best_label, best_value, best_overlap = max(
                stage_stats, key=lambda item: item[1] if item[1] is not None else float("-inf"))
            best_text = f"{best_value:.3f}ms" if best_value is not None else "-ms"
            if best_overlap:
                best_text += " (参考・重複あり)"
            lines.append(f"- 本体・辞書・格子・後処理 ({layer_name} {share * 100 / rt:.0f}%) : "
                         f"最大の段階{best_label} {best_text}")
        ratios = []
        for gap, idle_items in by_gap.items():
            c_group = [r for r in contention if r.get("device") == device and r.get("model") == model
                       and r.get("gap") == gap]
            if not c_group:
                continue
            c_med = median([r["rt_ms"] for r in c_group])
            i_med = median([r["rt_ms"] for r in idle_items])
            if c_med is not None and i_med:
                ratios.append((c_med / i_med, gap, c_group))
        if ratios:
            best_ratio = max(ratios, key=lambda item: item[0])
            if best_ratio[0] >= 2.0:
                c_group = best_ratio[2]
                cpu_ratio = median([r["sched_run_ms"] / r["server_ms"] for r in c_group
                                    if r.get("sched_run_ms") is not None and r.get("server_ms")])
                lines.append(f"- CPU競合 (間隔{best_ratio[1]:g}sでidleの{best_ratio[0]:.1f}倍) : "
                             f"sched_run_ms / server_ms = {fmt(cpu_ratio, 2)}")
        wait_values = [r.get("sched_wait_ms") for r in group if r.get("sched_wait_ms") is not None]
        server_med = median([r["server_ms"] for r in group if r.get("server_ms") is not None])
        if wait_values:
            wait_med = median(wait_values)
            if wait_med >= 2.0 or (server_med and wait_med >= server_med * 0.2):
                pct = f" ({wait_med * 100 / server_med:.0f}%)" if server_med else ""
                lines.append(f"- 実行待ち : sched_wait_msの中央値{fmt(wait_med)}ms{pct}")
        offloaded = []
        for s in ctx.sessions:
            if s.model_label == model and s.device == device:
                for entry in (s.analysis or {}).get("offloaded_layers", []):
                    if (entry["offloaded"], entry["total"]) not in offloaded:
                        offloaded.append((entry["offloaded"], entry["total"]))
        # CPUのデバイスは全ての層がCPUに残るため、層の残りとCPU splitの手掛かりはGPUのみで出す
        partial = [entry for entry in offloaded if entry[0] < entry[1]] if device != "CPU" else []
        if partial:
            lines.append("- 一部の層がCPUに残っている : " +
                         ", ".join(f"offloaded {n}/{m} layers" for n, m in partial))
        if device != "CPU" and not rule3 and not partial and rt:
            cpu_splits = sum(r.get("counters", {}).get("llama_cpu_split_count", 0) or 0 for r in group)
            split_ms = _median_stage(group, "llama_cpu_split_ms")
            # 1打鍵ごとに数回出る小さなCPU splitは手掛かりにしない (しきい値は初期値)
            if cpu_splits and split_ms is not None and split_ms >= rt * 0.1:
                lines.append(f"- CPUで実行したsplitあり : {cpu_splits}回、"
                             f"llama_cpu_split_ms {fmt(split_ms)}ms")
        typo_cuts = sum(r.get("counters", {}).get("typo_budget_cut_count", 0) or 0 for r in group)
        deadline_cuts = sum(r.get("counters", {}).get("zenzai_deadline_expired_count", 0) or 0 for r in group)
        if typo_cuts or deadline_cuts:
            lines.append(f"- 予算による打ち切り : 誤字訂正{typo_cuts}回、Zenzaiの期限{deadline_cuts}回")
        bad = [r for r in group if layer_invalid_names(r) or layer_violations(r)]
        if bad:
            evidence = "; ".join(f"{r['session']}: {','.join(layer_violations(r)) or '負の層 ' + ','.join(sorted(layer_invalid_names(r)))}"
                                 for r in bad[:5])
            lines.append(f"- 計測の帰属の誤り : {evidence} (根拠: "
                         f"{_format_layer_evidence(layer_table(bad[0]), LAYER_NAMES, unit='ms')})")
        lines.append("")


def report_idle(ctx, records, lines):
    """@brief 止めた後の1打鍵目の結果を追加する"""
    idle = [r for r in records if r.get("test") == "idle" and r.get("phase") == "first"]
    if not idle:
        return
    gaps = sorted({r["gap"] for r in idle})
    columns = list(dict.fromkeys(r["session"] for r in idle))
    lines += ["## 止めた後の1打鍵目", "",
              "各セルは、止めた後の1打鍵目の往復時間 (input_char + get_candidates) の中央値 / 最大値 [ms] と、有効な試行の数です。  ",
              "推論が走らなかった試行とコンパイルが起きた試行は除いています (括弧内に除いた数)。  ",
              "「※」の構成はコンパイルの統計を出せない GPU のため、コンパイルが起きた試行を除けていません。  ", ""]
    unknown = {s.name for s in ctx.sessions if s.stats_supported is False}
    lines.append("| 止めた時間 [s] | " + " | ".join(c + (" ※" if c in unknown else "") for c in columns) + " |")
    lines.append("|---:|" + "---:|" * len(columns))
    for gap in gaps:
        cells = []
        for column in columns:
            group = [r for r in idle if r["gap"] == gap and r["session"] == column and not r["stack_trial"]]
            good = [r for r in group if valid_idle(r)]
            values = [r["rt_ms"] for r in good]
            text = f"{fmt(median(values))} / {fmt(max(values) if values else None)} (n={len(good)}"
            if len(group) != len(good):
                text += f", 除外{len(group) - len(good)}"
            cells.append(text + ")")
        lines.append(f"| {gap:g} | " + " | ".join(cells) + " |")
    lines += ["", "### 層ごとの中央値 [ms] (止めた後の1打鍵目)", "",
              "「GPUの状態」は、測った打鍵とその後の2打鍵の後に照会した値です (遅れた瞬間の値ではありません)。  ",
              "「直前」「処理中」のクロックは、NVML の標本の履歴から求めた値です。  ", "",
              "| 構成 | 止めた時間 [s] | 実際に止めた時間 [s] | 往復 | サーバ内 | 候補生成 | 推論 | 推論回数 | "
              "読ませたトークン | GPU実行 | CPU平均 [MHz] | GPUの状態 (最後の試行) |",
              "|:---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|:---|"]
    for column in columns:
        for gap in gaps:
            good = [r for r in idle if r["gap"] == gap and r["session"] == column and valid_idle(r)]
            if not good:
                continue
            gpu_exec = [r["gpu_exec_us"] / 1000 for r in good if r.get("gpu_exec_us") is not None]
            lines.append(
                f"| {column} | {gap:g} | {fmt(median([r['idle_actual_s'] for r in good if 'idle_actual_s' in r]), 2)} | "
                f"{fmt(median([r['rt_ms'] for r in good]))} | "
                f"{fmt(median([r['server_ms'] for r in good if r['server_ms'] is not None]))} | "
                f"{fmt(median([r['candidate_ms'] for r in good if r['candidate_ms'] is not None]))} | "
                f"{fmt(median([r['inference_ms'] for r in good]))} | "
                f"{fmt(median([r['inference_count'] for r in good]), 0)} | "
                f"{fmt(median([r['fed_tokens'] for r in good if r['fed_tokens'] is not None]), 0)} | "
                f"{fmt(median(gpu_exec))} | {fmt(median([r['cpu_mhz'] for r in good if r['cpu_mhz']]), 0)} | "
                f"{gpu_state_text(good[-1])} |")
    lines.append("")


def report_startup(ctx, records, lines):
    """@brief 起動直後の結果を追加する"""
    startup = [r for r in records if r.get("test") == "startup" and r.get("phase") != "convert"]
    if not startup:
        return
    lines += ["## 起動直後 (設定の適用とサーバ内のウォームアップの後の打鍵)", "",
              "1周目 = 新しいサーバ (GPU はシェーダーのキャッシュが空)、2周目 = 同じサーバで同じ長さの別の読み、"
              "3周目 = 新しいサーバで1周目と同じ読み (キャッシュは1周目のもの)。  ",
              "設定の適用 (モデルの読み込みとウォームアップ) の間の時間とコンパイルは、表の下に分けて書きます。  ", "",
              "| 構成 | 周 | 打鍵 | p50 [ms] | 最大 [ms] | 遅い打鍵 | コンパイル | 融合の自己検査 |",
              "|:---|---:|---:|---:|---:|---:|---:|---:|"]
    groups = collections.OrderedDict()
    for r in startup:
        groups.setdefault((r["device"], r["model"], r["stage"]), []).append(r)
    for (device, model, stage), group in groups.items():
        base = [r["rt_ms"] for r in startup if r["device"] == device and r["model"] == model and r["stage"] == 2]
        threshold = max(SLOW_FACTOR * (median(base) or median([r["rt_ms"] for r in group])), SLOW_MIN_MS)
        values = [r["rt_ms"] for r in group]
        lines.append(f"| {device} / {model} | {stage} | {len(group)} | {fmt(median(values))} | {fmt(max(values))} | "
                     f"{sum(v >= threshold for v in values)} | {compile_count(ctx, group)} | "
                     f"{sum(r['fusion_tests'] for r in group)} |")
    lines.append("")
    for s in ctx.sessions:
        if not any(r.get("test") == "startup" and r.get("phase") != "convert" for r in s.records):
            continue
        text = f"- {s.name} : 設定の適用 {fmt(s.configure_ms, 0)}ms"
        if s.device != "CPU" and s.stats_supported is not None:
            text += (f"、その間のコンパイル {s.configure_compiles}回" if s.stats_supported
                     else "、コンパイルの統計の出力は非対応 (判別不可)")
        lines.append(text + "  ")
    for key, info in ctx.cache_growth.items():
        lines.append(f"- {key} : 隔離したシェーダーのキャッシュ = {info}  ")
    lines.append("")


def report_commit(ctx, records, lines):
    """@brief 確定直後の1打鍵目の結果を追加する"""
    commit = [r for r in records if r.get("test") == "commit" and r.get("index") == 0 and r.get("after")
              and r.get("phase") != "convert"]
    if not commit:
        return
    lines += ["## 確定直後の1打鍵目", "",
              "2番目の候補と先頭候補 (対照) で交互に確定し、確定の直後の1打鍵目を比べます。  ",
              "Nagamochiは2番目の候補の確定で訂正履歴を保存するため、保存の有無で分けます。  ", "",
              "| 構成 | 直前の確定 | 件数 | input_char 往復の中央値 / 最大 [ms] | "
              "input_charサーバ内の中央値[ms] | 1打鍵の往復の中央値[ms] | 確定の反映[ms] |",
              "|:---|:---|---:|---:|---:|---:|---:|"]
    kinds = [("2番目の候補 (訂正履歴を保存)", lambda r: r["after"] == "second" and r.get("correction_recorded")),
             ("2番目の候補", lambda r: r["after"] == "second" and not r.get("correction_recorded")),
             ("先頭候補 (対照)", lambda r: r["after"] == "top")]
    for name in dict.fromkeys(r["session"] for r in commit):
        for kind, belongs in kinds:
            group = [r for r in commit if r["session"] == name and belongs(r)]
            if not group:
                continue
            values = [r["rt_input_ms"] for r in group]
            settle = [stage_total_or_none(r, "commit_settle_ms") for r in group]
            settle = [v for v in settle if v is not None]
            lines.append(f"| {name} | {kind} | {len(group)} | {fmt(median(values))} / {fmt(max(values))} | "
                         f"{fmt(median([r['server_input_ms'] for r in group if r['server_input_ms'] is not None]))} | "
                         f"{fmt(median([r['rt_ms'] for r in group]))} | {fmt(median(settle)) if settle else '-'} |")
    lines.append("")


def report_slow(ctx, lines):
    """@brief 遅い打鍵と要因の候補を追加する"""
    slow, baselines = slow_records(ctx)
    if not baselines:
        return
    lines += ["## 遅い打鍵 (上位15件)", "",
              "「増えた層」は、同じ構成の打鍵の中央値と比べて最も増えた部分です。  ",
              "「要因の候補」は記録の事実から挙げたもので、原因と確定したものではありません。  ", "",
              "| 構成 | 試験 | 止めた時間 [s] | 往復 [ms] | 増えた層 | 要因の候補 | 推論 [ms] | コンパイル | "
              "メジャーフォールト | スレッド (標本) | perf の上位 | GPU |",
              "|:---|:---|---:|---:|:---|:---|---:|---:|---:|:---|:---|:---|"]
    top = slow[:15]
    perf_texts = demangle_all(["; ".join(f"{k}×{n}" for k, n in r.get("perf_top", [])[:3]) for r in top])
    for r, perf_text in zip(top, perf_texts):
        baseline = baselines[r["session"]][0]
        key, value = layer_growth(r, baseline)
        lines.append(f"| {r['session']} | {r['test']}{'/' + str(r.get('stage')) if r.get('stage') else ''} | "
                     f"{r.get('gap', '-')} | {fmt(r['rt_ms'])} | {key} +{value:.1f}ms | "
                     f"{', '.join(slow_factors(ctx, r, baseline)) or '-'} | {fmt(r['inference_ms'])} | "
                     f"{compile_count(ctx, [r])} | {r.get('majflt') if r.get('majflt') is not None else '-'} | "
                     f"{describe_threads(r['threads'])} | {perf_text or '-'} | {gpu_state_text(r)} |")
    if not top:
        lines.append("| (遅い打鍵はありませんでした) | | | | | | | | | | | |")
    lines.append("")


def report_contention(ctx, records, lines):
    """@brief CPU競合の試験の結果と、同じ間隔のidleとの比を追加する"""
    contention = [r for r in records if r.get("test") == "contention" and r.get("phase") == "first"]
    if not contention:
        return
    idle = [r for r in records if r.get("test") == "idle" and r.get("phase") == "first" and valid_idle(r)
            and "+" not in r["session"]]
    lines += ["## CPU競合 (CPUを使い切った状態での止めた後の1打鍵目)", "",
              "同じモデル・デバイス・間隔の通常 (idle) の中央値との比を出します。  ",
              "「実行待ち」はschedstatのrun_delay、「CPU/サーバ」はsched_run_ms / server_ms (待機スレッドの空回りの目安) です。  ", ""]
    if ctx.sched_wait_unsupported:
        lines += ["- このカーネルはschedstatのrun_delayに対応していないため、実行待ちは`-`と表示します。  ", ""]
    lines += ["| 構成 | 止めた時間[s] | 競合p50 / 最大[ms] | idle p50 [ms] | 比 | 実行待ちp50 [ms] | CPU/サーバ |",
              "|:---|---:|---:|---:|---:|---:|---:|"]
    groups = collections.OrderedDict()
    for r in contention:
        groups.setdefault((r["device"], r["model"], r["gap"]), []).append(r)
    for (device, model, gap), group in groups.items():
        c_vals = [r["rt_ms"] for r in group]
        i_vals = [r["rt_ms"] for r in idle
                  if r["device"] == device and r["model"] == model and r["gap"] == gap]
        c_med = median(c_vals)
        i_med = median(i_vals)
        ratio = (c_med / i_med) if (c_med is not None and i_med) else None
        wait_vals = [r["sched_wait_ms"] for r in group if r.get("sched_wait_ms") is not None]
        cpu_ratios = [r["sched_run_ms"] / r["server_ms"] for r in group
                      if r.get("sched_run_ms") is not None and r.get("server_ms")]
        lines.append(
            f"| {device} / {model} | {gap:g} | {fmt(c_med)} / {fmt(max(c_vals) if c_vals else None)} | "
            f"{fmt(i_med)} | {fmt(ratio, 2) + '倍' if ratio is not None else '-'} | "
            f"{fmt(median(wait_vals))} | {fmt(median(cpu_ratios), 2)} |")
    lines.append("")


def report_counters(ctx, lines):
    """@brief AzooKeyKanaKanjiConverterのフォークの計測値 (セッションの合計) を追加する"""
    sessions = [s for s in ctx.sessions if any(r.get("phase") != "convert" for r in s.records)
                and "+" not in s.name and s.variant != "contention"
                and not any(r.get("test") == "contention" for r in s.records)]
    if not sessions:
        return
    lines += ["## 変換エンジンの計測値 (セッションの合計)", "",
              "AzooKeyKanaKanjiConverterのフォークが証跡に出す回数と時間です。  ",
              "キャッシュは当たりの割合 [%] (評価 / 変換 / ドラフト / トークン) です。  ", "",
              "| 構成 | 打鍵 | " + " | ".join(label for _, label in COUNTER_KEYS) +
              " | キャッシュ [%] | 推論 [ms] | ドラフト [ms] | 語彙の走査 [ms] | rich logits [ms] |",
              "|:---|---:|" + "---:|" * len(COUNTER_KEYS) + ":---|---:|---:|---:|---:|"]
    for s in sessions:
        records = [r for r in s.records if r.get("phase") != "convert"]
        cache = []
        for prefix, _ in CACHE_KEYS:
            hit = counter_sum(records, prefix + "_hit")
            miss = counter_sum(records, prefix + "_miss")
            cache.append(f"{hit * 100 / (hit + miss):.0f}" if hit + miss else "-")
        lines.append(f"| {s.name} | {len(records)} | " +
                     " | ".join(str(counter_sum(records, key)) for key, _ in COUNTER_KEYS) +
                     f" | {' / '.join(cache)} | {fmt(stage_sum(records, 'zenzai_inference_ms'), 0)} | "
                     f"{fmt(stage_sum(records, 'zenzai_draft_ms'), 0)} | "
                     f"{fmt(stage_sum(records, 'zenzai_vocab_scan_ms'), 0)} | "
                     f"{fmt(stage_sum(records, 'zenzai_rich_inference_ms'), 0)} |")
    lines.append("")


def report_gpu_ops(ctx, lines):
    """@brief GPUの演算ごとの所要時間を追加する (演算時間を計測したセッション)"""
    sessions = [s for s in ctx.sessions if s.env.get("GGML_VK_PERF_LOGGER") and s.analysis["ops"]]
    if not sessions:
        return
    lines += ["## GPUの演算の内訳 (演算時間の計測のセッション)", "",
              "演算ごとに時刻を取得するため、通常より遅くなります。他のセッションとは比べないでください。  ",
              "「残り」は推論の時間からGPUの演算時間を引いたもので、CPU側の処理と同期の目安です。  ", ""]
    for s in sessions:
        total = sum(s.analysis["ops"].values())
        timed = [r for r in s.records if r.get("gpu_exec_us") is not None]
        inference = sum(r["inference_ms"] for r in timed)
        gpu = sum(r["gpu_exec_us"] for r in timed) / 1000
        lines.append(f"### {s.name}")
        lines.append("")
        lines.append(f"推論 {inference:.1f}ms、GPUの演算 {gpu:.1f}ms、残り {inference - gpu:.1f}ms "
                     f"(打鍵 {len(timed)}件)、グラフの分割数の最大 {s.analysis['splits_max'] or '-'} "
                     f"(通常は{NORMAL_GPU_SPLITS})  ")
        lines.append("")
        lines.append("| 演算 | 回数 | 合計 [ms] | 割合 [%] |")
        lines.append("|:---|---:|---:|---:|")
        for op, us in s.analysis["ops"].most_common(PERF_OP_TOP):
            lines.append(f"| {op} | {s.analysis['op_counts'][op]} | {us / 1000:.1f} | {us * 100 / total:.1f} |")
        lines.append("")


def report_mismatches(ctx, lines):
    """@brief CPUとGPUの先頭候補の照合結果を追加する"""
    if not ctx.mismatches:
        return
    lines += ["## 変換結果の照合 (CPUとGPUの先頭候補)", "",
              "学習OFFの起動直後の試験で、各読みの通常変換の先頭候補を同じモデルのCPUと比べました。  ",
              "演算の誤差による正当な違いもあり得ます。日付・時刻の読みは、日付をまたぐと違うことがあります。  ", "",
              "| 構成 | 不一致 / 照合した読み | 融合OFFでの不一致 |", "|:---|---:|---:|"]
    for (model, device), info in ctx.mismatches.items():
        fusion = "-" if info.get("fusion_off") is None else str(info["fusion_off"])
        if info.get("fusion_note"):
            fusion = info["fusion_note"]
        lines.append(f"| {gpu_label(device, ctx.device_info.get(device))} / {model} | "
                     f"{info['count']} / {info['total']} | {fusion} |")
    examples = [(model, device, item) for (model, device), info in ctx.mismatches.items()
                for item in info["examples"]]
    if examples:
        lines += ["", "| 構成 | 読み | CPU | GPU |", "|:---|:---|:---|:---|"]
        for model, device, (reading, cpu, gpu) in examples[:MISMATCH_EXAMPLES]:
            text = reading if isinstance(reading, str) else f"{reading[0]} (左: {reading[1]} / 右: {reading[2]})"
            lines.append(f"| {device} / {model} | {text} | {cpu} | {gpu} |")
    lines.append("")


def report_abnormal(ctx, state, lines):
    """@brief 異常終了・タイムアウト・CPUへの切替・カーネルのログを追加する"""
    lines += ["## 異常の記録", ""]
    details = ctx.probe_details
    probe_exit = nc.describe_exit_code(details.get("probe_exit_code"))
    lines.append(f"- 起動時のGPUの確認 (隔離プローブ) : {'失敗 (GPUを外してCPUのみを使用)' if details.get('fallback') else '成功'}"
                 f"{'、確認用のサーバ: ' + probe_exit if probe_exit and details.get('probe_exit_code') else ''}  ")
    for line in ctx.probe_lines:
        lines.append(f"  - `{line}`  ")
    crash = state["crash_record"]
    lines.append(f"- 利用者のクラッシュ記録 (読むのみ) : {crash['status']}"
                 f"{' (' + crash['content'] + ')' if crash.get('content') else ''}"
                 f"{' (次の起動時に消えるため、過去の切替が無かったことは意味しません)' if crash['status'] == 'なし' else ''}  ")
    lines.append(f"- カーネルのログ (計測中) : {ctx.kernel_reason or (str(len(ctx.kernel_lines)) + '行')}  ")
    lines.append("")
    if ctx.probe_tail:
        lines += [f"確認用のサーバのログの末尾 ({LOG_TAIL_LINES}行まで):", "", "```"] + ctx.probe_tail + ["```", ""]
    if ctx.kernel_lines:
        lines += ["```"] + ctx.kernel_lines + ["```", ""]
    for s in ctx.sessions:
        if not s.abnormal():
            continue
        lines.append(f"### {s.name}")
        lines.append("")
        if s.failure:
            lines.append(f"- 失敗 : {s.failure}  ")
        # perfはサーバのシグナルを自身に送り直すため、perf自体の異常終了はログの[perf: ]の行で見分ける
        if s.exit_code is not None and s.exit_code < 0 and any(line.startswith("perf: ") for line in s.log_tail):
            lines.append(f"- perfの終了 : {nc.describe_exit_code(s.exit_code)} "
                         "(サーバではなくperfが異常終了しました。--no-perfを付けて再度計測してください)  ")
        elif s.exit_code is not None:
            lines.append(f"- サーバの終了 : {nc.describe_exit_code(s.exit_code)} {exit_hint(s.exit_code)}  ")
        if s.crash_record:
            lines.append(f"- 隔離したクラッシュ記録 : {s.crash_record}  ")
        if s.timeout_stack:
            lines += ["", "タイムアウトした時のメインスレッドのスタック:", "", "```"]
            lines += ["  " + frame[:160] for frame in demangle_all(s.timeout_stack[:14])]
            lines.append("```")
        if s.log_tail:
            lines += ["", f"サーバのログの末尾 ({LOG_TAIL_LINES}行まで):", "", "```"] + s.log_tail + ["```"]
        lines.append("")


def exit_hint(code):
    """@brief 終了コードから終了原因の候補 (シグナルの意味) を返す"""
    number = -code if code < 0 else code - 128 if 128 < code <= 192 else None
    return {signal.SIGILL: "(CPUの命令セットの不一致の疑い)", signal.SIGSEGV: "(不正なメモリアクセス)",
            signal.SIGBUS: "(不正なメモリアクセス)", signal.SIGABRT: "(内部のエラーによる中止)",
            signal.SIGKILL: "(メモリ不足による強制終了の疑い)"}.get(number, "")


def report_stacks(ctx, records, lines):
    """@brief 追加の試行で取得したスタックを追加する"""
    stacked = [r for r in records if r.get("stacks")]
    if not stacked:
        return
    lines += ["## スタック (追加の試行、統計には含めません)", ""]
    for r in stacked:
        # 往復はスタックの取得でサーバを止めた時間を含むため、サーバ内の時間も並べる
        lines.append(f"### {r['session']} / 止めた時間 {r.get('gap')}s / サーバ内 {fmt(r['server_ms'])}ms "
                     f"(往復 {fmt(r['rt_ms'])}ms はスタックの取得で止めた時間を含みます)")
        lines += ["", "```"]
        frames_list = [(stack["at_ms"], stack["frames"][:14]) for stack in r["stacks"]]
        flat = demangle_all([f for _, frames in frames_list for f in frames])
        position = 0
        for at_ms, frames in frames_list:
            lines.append(f"-- {at_ms:.0f}ms")
            for _ in frames:
                lines.append("  " + flat[position][:160])
                position += 1
        lines += ["```", ""]


def report_sessions(ctx, failures, lines):
    """@brief 構成ごとの問題とログを追加する"""
    lines += ["## 構成ごとの問題とログ", ""]
    for s in ctx.sessions:
        env_text = " ".join(f"{k}={v}" for k, v in s.env.items() if k not in INTERNAL_ENV_KEYS) or "なし"
        notes = list(s.problems)
        if s.analysis["splits_max"] and s.analysis["splits_max"] > NORMAL_GPU_SPLITS and s.device != "CPU":
            notes.append(f"グラフの分割数 {s.analysis['splits_max']} (通常は{NORMAL_GPU_SPLITS}。"
                         "GPUで動作しない演算がある)")
        notes += s.analysis["problems"]
        if s.hwmon_end:
            hw = " ".join(f"{v}{u}" for v, u in ((s.hwmon_end.get("power_w"), "W"),
                                                 (s.hwmon_end.get("temp_c"), "℃")) if v is not None)
            if hw:
                notes.append(f"終了時の温度・電力{hw}")
        lines.append(f"- {s.name} (環境変数: {env_text}) : {'; '.join(notes) or '問題なし'}  ")
    for message in failures:
        lines.append(f"- 失敗 : {message}  ")
    lines.append("")
    log_lines = list(dict.fromkeys(line for s in ctx.sessions
                                   for line in [d["line"] for d in s.analysis["devices"]] + s.analysis["fusion"]))
    if log_lines:
        lines += ["```"] + log_lines[:40] + ["```", ""]


def build_report(ctx, state, failures, started):
    """@brief Markdownのレポートを組み立てる"""
    commit = nc.git_short_commit()
    lines = ["# hazkey の変換の診断", ""]
    if ctx.interrupted:
        lines += [f"> 途中で中断しました (完了 {sum(s.finished for s in ctx.sessions)}/{ctx.total} セッション)。", ""]
    lines.append(f"- 計測日時 : {started:%Y-%m-%d %H:%M}  ")
    lines.append(f"- スクリプト : neural_diagnose.py{f' (ソースのコミット {commit})' if commit else ''}  ")
    if ctx.args.label:
        lines.append(f"- ラベル : {ctx.args.label}  ")
    lines.append(f"- 試験 : {', '.join(ctx.tests)}{' (--quick)' if ctx.args.quick else ''}  ")
    lines.append(f"- 関数への割り当て : /proc は常に使用、スタック ({'eu-stack' if ctx.stacker.tool else '道具なし'})、"
                 f"perf ({'使用' if ctx.perf else ctx.perf_reason})  ")
    lines.append("")
    records = [r for s in ctx.sessions for r in s.records]
    report_hints(ctx, records, lines)
    report_summary(ctx, lines)
    lines += ["## 環境", "", "| 項目 | 値 |", "|:---|:---|"]
    for name, value in ctx.environment_rows:
        if name == "Hazkey Communityのバージョン" and value == "不明" and ctx.server_version:
            value = f"{ctx.server_version} (サーバのロックファイル)"
        lines.append(f"| {name} | {value} |")
    lines.append("")
    for warning in ctx.environment_warnings:
        lines.append(f"- 警告 : {warning}  ")
    if ctx.environment_warnings:
        lines.append("")
    report_devices(ctx, state, lines)
    report_abnormal(ctx, state, lines)
    report_idle(ctx, records, lines)
    report_contention(ctx, records, lines)
    report_startup(ctx, records, lines)
    report_commit(ctx, records, lines)
    report_slow(ctx, lines)
    report_layers(ctx, records, lines)
    report_mismatches(ctx, lines)
    report_counters(ctx, lines)
    report_gpu_ops(ctx, lines)
    report_power(state, lines)
    report_stacks(ctx, records, lines)
    report_sessions(ctx, failures, lines)
    lines.append("このファイルと、同じ名前の .json.gz の2つを GitHub Issue に添付してください。  ")
    lines.append("ホームディレクトリのパス・ユーザー名・ホスト名は置き換えていますが、"
                 "添付する前に公開したくない情報が無いか確認してください。  ")
    lines += ["", "分かる範囲で、次も書き添えてください。", "",
              "- 不具合が起きる場面 (操作を止めた後か、確定の後か、ログインの直後のみか、長い文か)"]
    if not state["outputs"]:
        lines.append("- 画面をどのGPUに繋いでいるか (自動で判別できませんでした)")
    lines.append("")
    return "\n".join(lines)


# ---------------------------------------------------------------- run

def choose_devices(args, available):
    """@brief 計測するデバイスを決める (--devicesの指定がない場合はCPUと全てのGPU・iGPU)"""
    if not args.devices:
        return ["CPU"] + [d for d in available if d != "CPU"]
    requested = [d.strip() for d in args.devices.split(",") if d.strip()]
    unknown = [d for d in requested if d != "CPU" and d not in available]
    if unknown:
        raise ValueError(f"--devices の {', '.join(unknown)} は使用できません "
                         f"(使用できるデバイス: {', '.join(['CPU'] + [d for d in available if d != 'CPU'])})")
    return requested


def choose_models(args):
    """@brief 計測するモデルを決める (--modelの指定がない場合はダウンロード済みの全てのモデル)"""
    if args.model:
        paths = [os.path.expanduser(p) for p in args.model]
        missing = [p for p in paths if not os.path.isfile(p)]
        if missing:
            raise ValueError(f"モデルのファイルがありません: {', '.join(missing)}")
    else:
        paths = sorted(glob.glob(os.path.join(glob.escape(os.path.expanduser(args.models_dir)), "*.gguf")))
    return [(os.path.splitext(os.path.basename(p))[0], p) for p in paths]


def estimate_sessions(ctx, device, pools, gaps, repeats):
    """
    @brief 1つのモデル・デバイスで行うセッションと、それぞれの見込み時間 (秒) を返す

    見込みは待機の合計と1セッションの起動・設定の時間からの概算で、モデルやGPUが遅いほど延びる
    """
    interval = ctx.args.interval_ms / 1000
    is_gpu = device != "CPU"

    def typing(pool):
        return sum(len(item.reading) for item in pool) * interval

    idle_sec = sum(gaps) * repeats + len(gaps) * repeats * 6 * interval
    stack_sec = sum(g for g in gaps if g >= STACK_MIN_GAP) if is_gpu and ctx.stacker.tool else 0.0
    count = (QUICK_COMMIT_READINGS if ctx.args.quick else COMMIT_READINGS) + 2
    plan = []
    if "startup" in ctx.tests:
        plan.append(("startup", typing(pools["startup1"]) + typing(pools["startup2"])))
    if "idle" in ctx.tests or (is_gpu and "startup" in ctx.tests):
        plan.append(("idle", (idle_sec + stack_sec if "idle" in ctx.tests else 0.0)
                     + (typing(pools["startup1"]) if is_gpu and "startup" in ctx.tests else 0.0)))
    if is_gpu and "idle" in ctx.tests:
        plan.append(("keepalive", idle_sec))
        plan.append(("perf", idle_sec / repeats))
    if "commit" in ctx.tests:
        plan.append(("commit", typing(pools["commit"][:count]) + count * 0.3))
    if "contention" in ctx.tests:
        contention_gaps = gaps[:2]
        contention_sec = (sum(contention_gaps) * repeats
                          + len(contention_gaps) * repeats * 6 * interval
                          + typing(pools["idle"][:2]))
        plan.append(("contention", contention_sec))
    return [(kind, sec + SESSION_OVERHEAD_SEC) for kind, sec in plan]


def run_session(ctx, kind, device, label, model_path, cache_env, estimate, pools, gaps, repeats):
    """@brief 1つのセッションを起動して試験を行い、必ずサーバを止める"""
    base = f"{device} / {label}"
    is_gpu = device != "CPU"
    names = {
        "startup": f"{base} / 起動直後",
        "idle": f"{base} / 止めた後の1打鍵目" if "idle" in ctx.tests else f"{base} / 起動直後 (3周目)",
        "keepalive": f"{base} / 止めた後の1打鍵目 + keepalive",
        "perf": f"{base} / 止めた後の1打鍵目 + 演算時間の計測",
        "commit": f"{base} / 確定直後",
        "contention": f"{base} / CPU競合",
        "fusion": f"{base} / 融合OFFの照合",
    }
    extra = {"keepalive": KEEPALIVE_ENV, "perf": GPU_PERF_ENV, "fusion": FUSION_OFF_ENV}.get(kind, {})
    variant = "fusion_off" if kind == "fusion" else ("contention" if kind == "contention" else "")
    session = Session(ctx, names[kind], device, label, model_path, dict(cache_env, **extra), estimate, variant)
    session.kind = kind
    try:
        session.configure(learning=kind == "commit")
        if kind in ("startup", "fusion"):
            test = "startup" if kind == "startup" else "fusion_check"
            for stage, pool in ((1, pools["startup1"]), (2, pools["startup2"])):
                for item in pool:
                    session.type_reading(item, {"test": test, "stage": stage})
        elif kind == "idle":
            if is_gpu and "startup" in ctx.tests:
                run_startup(session, pools["startup1"], 3)
            if "idle" in ctx.tests:
                run_idle(session, pools["idle"], gaps, repeats, not ctx.args.no_stacks)
        elif kind == "keepalive":
            run_idle(session, pools["idle"], gaps, repeats, False)
        elif kind == "perf":
            run_idle(session, pools["idle"], gaps, 1, False)
        elif kind == "commit":
            run_commit(session, pools["commit"], QUICK_COMMIT_READINGS if ctx.args.quick else COMMIT_READINGS)
        elif kind == "contention":
            run_contention(session, pools["idle"], gaps, repeats)
    finally:
        session.stop()
    return session


def check_results(ctx, label, device, run_fusion):
    """
    @brief GPUの先頭候補を同じモデルのCPUと照合し、不一致があれば融合OFFで照合し直す

    融合の自己検査が失敗したGPUは既に融合がOFFのため、照合し直さない
    """
    cpu = finals_of(ctx, label, "CPU")
    gpu = finals_of(ctx, label, device)
    if not cpu or not gpu:
        return
    mismatches = compare_finals(cpu, gpu)
    info = {"count": len(mismatches), "total": len(set(cpu) & set(gpu)), "examples": mismatches,
            "fusion_off": None}
    ctx.mismatches[(label, device)] = info
    if not mismatches:
        return
    fusion_failed = any(FUSION_FAILED_MARK in line for s in ctx.sessions if s.device == device
                        for line in s.analysis["fusion"])
    if fusion_failed:
        info["fusion_note"] = "省略 (融合の自己検査が失敗し、既にOFF)"
        return
    run_fusion()
    rechecked = finals_of(ctx, label, device, "fusion_off")
    if rechecked:
        info["fusion_off"] = len(compare_finals(cpu, rechecked))


def kernel_log(ctx, since_epoch):
    """@brief 計測中のカーネルのログを読み、ctxへ記録する"""
    ctx.kernel_lines, ctx.kernel_reason = read_kernel_log(since_epoch)


def finals_json(finals):
    """@brief 先頭候補の辞書を生データ用の一覧に直す"""
    items = []
    for key, text in finals.items():
        if isinstance(key, tuple):
            reading, left, right = key
            items.append({"reading": reading, "left": left, "right": right, "text": text})
        else:
            items.append({"reading": key, "text": text})
    return items


def write_outputs(ctx, state, failures, started):
    """@brief レポート (Markdown) と生データ (.json.gz) を書き出し、両方のパスを返す"""
    apply_sched_wait_support(ctx)
    for s in ctx.sessions:
        for r in s.records:
            clock = (r.get("gpu") or {}).get("clock_mhz")
            if clock:
                ctx.observed_max_clock[s.device] = max(ctx.observed_max_clock.get(s.device, 0), clock)
    offloaded = []
    timestamps = []
    for s in ctx.sessions:
        for entry in s.analysis.get("offloaded_layers", []):
            if entry not in offloaded:
                offloaded.append(entry)
        for entry in s.analysis.get("vk_timestamp", []):
            if entry not in timestamps:
                timestamps.append(entry)
    names = {name for name, _ in ctx.environment_rows}
    if "offloaded_layers" not in names:
        ctx.environment_rows.append(("offloaded_layers", "; ".join(
            f"offloaded {e['offloaded']}/{e['total']} layers" for e in offloaded) or "-"))
    if "vk_timestamp" not in names:
        ctx.environment_rows.append(("vk_timestamp", "; ".join(
            f"{e['device']} queue_family={e['queue_family']} valid_bits={e['valid_bits']} "
            f"period={e['period']:g} gpu_spans={e['gpu_spans']}" for e in timestamps) or "-"))
    if "gguf" not in names:
        ctx.environment_rows.append(("gguf", "; ".join(
            f"{label}: " + (f"file_type={g.get('file_type')} arch={g.get('architecture')} "
                            f"tied_output={g.get('tied_output')} token_embd_bytes={g.get('token_embd_bytes')}"
                            if g else "不明")
            for label, g in ctx.gguf.items()) or "-"))
    report = nc.sanitize_text(build_report(ctx, state, failures, started))
    output = os.path.expanduser(ctx.args.output)
    if ctx.args.label:
        stem, ext = os.path.splitext(output)
        output = f"{stem}-{re.sub(r'[^A-Za-z0-9.-]+', '_', ctx.args.label)}{ext}"
    with open(output, "w", encoding="utf-8") as f:
        f.write(report)
    data = {
        "commit": nc.git_short_commit(), "server_version": ctx.server_version, "args": public_args(ctx.args),
        "interrupted": ctx.interrupted, "state": state, "failures": failures, "environment": ctx.environment_rows,
        "sched_schedstats": ctx.sched_schedstats, "sched_wait_unsupported": ctx.sched_wait_unsupported,
        "gguf": ctx.gguf,
        "devices": ctx.device_info, "probe": {"details": ctx.probe_details, "lines": ctx.probe_lines},
        "kernel": {"lines": ctx.kernel_lines, "reason": ctx.kernel_reason},
        "mismatches": [{"model": m, "device": d, **info} for (m, d), info in ctx.mismatches.items()],
        "sessions": [{"name": s.name, "device": s.device, "model": s.model_label, "env": s.env,
                      "problems": s.problems, "failure": s.failure, "timed_out": s.timed_out,
                      "exit_code": s.exit_code, "crash_record": s.crash_record, "log_tail": s.log_tail,
                      "stats_supported": s.stats_supported, "hwmon_end": s.hwmon_end,
                      "finals": finals_json(s.finals),
                      "analysis": {**s.analysis, "ops": dict(s.analysis["ops"].most_common(30)),
                                   "op_counts": dict(s.analysis["op_counts"])}} for s in ctx.sessions],
        "records": [r for s in ctx.sessions for r in s.records],
    }
    json_path = os.path.splitext(output)[0] + ".json.gz"
    with gzip.open(json_path, "wt", encoding="utf-8") as f:
        json.dump(sanitize_all(data), f, ensure_ascii=False, default=str)
    return output, json_path


def run_main(args):
    """@brief runサブコマンドを実行する"""
    if os.geteuid() == 0:
        print("root では実行しないでください (一般ユーザーで実行してください)。", file=sys.stderr)
        return 2
    started = datetime.datetime.now()
    started_epoch = time.time()

    def interrupt(signum, frame):
        raise KeyboardInterrupt
    for signum in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(signum, interrupt)  # 端末を閉じた時やkillでも隔離サーバを止めてから終了する
    sys.setswitchinterval(0.0005)  # 標本のスレッドが計測要求の待機を遅らせるのを防ぐ
    parent_controlled = {name: os.environ.pop(name) for name in CONTROLLED_ENV if name in os.environ}
    work_dir = tempfile.mkdtemp(prefix="hzdiag-")
    ctx = Context(args, work_dir)
    failures = []
    state = None
    try:
        server_path = nc.resolve_installation(args, work_dir, build_first=False)
        if server_path is None:
            return 2
        ctx.server_path = server_path
        try:
            ctx.pb = nc.load_protocol(os.path.join(work_dir, "protocol"))
            import commands_pb2
            ctx.commands = commands_pb2
        except (RuntimeError, subprocess.CalledProcessError, ImportError, OSError) as error:
            nc.print_dependency_help(error)
            return 2
        try:
            models = choose_models(args)
        except ValueError as error:
            print(error, file=sys.stderr)
            return 2
        if not models:
            print("ニューラル変換のモデルが見つかりません (--models-dir か --model で指定してください)。", file=sys.stderr)
            return 2
        nc.warn_high_load()
        state = collect_power_state()
        state["parent_env"] += [public_env_value(k, v) + " (診断では引き継がない)" for k, v in parent_controlled.items()]
        ctx.power = PowerSampler(state["pci"])
        ctx.power.start()
        try:
            ctx.nvml = Nvml() if any(d["vendor"] == "0x10de" and d["usable"] for d in state["pci"]) else None
        except OSError:
            ctx.nvml = None
        ctx.gpu = GpuObserver(ctx.nvml)
        ctx.perf, ctx.perf_reason = perf_usable(work_dir) if not args.no_perf else (None, "--no-perf")
        saved, args.devices = args.devices, None
        try:
            _, ctx.available = nc.select_devices(ctx.pb, args, server_path, work_dir, ctx.probe_details)
        except RuntimeError as error:
            failures.append(f"デバイスの確認用のサーバが起動しませんでした ({error})")
            ctx.probe_lines = analyze_log(read_text(ctx.probe_details.get("probe_log_path", ""), 1 << 24) or "")["probe"]
            ctx.probe_tail = nc.read_log_tail(ctx.probe_details.get("probe_log_path"), LOG_TAIL_LINES)
            kernel_log(ctx, started_epoch)
            ctx.environment_rows, _ = nc.collect_environment(server_path, "不明", False)
            output, json_path = write_outputs(ctx, state, failures, started)
            print(f"レポート: {output}\n生データ: {json_path}")
            return 1
        finally:
            args.devices = saved
        probe_text = read_text(ctx.probe_details.get("probe_log_path", ""), 1 << 24) or ""
        probe = analyze_log(probe_text)
        ctx.probe_lines = probe["probe"]
        vk_entries, ctx.vulkaninfo_error = read_vulkaninfo()
        ctx.device_info = match_devices(ctx.available, vk_entries, probe["devices"], state["pci"])
        try:
            devices = choose_devices(args, ctx.available)
        except ValueError as error:
            print(error, file=sys.stderr)
            return 2
        readings = nc.load_readings(os.path.expanduser(args.readings))
        pools = allocate_readings(readings, args.quick)
        gaps = QUICK_GAPS if args.quick else GAPS
        repeats = QUICK_REPEATS if args.quick else REPEATS
        ctx.tests = args.only or ["startup", "idle", "commit", "contention"]
        ctx.sched_schedstats = (read_text("/proc/sys/kernel/sched_schedstats") or "").strip() or None
        ctx.gguf = {label: nc.read_gguf_summary(path) for label, path in models}
        devices_text = ", ".join(gpu_label(d, ctx.device_info.get(d)) for d in ["CPU"] + list(ctx.device_info))
        ctx.environment_rows, ctx.environment_warnings = nc.collect_environment(
            server_path, devices_text, bool(ctx.probe_details.get("fallback")))
        ctx.environment_rows.append(("診断したデバイス", ", ".join(gpu_label(d, ctx.device_info.get(d)) for d in devices)))
        ctx.environment_rows.append(("診断したモデル", ", ".join(label for label, _ in models)))
        ctx.environment_rows.append(("sched_schedstats",
                                     ctx.sched_schedstats if ctx.sched_schedstats is not None else "不明"))
        tools = tool_status()
        ctx.environment_rows.append(("道具", ", ".join(
            f"{k}={v or '無'}" if k in ("perf_event_paranoid", "ptrace_scope") else f"{k}={'有' if v else '無'}"
            for k, v in tools.items())))
        plans = {device: estimate_sessions(ctx, device, pools, gaps, repeats) for device in devices}
        for label, _ in models:
            for device in devices:
                ctx.plan(len(plans[device]), sum(sec for _, sec in plans[device]))
        log(f"デバイス: {', '.join(devices)}、モデル: {', '.join(label for label, _ in models)}")
        log(f"セッション {ctx.total}件、見込み約{ctx.remaining_estimate / 60:.0f}分 "
            "(計測中にPCがスリープしないよう、自動スリープと画面のロックを無効にしてください)")

        def attempt(name, function):
            try:
                function()
            except Exception as error:  # 構成ごとの失敗は記録して続ける
                failures.append(f"{name}: {error}")
                log(f"失敗: {name}: {error}")

        for model_index, (label, model_path) in enumerate(models):
            for device in devices:
                is_gpu = device != "CPU"
                cache = os.path.join(work_dir, "cache", f"{device}-{model_index}")
                cache_env = {"__GL_SHADER_DISK_CACHE_PATH": os.path.join(cache, "nvidia"),
                             "MESA_SHADER_CACHE_DIR": os.path.join(cache, "mesa")} if is_gpu else {}
                for path in cache_env.values():
                    # NVIDIAのドライバは、無いディレクトリを指定されるとキャッシュを使用しない
                    os.makedirs(path, exist_ok=True)
                for kind, estimate in plans[device]:
                    attempt(f"{device} / {label} / {kind}",
                            lambda: run_session(ctx, kind, device, label, model_path, cache_env, estimate,
                                                pools, gaps, repeats))
                    if kind == "startup" and is_gpu:
                        ctx.cache_growth[f"{device} / {label}"] = json.dumps(directory_summary(cache), ensure_ascii=False)
                if is_gpu and "startup" in ctx.tests:
                    def fusion():
                        estimate = plans[device][0][1]
                        ctx.plan(1, estimate)
                        attempt(f"{device} / {label} / fusion",
                                lambda: run_session(ctx, "fusion", device, label, model_path, cache_env, estimate,
                                                    pools, gaps, repeats))
                    check_results(ctx, label, device, fusion)
        exit_code = 1 if failures or ctx.probe_details.get("fallback") or any(
            s.problems or s.abnormal() for s in ctx.sessions) else 0
        kernel_log(ctx, started_epoch)
        output, json_path = write_outputs(ctx, state, failures, started)
        print(f"レポート: {output}\n生データ: {json_path}")
        if exit_code:
            print("問題がありました (レポートの「診断のまとめ」と「異常の記録」を参照してください)。", file=sys.stderr)
        return exit_code
    except KeyboardInterrupt:
        if state is not None and any(s.finished and s.records for s in ctx.sessions):
            ctx.interrupted = True
            for s in ctx.sessions:
                if not s.finished and s.server:
                    s.stop()
            kernel_log(ctx, started_epoch)
            output, json_path = write_outputs(ctx, state, failures, started)
            print(f"\n中断しました。途中までのレポート: {output}\n生データ: {json_path}", file=sys.stderr)
        else:
            print("\n中断しました (レポートは作成していません)。", file=sys.stderr)
        return 130
    finally:
        ctx.procs.stop()
        ctx.gpu_clock.stop()
        if ctx.power:
            ctx.power.stop()
        if ctx.nvml:
            ctx.nvml.close()
        for session in ctx.sessions:
            try:
                if session.pgid:
                    kill_group(session.pgid)
            except Exception:
                pass
        if args.keep:
            print(f"一時ディレクトリを残しました: {work_dir}", file=sys.stderr)
        else:
            shutil.rmtree(work_dir, ignore_errors=True)


# ---------------------------------------------------------------- follow

FOLLOW_SETUP = """普段の入力の証跡を記録する手順:

  run の計測と同時には行わないでください。
  env の場所は ${XDG_CONFIG_HOME:-~/.config}/hazkey-community/env です (以下は ~/.config の場合)。

  1. 証跡のファイルを新しく作る (同じ名前のファイルがあれば中身が消えます)
       install -m 600 /dev/null ~/hazkey-perf.jsonl
  2. env を退避してから、次の1行を追加する (env が無ければ新しく作られます)
       cp -p ~/.config/hazkey-community/env ~/.config/hazkey-community/env.bak 2>/dev/null
       echo 'export HAZKEY_PERF_EVIDENCE=$HOME/hazkey-perf.jsonl' >> ~/.config/hazkey-community/env
  3. 常駐している変換サーバを終了する (次の入力で、新しい設定のサーバが起動します)
       pkill -u $USER -f '^([^ ]*/)?hazkey-community-server( |$)'
  4. python3 hazkey-server/benchmark/neural_diagnose.py follow
     を実行したまま、普段どおり数分入力する。
     引っ掛かりを感じたら、その時刻を覚えておく (秒単位で十分)。Ctrl+C で終了する。
  5. 元に戻す
       mv ~/.config/hazkey-community/env.bak ~/.config/hazkey-community/env
       (2. で退避していない場合は rm ~/.config/hazkey-community/env)
       pkill -u $USER -f '^([^ ]*/)?hazkey-community-server( |$)'
       rm ~/hazkey-perf.jsonl

証跡には入力した文字列は含まれません (要求の種類・所要時間・回数・読みの文字数のみです)。
"""


def configured_bdf(pci):
    """
    @brief 利用者が設定したデバイス (VulkanN) のPCIの位置を、vulkaninfoのGPUの順番から推定する

    実サーバにはデバイスの一覧が無いため、対応が一意に決まらない場合はNoneを返す
    """
    device = next((v for k, v in user_settings()["config"].items()
                   if k.replace("_", "").lower() == "zenzaibackenddevicename"), None)
    if not device or not re.fullmatch(r"Vulkan\d+", str(device)):
        return None
    entries, _ = read_vulkaninfo()
    usable = {d["bdf"] for d in pci if d["usable"]}
    entries = [e for e in entries if e["bdf"] in usable]
    index = int(device[len("Vulkan"):])
    return entries[index]["bdf"] if index < len(entries) else None


def follow_main(args):
    """@brief followサブコマンドを実行する"""
    if args.setup:
        print(FOLLOW_SETUP)
        return 0
    path = os.path.expanduser(args.evidence)
    if not os.path.isfile(path):
        print(f"{path} がありません。先に --setup の手順を行ってください。", file=sys.stderr)
        return 2
    # 端末を閉じた時やkillでも、それまでの記録をレポートに書いてから終了する
    def interrupt(signum, frame):
        raise KeyboardInterrupt
    for signum in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(signum, interrupt)
    pci = list_display_pci_devices()
    usable = [d for d in pci if d["usable"]]
    power = PowerSampler(pci)
    power.start()
    target = configured_bdf(pci)
    nvml = None
    if target and any(d["bdf"] == target and d["vendor"] == "0x10de" for d in usable):
        try:
            nvml = Nvml()
        except OSError:
            nvml = None
    events = []
    gpu_states = []
    last_query = 0.0
    wake = threading.Event()
    done = threading.Event()

    def query_gpu():
        # 照会 (nvidia-smiは数百ms) で証跡の読み取りが遅れないよう、別のスレッドでGPUの状態を照会する
        while not done.is_set():
            if not wake.wait(0.2):
                continue
            wake.clear()
            requested = time.monotonic()
            for device in usable:
                if nc.gpu_runtime_suspended(pci_path(device["bdf"])):
                    continue  # 電源が切れているGPUは読まない (読むとGPUを起こすため)
                state = read_gpu_state(pci_path(device["bdf"]), device["vendor"])
                if device["bdf"] == target and device["vendor"] == "0x10de":
                    nvidia = nvml.query(device["bdf"]) if nvml else query_nvidia_smi(device["bdf"])
                    state.update(nvidia or {})
                state["t"] = requested
                state["bdf"] = device["bdf"]
                gpu_states.append(state)

    querier = threading.Thread(target=query_gpu, daemon=True)
    querier.start()
    with open(path, encoding="utf-8") as f:
        f.seek(0, os.SEEK_END)
        buffer = ""
        print("記録中です。Ctrl+C で終了します。", file=sys.stderr)
        try:
            while True:
                chunk = f.read()
                now = time.monotonic()
                if chunk:
                    buffer += chunk
                    lines = buffer.split("\n")
                    buffer = lines.pop()
                    for line in lines:
                        try:
                            event = json.loads(line)
                        except ValueError:
                            continue
                        events.append({"t": now, "wall": time.time(), "event": event})
                    # 要求の直後にのみ照会する (止めている間に照会するとGPUを起こすため)
                    if now - last_query > 0.5:
                        wake.set()
                        last_query = now
                time.sleep(0.05)
        except KeyboardInterrupt:
            pass
    done.set()
    querier.join(timeout=6)
    power.stop()
    if nvml:
        nvml.close()
    report = build_follow_report(events, gpu_states, power, target)
    output = os.path.expanduser(args.output)
    with open(output, "w", encoding="utf-8") as f:
        f.write(nc.sanitize_text(report))
    print(f"\nレポート: {output}")
    return 0


FOLLOW_LAYER_COLUMNS = [LAYER_BODY, LAYER_AKKC, LAYER_NEURAL, LAYER_CPU, LAYER_WAIT]


def follow_layer_record(event):
    """@brief followの1イベントを、層の計算に使用する記録の形に直す"""
    total = event.get("total_ms")
    return {
        "session": event.get("type", "?"),
        "phase": "convert",
        "stages": event.get("stages") or {}, "counters": event.get("counters") or {},
        "input_stages": {}, "input_counters": {},
        "zenzai": event.get("zenzai"),
        "rt_input_ms": 0.0, "rt_candidates_ms": total or 0.0, "rt_ms": total or 0.0,
        "server_input_ms": 0.0, "server_candidates_ms": total, "server_ms": total,
    }


def build_follow_report(events, gpu_states, power, target):
    """@brief followのレポートを組み立てる"""
    commit = nc.git_short_commit()
    requests = [item for item in events if item["event"].get("type") not in BACKGROUND_TYPES]
    background = collections.Counter(item["event"].get("type") for item in events)
    background_text = "・".join(f"{name} {background[kind]}件" for kind, name in BACKGROUND_TYPES.items())
    lines = ["# hazkey 普段の入力の証跡", "",
             f"- スクリプト : neural_diagnose.py{f' (ソースのコミット {commit})' if commit else ''}  ",
             f"- 要求の件数 : {len(requests)} (ほかに要求の合間の{background_text})  ",
             f"- 設定のGPUのPCI : {target or '不明'}  ",
             "- 証跡には入力した文字列は含まれません。", ""]
    by_type = collections.defaultdict(list)
    by_type_records = collections.defaultdict(list)
    all_records = []
    for item in events:
        event = item["event"]
        kind = event.get("type", "?")
        by_type[kind].append(event.get("total_ms") or 0.0)
        rec = follow_layer_record(event)
        by_type_records[kind].append(rec)
        all_records.append(rec)
    lines += ["## 要求の種類ごとの所要時間 (サーバ内) [ms]", "",
              "prepareReadingState (先読み) とrebuildNagamochiHistory (語の削除後の訂正履歴の積み直し) は、"
              "要求の合間に行うNagamochiの処理です (間隔ごとの表と遅かった20件には含めません)。  ", "",
              "| 種類 | 件数 | p50 | p90 | p99 | 最大 |",
              "|:---|---:|---:|---:|---:|---:|"]
    for kind, values in sorted(by_type.items(), key=lambda x: -len(x[1])):
        lines.append(f"| {kind} | {len(values)} | {fmt(nc.percentile(values, 0.5))} | {fmt(nc.percentile(values, 0.9))} | "
                     f"{fmt(nc.percentile(values, 0.99))} | {fmt(max(values))} |")
    lines.append("")
    lines += ["## 層ごとの時間 (サーバ内) [ms]", "",
              "通信・起床 (L1) を除く5つの層です。層の表は、サーバの証跡の1要求ごとの記録から計算します。  ",
              "負の値は丸めず、検査に違反した層は「不正」と表示します。  ",
              "「AKKCニューラル制御」には、ニューラル変換がOFFの場合の「AKKCその他」を含みます。  ",
              "「-」は計測できなかったことを表し、0とは異なります。  ",
              "「GPU区間」はGPUのタイムスタンプによる参考値で、他の層と重なるため合計には含めません。  ", "",
              "| 種類 | 件数 | 合計[ms] | " + " | ".join(FOLLOW_LAYER_COLUMNS) + " | GPU区間 (参考) |",
              "|:---|---:|---:|" + "---:|" * len(FOLLOW_LAYER_COLUMNS) + "---:|"]
    for kind, values in sorted(by_type.items(), key=lambda x: -len(x[1])):
        typed_records = by_type_records[kind]
        cells = [_layer_row(typed_records, name) for name in FOLLOW_LAYER_COLUMNS]
        spans = [layer_gpu_span(rec) for rec in typed_records]
        spans = [v for v in spans if v is not None]
        lines.append(f"| {kind} | {len(values)} | {fmt(median(values))} | " + " | ".join(cells) +
                     f" | {fmt(median(spans)) if spans else '-'} |")
    lines.append("")
    lines += _format_layer_violations(all_records, FOLLOW_LAYER_COLUMNS)
    buckets = [(0, 0.5), (0.5, 2), (2, 5), (5, 15), (15, float("inf"))]
    rows = collections.defaultdict(list)
    previous = None
    annotated = []
    for item in requests:
        gap = item["t"] - previous if previous is not None else None
        previous = item["t"]
        annotated.append((item, gap))
        if gap is None:
            continue
        for low, high in buckets:
            if low <= gap < high:
                rows[(low, high)].append(item["event"].get("total_ms") or 0.0)
    lines += ["## 直前の要求からの間隔ごとの所要時間 (全種類) [ms]", "",
              "間隔は証跡を読んだ時刻の差です (50msごとに読むため、50ms程度ずれることがあります)。  ", "",
              "| 間隔 [s] | 件数 | p50 | p90 | 最大 |", "|:---|---:|---:|---:|---:|"]
    for low, high in buckets:
        values = rows.get((low, high), [])
        label = f"{low:g}〜{high:g}" if high != float("inf") else f"{low:g}以上"
        lines.append(f"| {label} | {len(values)} | {fmt(nc.percentile(values, 0.5) if values else None)} | "
                     f"{fmt(nc.percentile(values, 0.9) if values else None)} | {fmt(max(values) if values else None)} |")
    lines.append("")
    by_length = collections.defaultdict(list)
    for item in events:
        length = item["event"].get("counters", {}).get("akkc_reading_length")
        if length:
            by_length[length // 25 * 25].append(item["event"])
    if by_length:
        lines += ["## 読みの長さごとの候補生成 (サーバ内) [ms]", "",
                  "草稿・推論の回数は1要求の平均です。「打ち切り」はモデルの訂正を辞書から作れなかった回数の合計です。  ", "",
                  "| 読みの文字数 | 件数 | p50 | p90 | 最大 | 草稿の回数 | 推論の回数 | 打ち切り |",
                  "|:---|---:|---:|---:|---:|---:|---:|---:|"]
        for low, group in sorted(by_length.items()):
            values = [e.get("total_ms") or 0.0 for e in group]
            drafts, inferences, give_ups = (
                sum(e["counters"].get(key, 0) for e in group)
                for key in ("zenzai_draft_count", "zenzai_inference_count", "akkc_constraint_give_up_count"))
            lines.append(f"| {low}〜{low + 24} | {len(group)} | {fmt(nc.percentile(values, 0.5))} | "
                         f"{fmt(nc.percentile(values, 0.9))} | {fmt(max(values))} | {fmt(drafts / len(group))} | "
                         f"{fmt(inferences / len(group))} | {give_ups} |")
        lines.append("")
    lines += ["## 遅かった20件", "",
              "| 時刻 | 種類 | サーバ内[ms] | 候補生成[ms] | 推論[ms] | " +
              " | ".join(FOLLOW_LAYER_COLUMNS) + " | GPU区間 (参考) | 直前からの間隔[s] | 電源 | GPU |",
              "|:---|:---|---:|---:|---:|" + "---:|" * len(FOLLOW_LAYER_COLUMNS) + "---:|---:|:---|:---|"]
    for item, gap in sorted(annotated, key=lambda x: -(x[0]["event"].get("total_ms") or 0.0))[:20]:
        event = item["event"]
        stages = event.get("stages", {})
        rec = follow_layer_record(event)
        span = layer_gpu_span(rec)
        layer_cells = [_layer_row([rec], name) for name in FOLLOW_LAYER_COLUMNS]
        window = power.window(item["t"] - (gap or 0.1), item["t"])
        power_text = " ".join(f"{bdf[-7:]}:{v['before']}{'(停止' + str(v['suspended_ms']) + 'ms)' if v['suspended_ms'] else ''}"
                              for bdf, v in window.items())
        texts = []
        for gpu in (g for g in gpu_states if 0 <= g["t"] - item["t"] < 1.0):
            clocks = [v for t, v in gpu.get("clock_samples", []) if item["t"] - 0.3 <= t <= item["t"]]
            text = f"{gpu['bdf'][-7:]}: {gpu.get('pstate', '')}"
            if clocks:
                text += f" {min(clocks)}-{max(clocks)}MHz"
            elif gpu.get("clock_mhz") is not None:
                text += f" 照会時{gpu['clock_mhz']:g}MHz"
            texts.append(text.strip())
        lines.append(f"| {datetime.datetime.fromtimestamp(item['wall']):%H:%M:%S} | {event.get('type')} | "
                     f"{fmt(event.get('total_ms'))} | {fmt(stages.get('candidate_generation_ms'))} | "
                     f"{fmt(stages.get('zenzai_inference_ms'))} | " + " | ".join(layer_cells) +
                     f" | {fmt(span)} | {fmt(gap, 2)} | {power_text} | "
                     f"{' '.join(dict.fromkeys(texts))} |")
    lines += ["", "引っ掛かりを感じた時刻があれば、このファイルと一緒に Issue に書き添えてください。", ""]
    return "\n".join(lines)


# ---------------------------------------------------------------- 引数

def main():
    parser = argparse.ArgumentParser(description="CPU / GPU / iGPUでの変換の不具合の原因の候補を調べる")
    sub = parser.add_subparsers(dest="command", required=True)
    run = sub.add_parser("run", help="自動の診断")
    nc.add_install_options(run, "既定はインストール済みのもの")
    run.add_argument("--models-dir", default=nc.DEFAULT_MODELS_DIR, help="ニューラル変換のモデルのディレクトリ")
    run.add_argument("--model", action="append", help="測るモデルのファイル (複数指定可、既定はダウンロード済みの全て)")
    run.add_argument("--devices", help="測るデバイス (例: CPU,Vulkan0。既定はCPUと全てのGPU / iGPU)")
    run.add_argument("--readings", default=os.path.join(HERE, "readings.tsv"), help="読みのファイル")
    run.add_argument("--label", help="レポートの名前に付けるラベル")
    run.add_argument("--only", action="append", choices=["startup", "idle", "commit", "contention"],
                     help="試験を絞る (複数指定可)")
    run.add_argument("--quick", action="store_true", help="短い診断 (読み・止める時間・回数を減らす)")
    run.add_argument("--output", default="~/hazkey-neural-diagnose.md", help="レポートの出力先")
    run.add_argument("--no-perf", action="store_true", help="perf を使用しない")
    run.add_argument("--no-stacks", action="store_true", help="スタックを取らない")
    run.add_argument("--keep", action="store_true", help="一時ディレクトリを残す")
    run.add_argument("--interval-ms", type=int, default=nc.LATENCY_INTERVAL_MS, help=argparse.SUPPRESS)
    run.add_argument("--infer-limit", type=int, default=nc.LATENCY_INFER_LIMIT, help=argparse.SUPPRESS)
    run.add_argument("--topic", default=nc.LATENCY_TOPIC, help=argparse.SUPPRESS)
    run.add_argument("--style", default=nc.LATENCY_STYLE, help=argparse.SUPPRESS)
    run.add_argument("--preference", default=nc.LATENCY_PREFERENCE, help=argparse.SUPPRESS)
    follow = sub.add_parser("follow", help="普段の入力の証跡を集計する")
    follow.add_argument("--setup", action="store_true", help="手順を表示する")
    follow.add_argument("--evidence", default="~/hazkey-perf.jsonl", help="証跡のファイル")
    follow.add_argument("--output", default="~/hazkey-neural-follow.md", help="レポートの出力先")
    args = parser.parse_args()
    if args.command == "run":
        return run_main(args)
    return follow_main(args)


if __name__ == "__main__":
    sys.exit(main())
