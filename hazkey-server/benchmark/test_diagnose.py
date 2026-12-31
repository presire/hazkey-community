#!/usr/bin/env python3
"""
@file test_diagnose.py
@brief neural_diagnose.pyのデバイス特定・GPU状態取得・ログ解析・遅延要因判定を検査する

サーバやGPUを使用せずに、擬似sysfsとログ文字列のみで検証する

使用方法: python3 -m unittest discover -s hazkey-server/benchmark -p 'test_*.py' -v
終了コード: 0 = 全て成功、1 = 失敗またはエラーがある
"""

import os
import signal
import subprocess
import sys
import tempfile
import threading
import time
import types
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import neural_diagnose as diag  # noqa: E402

VULKANINFO = """\
GPU0:
VkPhysicalDeviceProperties:
\tvendorID          = 0x1002
\tdeviceID          = 0x13c0
\tdeviceType        = PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU
\tdeviceName        = AMD Radeon Graphics (RADV RAPHAEL_MENDOCINO)
VkPhysicalDevicePCIBusInfoPropertiesEXT:
\tpciDomain   = 0
\tpciBus      = 113
\tpciDevice   = 0
\tpciFunction = 0
VkPhysicalDeviceDriverProperties:
\tdriverName         = radv
GPU1:
VkPhysicalDeviceProperties:
\tvendorID          = 0x1002
\tdeviceType        = PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
\tdeviceName        = AMD Radeon RX 550 Series (RADV POLARIS11)
\tpciDomain   = 0
\tpciBus      = 6
\tpciDevice   = 0
\tpciFunction = 0
\tdriverName         = radv
GPU2:
\tdeviceType        = PHYSICAL_DEVICE_TYPE_CPU
\tdeviceName        = llvmpipe (LLVM 19.1.7, 256 bits)
"""

GGML_LOG = """\
ggml_vulkan: 0 = AMD Radeon Graphics (RADV RAPHAEL_MENDOCINO) (radv) | uma: 1 | rebar: 1 | fp16: dot2 | bf16: 0 | matrix cores: none
ggml_vulkan: 1 = AMD Radeon RX 550 Series (RADV POLARIS11) (radv) | uma: 0 | rebar: 0 | fp16: 0 | bf16: 0 | matrix cores: none
"""


def write(path, text):
    """@brief 擬似sysfsのファイルを作成する"""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


def pci_device(sys_root, bdf, vendor, driver):
    """@brief 擬似sysfsに表示用のPCIデバイスを作成し、そのディレクトリを返す"""
    path = os.path.join(sys_root, "bus", "pci", "devices", bdf)
    write(os.path.join(path, "class"), "0x030000\n")
    write(os.path.join(path, "vendor"), vendor + "\n")
    write(os.path.join(path, "power", "runtime_status"), "active\n")
    driver_dir = os.path.join(sys_root, "bus", "pci", "drivers", driver)
    os.makedirs(driver_dir, exist_ok=True)
    os.symlink(driver_dir, os.path.join(path, "driver"))
    return path


class DeviceMatchTests(unittest.TestCase):
    """@brief VulkanデバイスとPCIデバイス・種類の対応付けのテスト"""

    def test_parse_vulkaninfo_converts_decimal_pci_and_skips_cpu(self):
        """@brief 10進のPCI値を16進のBDF形式 (0000:xx:xx.x) へ変換し、CPU実装を除外する"""
        entries = diag.parse_vulkaninfo(VULKANINFO)
        self.assertEqual([e["bdf"] for e in entries], ["0000:71:00.0", "0000:06:00.0"])
        self.assertEqual(entries[1]["deviceType"], "PHYSICAL_DEVICE_TYPE_DISCRETE_GPU")

    def test_match_devices_skips_passthrough_gpu_and_ambiguous_names(self):
        """@brief 仮想マシンへ渡したGPUは使用せず、同じ名前のGPUが複数ある場合は対応させない"""
        with tempfile.TemporaryDirectory() as sys_root:
            pci_device(sys_root, "0000:06:00.0", "0x1002", "amdgpu")
            pci_device(sys_root, "0000:71:00.0", "0x1002", "amdgpu")
            pci_device(sys_root, "0000:01:00.0", "0x10de", "vfio-pci")
            pci = diag.list_display_pci_devices(sys_root)
        self.assertEqual([d["usable"] for d in pci], [False, True, True])
        available = {"CPU": "CPU", "Vulkan0": "AMD Radeon Graphics (RADV RAPHAEL_MENDOCINO)",
                     "Vulkan1": "AMD Radeon RX 550 Series (RADV POLARIS11)"}
        ggml = diag.parse_ggml_vulkan_devices(GGML_LOG)
        self.assertEqual([(g["driver"], g["uma"], g["fp16"]) for g in ggml], [("radv", True, True), ("radv", False, False)])
        result = diag.match_devices(available, diag.parse_vulkaninfo(VULKANINFO), ggml, pci)
        self.assertEqual((result["Vulkan0"]["kind"], result["Vulkan0"]["bdf"]), ("iGPU", "0000:71:00.0"))
        self.assertEqual((result["Vulkan1"]["kind"], result["Vulkan1"]["bdf"]), ("dGPU", "0000:06:00.0"))
        self.assertNotIn("CPU", result)

        twins = [dict(e, bdf=bdf) for e, bdf in zip(diag.parse_vulkaninfo(VULKANINFO)[1:] * 2,
                                                   ("0000:06:00.0", "0000:71:00.0"))]
        result = diag.match_devices({"Vulkan1": available["Vulkan1"]}, twins, ggml, pci)
        self.assertIsNone(result["Vulkan1"]["bdf"])
        self.assertEqual(result["Vulkan1"]["reason"], "同じ名前のGPUが複数あるため対応不明")

        # vulkaninfoが無く、同じベンダーのGPUが2台ある場合は推定しない
        result = diag.match_devices({"Vulkan1": available["Vulkan1"]}, [], ggml, pci)
        self.assertEqual((result["Vulkan1"]["bdf"], result["Vulkan1"]["kind"]), (None, "dGPU"))


class GpuStateTests(unittest.TestCase):
    """@brief GPU状態の読み取りのテスト"""

    def test_read_gpu_state_skips_suspended_gpu(self):
        """@brief 電源が切れているGPUは、起こさないためにruntime_status以外を読まない"""
        with tempfile.TemporaryDirectory() as base:
            write(os.path.join(base, "power", "runtime_status"), "suspended\n")
            write(os.path.join(base, "pp_dpm_sclk"), "0: 214Mhz *\n1: 1190Mhz\n")
            self.assertEqual(diag.read_gpu_state(base, "0x1002"), {"runtime_status": "suspended"})
            self.assertEqual(diag.read_hwmon_once(base), {})

    def test_read_gpu_state_normalizes_amd_i915_and_xe_clocks(self):
        """@brief ベンダーによらず、現在のクロックと上限クロックをclock_mhzとupper_mhzで返す"""
        with tempfile.TemporaryDirectory() as base:
            amd = os.path.join(base, "amd")
            write(os.path.join(amd, "power", "runtime_status"), "active\n")
            write(os.path.join(amd, "pp_dpm_sclk"), "0: 214Mhz *\n1: 1190Mhz\n")
            write(os.path.join(amd, "mem_info_vram_used"), str(64 * 1048576))
            state = diag.read_gpu_state(amd, "0x1002")
            self.assertEqual((state["clock_mhz"], state["upper_mhz"], state["mem_info_vram_used_mib"]),
                             (214, 1190, 64.0))

            i915 = os.path.join(base, "i915")
            write(os.path.join(i915, "power", "runtime_status"), "active\n")
            write(os.path.join(i915, "drm", "card0", "gt_act_freq_mhz"), "300\n")
            write(os.path.join(i915, "drm", "card0", "gt_RP0_freq_mhz"), "1150\n")
            state = diag.read_gpu_state(i915, "0x8086")
            self.assertEqual((state["clock_mhz"], state["upper_mhz"]), (300, 1150))

            xe = os.path.join(base, "xe")
            write(os.path.join(xe, "power", "runtime_status"), "active\n")
            write(os.path.join(xe, "tile0", "gt0", "freq0", "act_freq"), "0\n")
            write(os.path.join(xe, "tile0", "gt0", "freq0", "cur_freq"), "450\n")
            write(os.path.join(xe, "tile0", "gt0", "freq0", "max_freq"), "2050\n")
            state = diag.read_gpu_state(xe, "0x8086")
            self.assertEqual((state["clock_mhz"], state["upper_mhz"]), (450, 2050))


class LogAnalysisTests(unittest.TestCase):
    """@brief サーバログ・カーネルログ・クラッシュ記録の読み取りのテスト"""

    def test_analyze_log_reads_problems_splits_and_ops(self):
        """@brief 異常行、pp/tg形式の分割数、演算ごとの時間と回数を抽出する"""
        text = "\n".join([
            "llama_context: graph (pp bs=512, tg bs=1): nodes = 900 / 880, splits = 2 / 3, input objects = 2",
            "ggml_vulkan: Device lost on AMD Radeon RX 550 Series (RADV POLARIS11)",
            "ggml_vulkan: device lost on AMD Radeon RX 550 Series (RADV POLARIS11)",
            "Vulkan Timings:",
            "MUL_MAT_VEC q8_0 m=512 n=1 k=512: 24 x 25.5 us = 612 us",
            "Total time: 700 us.",
            "Vulkan Timings:",
            "MUL_MAT_VEC q8_0 m=512 n=1 k=512: 2 x 19 us = 38 us",
            "Total time: 40 us.",
        ])
        result = diag.analyze_log(text)
        self.assertEqual(result["splits_max"], 3)
        self.assertEqual(result["problems"],
                         ["ggml_vulkan: device lost on AMD Radeon RX 550 Series (RADV POLARIS11)"])
        self.assertEqual(result["ops"]["MUL_MAT_VEC q8_0 m=512 n=1 k=512"], 650.0)
        self.assertEqual(result["op_counts"]["MUL_MAT_VEC q8_0 m=512 n=1 k=512"], 26)

    def test_filter_kernel_lines_keeps_gpu_resets_only(self):
        """@brief GPUのハング・リセットとメモリ不足の行のみを、上限の件数まで残す"""
        lines = ["amdgpu 0000:06:00.0: amdgpu: GPU reset begin!", "usb 1-1: new device",
                 "[drm:amdgpu_job_timedout [amdgpu]] *ERROR* ring gfx timeout"] * 30
        kept = diag.filter_kernel_lines(lines)
        self.assertEqual(len(kept), diag.KERNEL_LINE_LIMIT)
        self.assertFalse(any("usb" in line for line in kept))

    def test_read_crash_record_rejects_symlink_and_large_file(self):
        """@brief サーバと同じく、シンボリックリンクと大きすぎるファイルは読まない"""
        with tempfile.TemporaryDirectory() as base:
            path = os.path.join(base, "zenzai_gpu_crash")
            self.assertEqual(diag.read_crash_record(path), ("なし", None))
            write(path, "AMD Radeon RX 550 Series (RADV POLARIS11)\n")
            self.assertEqual(diag.read_crash_record(path), ("あり", "AMD Radeon RX 550 Series (RADV POLARIS11)"))
            link = os.path.join(base, "link")
            os.symlink(path, link)
            self.assertEqual(diag.read_crash_record(link)[0], "読めません (通常のファイルではない)")
            write(path, "x" * (diag.CRASH_RECORD_LIMIT + 1))
            self.assertEqual(diag.read_crash_record(path)[0], "読めません (大きすぎる)")


class SlowFactorTests(unittest.TestCase):
    """@brief 遅い打鍵の要因候補判定のテスト"""

    def test_slow_factors_lists_facts_from_record(self):
        """@brief 電源断・低クロック・コンパイル・ページアウト・サーバの外を記録の事実から挙げる"""
        bdf = "0000:06:00.0"
        ctx = types.SimpleNamespace(device_info={"Vulkan1": {"bdf": bdf}}, power=None,
                                    observed_max_clock={})
        baseline = {"rt_ms": 8.0, "server_ms": 7.5, "candidate_ms": 7.4, "inference_ms": 6.0}
        record = {"device": "Vulkan1", "t_start": 0.0, "rt_ms": 610.0, "server_ms": 609.0, "candidate_ms": 608.0,
                  "inference_ms": 603.0, "compiles": 1, "majflt": 2,
                  "power": {bdf: {"suspended_ms": 4800.0, "seen": ["suspended", "active"]}},
                  "gpu": {"clock_mhz": 214, "upper_mhz": 1190}}
        self.assertEqual(diag.slow_factors(ctx, record, baseline),
                         ["GPUの電源断からの復帰", "低クロック", "シェーダーのコンパイル", "モデルのページアウト"])

        outside = dict(baseline, device="Vulkan1", rt_ms=90.0, power={}, gpu={"clock_mhz": 1190, "upper_mhz": 1190})
        self.assertEqual(diag.slow_factors(ctx, outside, baseline), ["サーバの外"])
        # 直前に長い先読みがあった場合は、サーバの外と区別する
        self.assertEqual(diag.slow_factors(ctx, dict(outside, background_ms=80.0), baseline),
                         ["先読み等の完了待ちの可能性"])

    def test_background_ms_counts_only_work_before_the_request(self):
        """@brief 要求の行より前に終わった合間の処理のみを合計する"""
        events = [{"type": "prepareReadingState", "total_ms": 20.0}, {"type": "rebuildNagamochiHistory", "total_ms": 5.0},
                  {"type": "getCandidates", "total_ms": 7.0}, {"type": "prepareReadingState", "total_ms": 90.0}]
        self.assertEqual(diag.background_ms(events, "getCandidates"), 25.0)


def _pid_alive(pid):
    """@brief PIDがゾンビ以外の生存プロセスとして存在するかを返す"""
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    stat = diag.read_text(f"/proc/{pid}/stat", 1024)
    if not stat:
        return False
    after_comm = stat[stat.rfind(")") + 2:].split()
    return bool(after_comm) and after_comm[0] != "Z"


def _wait_pids_gone(pids, timeout=5.0):
    """@brief 指定した全てのPIDが終了するまで有限の期限で待機する"""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if not any(_pid_alive(pid) for pid in pids):
            return True
        time.sleep(0.02)
    return not any(_pid_alive(pid) for pid in pids)


class SchedStatTests(unittest.TestCase):
    """@brief schedstatとnonvoluntary_ctxt_switchesの差分計算・未対応判定のテスト"""

    def test_diff_thread_sched_handles_vanished_and_new_threads(self):
        """@brief tidごとに差を取り、消えたスレッドで負にせず、読めない場合はNoneにする"""
        before = {
            "schedstat": {"100": (1_000_000, 500_000), "101": (9_000_000, 9_000_000)},
            "nivcsw": {"100": 10, "101": 99},
        }
        after = {
            "schedstat": {"100": (3_500_000, 1_500_000), "102": (2_000_000, 500_000)},
            "nivcsw": {"100": 13, "102": 4},
        }
        diff = diag.diff_thread_sched(before, after, 100)
        self.assertAlmostEqual(diff["sched_run_ms"], 4.5)
        self.assertAlmostEqual(diff["sched_wait_ms"], 1.5)
        self.assertEqual(diff["nivcsw_main"], 3)
        self.assertEqual(diff["nivcsw_total"], 7)

        # メインスレッドが消えている場合や読めない場合はNoneにする
        self.assertIsNone(diag.diff_thread_sched(before, {"schedstat": {}, "nivcsw": {"102": 1}}, 100)["nivcsw_main"])
        self.assertEqual(diag.diff_thread_sched(None, after, 100), {
            "sched_run_ms": None, "sched_wait_ms": None, "nivcsw_main": None, "nivcsw_total": None,
        })

        with tempfile.TemporaryDirectory() as proc_root:
            write(os.path.join(proc_root, "42", "task", "42", "schedstat"), "1000 2000 3\n")
            write(os.path.join(proc_root, "42", "task", "42", "status"),
                  "Name:\tserver\nnonvoluntary_ctxt_switches:\t7\n")
            snap = diag.read_thread_sched(42, proc_root=proc_root)
            self.assertEqual(snap, {"schedstat": {"42": (1000, 2000)}, "nivcsw": {"42": 7}})
            self.assertIsNone(diag.read_thread_sched(999, proc_root=proc_root))

    def test_apply_sched_wait_support_clears_when_contention_run_delay_all_zero(self):
        """@brief contention実行時に全体のrun_delayが0のままならsched_wait_msをNoneにする"""
        s1 = types.SimpleNamespace(records=[{"test": "contention", "sched_wait_ms": 0.0}], max_run_delay_ns=0)
        ctx = types.SimpleNamespace(sessions=[s1], sched_wait_unsupported=False)
        diag.apply_sched_wait_support(ctx)
        self.assertTrue(ctx.sched_wait_unsupported)
        self.assertIsNone(s1.records[0]["sched_wait_ms"])

        s2 = types.SimpleNamespace(records=[{"test": "contention", "sched_wait_ms": 0.0}], max_run_delay_ns=123)
        ctx2 = types.SimpleNamespace(sessions=[s2], sched_wait_unsupported=False)
        diag.apply_sched_wait_support(ctx2)
        self.assertFalse(ctx2.sched_wait_unsupported)
        self.assertEqual(s2.records[0]["sched_wait_ms"], 0.0)


class CpuLoadTests(unittest.TestCase):
    """@brief contentionの負荷の子プロセスがfinallyと親のSIGKILLの両方で止まることのテスト"""

    def test_cpu_load_stops_in_finally(self):
        """@brief finallyでのstop()で監視用の子と全ワーカーが終了する"""
        load = diag.CpuLoad(workers=2, deadline_sec=300)
        pids = []
        try:
            self.assertTrue(load.start(wait_timeout=10.0))
            pids = list(load.pids)
            self.assertEqual(len(pids), 3)
        finally:
            load.stop()
        self.assertFalse(load.exited_before_stop)
        self.assertTrue(_wait_pids_gone(pids, timeout=5.0), f"負荷の子が残っています: {pids}")

    def test_cpu_load_stops_when_parent_sigkilled(self):
        """@brief 親プロセスがSIGKILLされた際、PDEATHSIGで監視用の子と全ワーカーが終了する"""
        with tempfile.TemporaryDirectory() as base:
            ready_path = os.path.join(base, "pids")
            script = (
                "import sys, time\n"
                f"sys.path.insert(0, {os.path.dirname(os.path.abspath(__file__))!r})\n"
                "import neural_diagnose as diag\n"
                f"load = diag.CpuLoad(workers=2, deadline_sec=300, ready_path={ready_path!r})\n"
                "assert load.start(wait_timeout=10.0)\n"
                "time.sleep(60)\n"
            )
            parent = subprocess.Popen([sys.executable, "-c", script])
            pids = []
            try:
                deadline = time.monotonic() + 10.0
                while time.monotonic() < deadline and not os.path.isfile(ready_path):
                    self.assertIsNone(parent.poll(), "親プロセスが準備完了前に終了しました")
                    time.sleep(0.02)
                self.assertTrue(os.path.isfile(ready_path))
                pids = [int(p) for p in diag.read_text(ready_path, 4096).split()]
                self.assertEqual(len(pids), 3)
            finally:
                parent.send_signal(signal.SIGKILL)
                parent.wait(timeout=5)
            self.assertTrue(_wait_pids_gone(pids, timeout=5.0), f"親SIGKILL後に負荷の子が残っています: {pids}")


class GpuClockSamplerTests(unittest.TestCase):
    """@brief 推論中GPUクロックの標本停止の同期とruntime_status判定のテスト"""

    def test_stop_window_waits_for_in_flight_read_and_respects_runtime_status(self):
        """@brief stop_window()は進行中の読み取りの完了を待機し、suspendedでは読まずunsupportedでは読む"""
        with tempfile.TemporaryDirectory() as pci_dir:
            status_path = os.path.join(pci_dir, "power", "runtime_status")
            write(status_path, "active\n")
            in_read = threading.Event()
            release_read = threading.Event()
            stop_returned = threading.Event()
            calls = []

            def fake_reader(path, vendor):
                calls.append((path, vendor))
                in_read.set()
                release_read.wait(timeout=5.0)
                return 900

            sampler = diag.GpuClockSampler(period_sec=0.002, reader=fake_reader)
            try:
                sampler.configure_path(pci_dir, "0x1002")
                sampler.start_window()
                self.assertTrue(in_read.wait(timeout=5.0))

                box = {}

                def do_stop():
                    box["stats"] = sampler.stop_window()
                    stop_returned.set()

                stopper = threading.Thread(target=do_stop)
                stopper.start()
                self.assertFalse(stop_returned.wait(timeout=0.05), "進行中の読み取り完了前にstop_window()が戻りました")
                release_read.set()
                self.assertTrue(stop_returned.wait(timeout=5.0))
                stopper.join(timeout=5.0)
                self.assertEqual(box["stats"], {
                    "gpu_clock_during_min_mhz": 900,
                    "gpu_clock_during_max_mhz": 900,
                    "gpu_clock_samples": 1,
                })

                # suspendedではreaderを呼ばない
                calls.clear()
                write(status_path, "suspended\n")
                self.assertIsNone(sampler._sample_once(pci_dir, "0x1002", fake_reader))
                self.assertEqual(calls, [])

                # unsupportedではreaderを呼ぶ
                write(status_path, "unsupported\n")
                self.assertEqual(sampler._sample_once(pci_dir, "0x1002", fake_reader), 900)
                self.assertEqual(len(calls), 1)
            finally:
                release_read.set()
                sampler.stop()


class ContentionReportTests(unittest.TestCase):
    """@brief contentionがpair_verdict・report_countersに混ざらないことのテスト"""

    def test_contention_is_excluded_from_pair_verdict_and_report_counters(self):
        """@brief contention記録はidle集計とカウンタ集計から除外され、専用セクションで比が出る"""
        idle_rec = {
            "session": "CPU / m / 止めた後の1打鍵目", "device": "CPU", "model": "m",
            "test": "idle", "phase": "first", "gap": 0.06, "rt_ms": 10.0,
            "server_ms": 9.0, "inference_count": 1, "compiles": 0, "stack_trial": False,
            "counters": {"zenzai_inference_count": 1},
        }
        cont_rec = {
            "session": "CPU / m / CPU競合", "device": "CPU", "model": "m",
            "test": "contention", "phase": "first", "gap": 0.06, "rt_ms": 30.0,
            "server_ms": 28.0, "sched_run_ms": 56.0, "sched_wait_ms": 4.0,
            "inference_count": 1, "compiles": 0, "stack_trial": False,
            "counters": {"zenzai_inference_count": 99},
        }
        s_idle = types.SimpleNamespace(
            name="CPU / m / 止めた後の1打鍵目", device="CPU", model_label="m", variant="",
            records=[idle_rec], problems=[], crash_record=None, analysis={"problems": []},
            abnormal=lambda: False,
        )
        s_cont = types.SimpleNamespace(
            name="CPU / m / CPU競合", device="CPU", model_label="m", variant="contention",
            records=[cont_rec], problems=[], crash_record=None, analysis={"problems": []},
            abnormal=lambda: False,
        )
        ctx = types.SimpleNamespace(
            sessions=[s_idle, s_cont], device_info={}, mismatches={}, sched_wait_unsupported=False,
        )
        verdict = diag.pair_verdict(ctx, "CPU", "m", [s_idle, s_cont], [], {})
        self.assertEqual(verdict[2], "10.0")
        counter_lines = []
        diag.report_counters(ctx, counter_lines)
        joined_counters = "\n".join(counter_lines)
        self.assertIn("止めた後の1打鍵目", joined_counters)
        self.assertNotIn("CPU競合", joined_counters)
        self.assertNotIn("99", joined_counters)

        cont_lines = []
        diag.report_contention(ctx, [idle_rec, cont_rec], cont_lines)
        joined_cont = "\n".join(cont_lines)
        self.assertIn("3.00倍", joined_cont)
        self.assertIn("4.0", joined_cont)
        self.assertIn("2.00", joined_cont)


class ReportHintsTests(unittest.TestCase):
    """@brief 最適化の手掛かりの層の残りとCPU splitの規則のテスト"""

    def test_offload_and_cpu_split_hints_only_for_gpu_with_meaningful_split(self):
        """@brief CPUのデバイスと小さなCPU splitでは出さず、GPUの層の残りでは出す"""
        def record(device, split_ms):
            return {
                "session": f"{device} / m / 止めた後の1打鍵目", "device": device, "model": "m",
                "test": "idle", "phase": "first", "gap": 0.06, "rt_ms": 10.0, "server_ms": 9.0,
                "inference_count": 1, "compiles": 0, "stack_trial": False,
                "stages": {"llama_cpu_split_ms": split_ms}, "counters": {"llama_cpu_split_count": 2},
            }

        def session(device, offloaded):
            return types.SimpleNamespace(device=device, model_label="m",
                                         analysis={"offloaded_layers": [{"offloaded": offloaded, "total": 13}]})

        def hints(device, offloaded, split_ms):
            ctx = types.SimpleNamespace(device_info={}, sessions=[session(device, offloaded)])
            lines = []
            diag.report_hints(ctx, [record(device, split_ms)], lines)
            return "\n".join(lines)

        cpu = hints("CPU", 0, 5.0)
        self.assertNotIn("一部の層がCPUに残っている", cpu)
        self.assertNotIn("CPUで実行したsplitあり", cpu)
        self.assertNotIn("CPUで実行したsplitあり", hints("Vulkan1", 13, 0.0))
        self.assertIn("CPUで実行したsplitあり", hints("Vulkan1", 13, 2.0))
        partial = hints("Vulkan1", 10, 2.0)
        self.assertIn("offloaded 10/13 layers", partial)
        self.assertNotIn("CPUで実行したsplitあり", partial)


class LayerTableTests(unittest.TestCase):
    """@brief 6層の表の計算・検査の違反・欠測・convert記録のテスト"""

    def test_layer_table_splits_six_layers_for_convert(self):
        """@brief phase=convertではrt_input/server_inputを0とし、6層の和が往復に一致する"""
        record = {
            "phase": "convert", "rt_input_ms": 999.0, "rt_candidates_ms": 10.0, "rt_ms": 20.0,
            "server_input_ms": 999.0, "server_candidates_ms": 8.0, "server_ms": 16.0,
            "stages": {"akkc_call_ms": 5.0, "akkc_dicdata_update_ms": 1.0, "akkc_lattice_ms": 0.5,
                       "akkc_process_result_ms": 0.5, "llama_api_ms": 1.5, "llama_memory_op_ms": 0.5,
                       "llama_wait_ms": 0.5},
            "counters": {"llama_wait_measured": 1},
            "input_stages": {}, "input_counters": {}, "zenzai": "on",
        }
        table = diag.layer_table(record)
        self.assertAlmostEqual(table[diag.LAYER_COMM], 2.0)
        self.assertAlmostEqual(table[diag.LAYER_BODY], 3.0)
        self.assertAlmostEqual(table[diag.LAYER_AKKC], 2.0)
        self.assertAlmostEqual(table[diag.LAYER_NEURAL], 1.0)
        self.assertAlmostEqual(table[diag.LAYER_CPU], 1.5)
        self.assertAlmostEqual(table[diag.LAYER_WAIT], 0.5)
        self.assertAlmostEqual(sum(table.values()), 10.0)
        self.assertEqual(diag.layer_violations(record), [])
        self.assertEqual(diag.layer_invalid_names(record), set())

    def test_layer_table_keeps_negative_and_marks_invalid(self):
        """@brief 検査に違反した層は負の値を丸めず「不正」と表示する"""
        record = {
            "phase": "first", "rt_input_ms": 4.0, "rt_candidates_ms": 6.0, "rt_ms": 10.0,
            "server_input_ms": 4.0, "server_candidates_ms": 6.0, "server_ms": 10.0,
            "stages": {"akkc_call_ms": 5.0, "akkc_lattice_ms": 3.0, "llama_api_ms": 3.0,
                       "llama_memory_op_ms": 1.0, "llama_wait_ms": 1.0},
            "counters": {"llama_wait_measured": 1},
            "input_stages": {}, "input_counters": {}, "zenzai": "on",
        }
        table = diag.layer_table(record)
        self.assertAlmostEqual(table[diag.LAYER_NEURAL], -2.0)
        self.assertIn("candidate:main:l3+llama>akkc", diag.layer_violations(record))
        self.assertIn(diag.LAYER_NEURAL, diag.layer_invalid_names(record))
        self.assertEqual(diag._layer_row([record], diag.LAYER_NEURAL), "不正")
        self.assertEqual(diag._layer_row([record], diag.LAYER_BODY), "5.0")

    def test_layer_table_marks_missing_llama_and_unmeasured_wait(self):
        """@brief llamaの欠測と待機未計測は0にせずNoneにし、stagesのない記録はL1のみを返す"""
        missing = {
            "phase": "first", "rt_input_ms": 1.0, "rt_candidates_ms": 9.0, "rt_ms": 10.0,
            "server_input_ms": 1.0, "server_candidates_ms": 8.0, "server_ms": 9.0,
            "stages": {"akkc_call_ms": 6.0, "akkc_lattice_ms": 2.0}, "counters": {},
            "input_stages": {}, "input_counters": {}, "zenzai": "on",
        }
        table = diag.layer_table(missing)
        self.assertAlmostEqual(table[diag.LAYER_BODY], 3.0)
        self.assertIsNone(table[diag.LAYER_NEURAL])
        self.assertIsNone(table[diag.LAYER_CPU])
        self.assertIsNone(table[diag.LAYER_WAIT])

        unmeasured = dict(missing, stages={
            "akkc_call_ms": 6.0, "akkc_lattice_ms": 2.0, "llama_api_ms": 2.0}, counters={"llama_wait_measured": 0})
        table = diag.layer_table(unmeasured)
        self.assertAlmostEqual(table[diag.LAYER_NEURAL], 2.0)
        self.assertIsNone(table[diag.LAYER_CPU])
        self.assertIsNone(table[diag.LAYER_WAIT])

        legacy = {"rt_ms": 10.0, "server_ms": 7.0, "candidate_ms": 4.0, "inference_ms": 1.0, "zenzai": "on"}
        self.assertAlmostEqual(diag.layer_table(legacy)[diag.LAYER_COMM], 3.0)
        self.assertEqual(diag.layer_growth(legacy, None), ("通信・起床", 3.0))


class FinalsOfTests(unittest.TestCase):
    """@brief finals_ofがstartupの学習OFFセッションのみを照合に使用することのテスト"""

    def test_finals_of_only_uses_startup_sessions(self):
        """@brief idle・commit・学習ONのセッションを除き、別のvariantも混ぜない"""
        def session(kind, finals, variant="", learning=False):
            return types.SimpleNamespace(
                name=kind, device="GPU", model_label="m", variant=variant, kind=kind,
                learning=learning, finals=finals, records=[])

        startup = session("startup", {"あ": "亜", "い": "伊", ("う", "左", "右"): "宇"})
        idle = session("idle", {"あ": "違う", "え": "絵"})
        commit = session("commit", {"お": "尾"}, learning=True)
        learning_startup = session("startup", {"か": "蚊"}, learning=True)
        fusion = session("fusion", {"き": "木"}, variant="fusion_off")
        ctx = types.SimpleNamespace(sessions=[startup, idle, commit, learning_startup, fusion])
        self.assertEqual(diag.finals_of(ctx, "m", "GPU"), {
            "あ": "亜", "い": "伊", ("う", "左", "右"): "宇"})
        self.assertEqual(diag.finals_of(ctx, "m", "GPU", "fusion_off"), {"き": "木"})
        self.assertEqual(diag.finals_of(ctx, "m", "CPU"), {})


class CorrectionFilesTests(unittest.TestCase):
    """@brief 訂正履歴の状態ファイルの列挙を検査する"""

    def test_correction_files_lists_only_checkpoint_states(self):
        """@brief 訂正ごとの状態のみを数え、最新の状態・索引・旧形式は数えない"""
        with tempfile.TemporaryDirectory() as root:
            memory = os.path.join(root, "state", "hazkey-community", "memory")
            history = os.path.join(memory, "nagamochi-history-v2", "model", "hazkey-llama-state-v1")
            expected = os.path.join(history, "checkpoints", "1.bin")
            for path in (expected, os.path.join(history, "checkpoints", "index-v1.plist"),
                         os.path.join(history, "state.bin"),
                         os.path.join(memory, "nagamochi-corrections-v1", "model", "old.bin")):
                os.makedirs(os.path.dirname(path), exist_ok=True)
                with open(path, "wb"):
                    pass
            session = types.SimpleNamespace(server=types.SimpleNamespace(root=root))
            self.assertEqual(diag.correction_files(session), {expected})


class ScriptReviewRegressionTests(unittest.TestCase):
    """@brief レビュー指摘 (D-1〜D-9・B-03) に対する回帰テスト"""

    def test_layer_groups_and_bandwidth_exclude_non_baseline_records(self):
        """@brief warmup・contention・+セッションと、実効帯域の変種セッションを除外する"""
        def rec(session, test, phase="convert", device="Vulkan1", model="m"):
            return {
                "session": session, "test": test, "phase": phase, "device": device, "model": model,
                "rt_input_ms": 0.0, "rt_candidates_ms": 10.0, "rt_ms": 10.0,
                "server_input_ms": 0.0, "server_candidates_ms": 9.0, "server_ms": 9.0,
                "stages": {"akkc_call_ms": 8.0, "llama_api_ms": 5.0, "llama_wait_ms": 2.0,
                           "llama_gpu_span_ms": 2.0, "llama_compute_ms": 2.0},
                "counters": {"zenzai_inference_count": 1, "zenzai_fed_tokens": 1, "llama_ubatch_count": 1,
                             "llama_gpu_spans_missing": 0, "llama_cpu_split_count": 0, "llama_wait_measured": 1},
                "input_stages": {}, "input_counters": {}, "zenzai": "on",
            }

        normal_s = "Vulkan1 / m / 止めた後の1打鍵目"
        fusion_s = "Vulkan1 / m / 融合OFFの照合"
        records = [
            rec(normal_s, "idle"),
            rec(normal_s, "warmup"),
            rec("Vulkan1 / m / CPU競合", "contention"),
            rec("Vulkan1 / m / 止めた後の1打鍵目 + keepalive", "idle"),
            rec("Vulkan1 / m / 止めた後の1打鍵目 + 演算時間の計測", "idle"),
            rec(fusion_s, "fusion_check"),
        ]
        groups = diag._layer_groups(records)
        self.assertEqual(list(groups.keys()), [(normal_s, "通常変換"), (fusion_s, "通常変換")])
        self.assertEqual(len(groups[(normal_s, "通常変換")]), 1)

        s_normal = types.SimpleNamespace(
            name=normal_s, device="Vulkan1", model_label="m", variant="", env={},
            analysis={"offloaded_layers": [{"offloaded": 13, "total": 13}]})
        s_fusion = types.SimpleNamespace(
            name=fusion_s, device="Vulkan1", model_label="m", variant="fusion_off",
            env={"GGML_VK_DISABLE_FUSION": "1"},
            analysis={"offloaded_layers": [{"offloaded": 13, "total": 13}]})
        ctx = types.SimpleNamespace(
            sessions=[s_normal, s_fusion],
            gguf={"m": {"total_bytes": 1000, "token_embd_bytes": 200, "tied_output": False}},
        )
        lines = []
        diag.report_layers(ctx, records, lines)
        bw_section = "\n".join(lines).split("### 実効帯域 (参考値)", 1)[1]
        self.assertIn("| 構成 | 打鍵 | 1 ubatchあたりのトークン数 | 中央値[GB/s] | 最小[GB/s] | 最大[GB/s] |", bw_section)
        self.assertIn("| Vulkan1 / m | 1 | 1.0 |", bw_section)

    def test_effective_bandwidth_eligibility_and_tokens_per_ubatch(self):
        """@brief fed>inferenceとcpu_split==ubatchを対象にし、cpu_split>ubatchと一部オフロードを除外する"""
        gguf = {"total_bytes": 1000, "token_embd_bytes": 200, "tied_output": False}
        offloaded = [{"offloaded": 13, "total": 13}]
        gpu_rec = {
            "session": "Vulkan1 / m / 止めた後の1打鍵目", "test": "idle", "phase": "convert",
            "device": "Vulkan1", "model": "m",
            "rt_input_ms": 0.0, "rt_candidates_ms": 10.0, "rt_ms": 10.0,
            "server_input_ms": 0.0, "server_candidates_ms": 9.0, "server_ms": 9.0,
            "stages": {"akkc_call_ms": 8.0, "llama_api_ms": 5.0, "llama_wait_ms": 2.0,
                       "llama_gpu_span_ms": 2.0},
            "counters": {"zenzai_inference_count": 2, "zenzai_fed_tokens": 10, "llama_ubatch_count": 2,
                         "llama_gpu_spans_missing": 0, "llama_cpu_split_count": 2, "llama_wait_measured": 1},
            "input_stages": {}, "input_counters": {}, "zenzai": "on",
        }
        # fed > inference_countかつcpu_split_count == ubatch_countは対象
        self.assertAlmostEqual(diag.effective_bandwidth(gpu_rec, gguf, offloaded), 0.0008)
        # cpu_split_count > ubatch_countは対象外
        too_many_splits = dict(gpu_rec, counters=dict(gpu_rec["counters"], llama_cpu_split_count=3))
        self.assertIsNone(diag.effective_bandwidth(too_many_splits, gguf, offloaded))
        # 一部のみオフロードは対象外
        partial = [{"offloaded": 12, "total": 13}]
        self.assertIsNone(diag.effective_bandwidth(gpu_rec, gguf, partial))
        # 重みの一部のみを読むzenz-v3.5は対象外
        self.assertIsNone(diag.effective_bandwidth(gpu_rec, dict(gguf, architecture="zenz-hc4"), offloaded))
        # 実効帯域の表に1 ubatchあたりのトークン数 (10 / 2 = 5.0) が出る
        session = types.SimpleNamespace(
            name=gpu_rec["session"], device="Vulkan1", model_label="m", variant="", env={},
            analysis={"offloaded_layers": offloaded})
        ctx = types.SimpleNamespace(sessions=[session], gguf={"m": gguf})
        lines = []
        diag.report_layers(ctx, [gpu_rec], lines)
        bw_section = "\n".join(lines).split("### 実効帯域 (参考値)", 1)[1]
        self.assertIn("| Vulkan1 / m | 1 | 5.0 |", bw_section)

    def test_layer_table_marks_missing_aux_llama_without_zenzai(self):
        """@brief zenzaiが無い補助RPCでaux_llamaが欠測の場合にL4〜L6をNoneにし、待機欠測はL5〜L6をNoneにする"""
        aux_missing = {
            "phase": "first", "rt_input_ms": 4.0, "rt_candidates_ms": 6.0, "rt_ms": 10.0,
            "server_input_ms": 3.5, "server_candidates_ms": 5.5, "server_ms": 9.0,
            "stages": {"akkc_call_ms": 4.0, "akkc_lattice_ms": 1.0,
                       "llama_api_ms": 2.0, "llama_wait_ms": 1.0},
            "counters": {"llama_wait_measured": 1},
            "input_stages": {"aux_akkc_call_ms": 2.0, "aux_zenzai_inference_ms": 0.0},
            "input_counters": {},
            "zenzai": "on", "input_zenzai": None,
        }
        table = diag.layer_table(aux_missing)
        self.assertAlmostEqual(table[diag.LAYER_BODY], 3.0)
        self.assertIsNone(table[diag.LAYER_NEURAL])
        self.assertIsNone(table[diag.LAYER_CPU])
        self.assertIsNone(table[diag.LAYER_WAIT])

        # aux_llama_wait_measuredが0で省略され、aux_llama_wait_msが無い場合も待機欠測と判定する
        aux_wait_missing = dict(
            aux_missing,
            input_stages={"aux_akkc_call_ms": 2.0, "aux_zenzai_inference_ms": 1.0, "aux_llama_api_ms": 1.0},
            input_counters={},
        )
        wait_table = diag.layer_table(aux_wait_missing)
        self.assertAlmostEqual(wait_table[diag.LAYER_NEURAL], 2.0)
        self.assertIsNone(wait_table[diag.LAYER_CPU])
        self.assertIsNone(wait_table[diag.LAYER_WAIT])

    def test_allocate_readings_picks_left_and_right_contexts(self):
        """@brief 文脈付きの読みは左文脈と右文脈から未使用のものを1件ずつ選ぶ"""
        Reading = diag.nc.Reading
        readings = [
            Reading("あ", "", ""), Reading("い", "", ""),
            Reading("しかい", "歯が痛いので、", ""),
            Reading("こうか", "薬を飲んだら、", ""),
            Reading("しかい", "", "が良くなった。"),
            Reading("かんしょう", "", "に浸る。"),
        ]
        pool = diag.allocate_readings(readings, quick=True)
        picked = pool["startup1"]
        self.assertEqual(len([r for r in picked if r.left]), 1)
        self.assertEqual(len([r for r in picked if r.right]), 1)
        self.assertEqual(len({r.reading for r in picked}), len(picked))

    def test_l2_breakdown_excludes_akkc_and_hints_skip_parent_stage(self):
        """@brief L2内訳はAKKCの呼び出しを除き、重複時は引かずに注記し、手掛かりは親段階を選ばない"""
        record = {
            "session": "CPU / m / 止めた後の1打鍵目", "device": "CPU", "model": "m",
            "test": "idle", "phase": "first", "gap": 0.06,
            "rt_input_ms": 5.0, "rt_candidates_ms": 10.0, "rt_ms": 15.0,
            "server_input_ms": 5.0, "server_candidates_ms": 10.0, "server_ms": 15.0,
            "inference_count": 1, "compiles": 0, "stack_trial": False,
            "stages": {"main_conversion_ms": 8.0, "akkc_call_ms": 7.5,
                       "typo_correction_ms": 2.0, "aux_akkc_call_ms": 1.2,
                       "learning_annotation_ms": 0.0, "special_candidates_ms": 0.0,
                       "exact_match_ms": 0.0, "user_dictionary_reload_ms": 1.1,
                       "llama_api_ms": 1.0, "llama_wait_ms": 0.0},
            "counters": {"llama_wait_measured": 1},
            "input_stages": {"commit_settle_ms": 3.0, "aux_akkc_call_ms": 1.0},
            "input_counters": {},
            "zenzai": "on", "input_zenzai": None,
        }
        self.assertAlmostEqual(diag._l2_stage_value(record, "main_conversion_ms")[0], 0.5)
        self.assertEqual(diag._l2_stage_value(record, "typo_correction_ms"), (0.8, False))
        self.assertEqual(diag._l2_stage_value(record, "commit_settle_ms"), (2.0, False))

        overlap = dict(
            record,
            stages={"typo_correction_ms": 2.0, "commit_settle_ms": 1.0, "aux_akkc_call_ms": 1.5},
            input_stages={},
        )
        self.assertEqual(diag._l2_stage_value(overlap, "typo_correction_ms"), (2.0, True))
        self.assertEqual(diag._l2_stage_value(overlap, "commit_settle_ms"), (1.0, True))
        self.assertEqual(diag._l2_stage_cell([overlap], "typo_correction_ms"), "2.0 (参考・重複あり)")

        ctx = types.SimpleNamespace(
            device_info={},
            sessions=[types.SimpleNamespace(name=record["session"], device="CPU", model_label="m",
                                            variant="", env={}, analysis={})],
            gguf={},
        )
        layer_lines = []
        diag.report_layers(ctx, [record], layer_lines)
        joined_layers = "\n".join(layer_lines)
        self.assertIn("(語の照合と状態の復元) はllama.cppの時間を含む参考値です。", joined_layers)
        self.assertIn("本体の変換 (AKKCの外)", joined_layers)
        self.assertIn("誤字訂正 (AKKCの外)", joined_layers)
        self.assertIn("確定の反映 (AKKCの外)", joined_layers)

        hint_lines = []
        diag.report_hints(ctx, [record], hint_lines)
        joined_hints = "\n".join(hint_lines)
        self.assertIn("最大の段階確定の反映 (AKKCの外) 2.000ms", joined_hints)

    def test_layer_eps_consistency_zenzai_off_and_follow_invalid(self):
        """@brief LAYER_EPSの整合・Zenzai OFFのL4表示・followの不正表示と根拠の小数3桁を確かめる"""
        tiny_neg = {
            "session": "s", "phase": "convert",
            "rt_input_ms": 0.0, "rt_candidates_ms": 5.0, "rt_ms": 5.0,
            "server_input_ms": 0.0, "server_candidates_ms": 5.0, "server_ms": 5.0,
            "stages": {"akkc_call_ms": 5.0, "akkc_lattice_ms": 5.0 + diag.LAYER_EPS / 2},
            "counters": {}, "input_stages": {}, "input_counters": {}, "zenzai": "off",
        }
        self.assertEqual(diag.layer_invalid_names(tiny_neg), set())

        off_rec = {
            "session": "CPU / off / 止めた後の1打鍵目", "device": "CPU", "model": "off",
            "test": "idle", "phase": "first", "gap": 0.06,
            "rt_input_ms": 1.0, "rt_candidates_ms": 9.0, "rt_ms": 10.0,
            "server_input_ms": 1.0, "server_candidates_ms": 8.0, "server_ms": 9.0,
            "inference_count": 1, "compiles": 0, "stack_trial": False,
            "stages": {"akkc_call_ms": 7.0, "akkc_lattice_ms": 1.0},
            "counters": {}, "input_stages": {}, "input_counters": {}, "zenzai": "off",
        }
        self.assertEqual(diag._layer_row([off_rec], diag.LAYER_NEURAL), "6.0")
        self.assertAlmostEqual(diag._median_layer([off_rec], diag.LAYER_NEURAL), 6.0)
        ctx = types.SimpleNamespace(device_info={}, sessions=[], gguf={})
        hint_lines = []
        diag.report_hints(ctx, [off_rec], hint_lines)
        self.assertIn("最も長い層 : AKKCその他 6.0ms (60%)", "\n".join(hint_lines))

        bad_rec = dict(off_rec, stages={"akkc_call_ms": 5.0, "akkc_lattice_ms": 7.0})
        bad_hints = []
        diag.report_hints(ctx, [bad_rec], bad_hints)
        self.assertIn("AKKCその他=-2.000ms", "\n".join(bad_hints))

        follow_event = {
            "type": "getCandidates", "total_ms": 5.0, "zenzai": "off",
            "stages": {"akkc_call_ms": 5.0, "akkc_lattice_ms": 7.0},
            "counters": {},
        }
        power = types.SimpleNamespace(window=lambda start, end: {})
        follow_md = diag.build_follow_report([{"t": 1.0, "wall": 1000.0, "event": follow_event}], [], power, None)
        self.assertIn("| 不正 |", follow_md)
        self.assertIn("検査の違反", follow_md)
        self.assertIn("AKKCその他=-2.000", follow_md)
        self.assertNotIn("読みの長さごと", follow_md)

        long_events = [
            {"t": 1.0 + i, "wall": 1000.0 + i, "event": {
                "type": "getCandidates", "total_ms": total, "stages": {},
                "counters": {"akkc_reading_length": length, "zenzai_draft_count": 3,
                             "zenzai_inference_count": 2, "akkc_constraint_give_up_count": 1}}}
            for i, (length, total) in enumerate([(24, 4.0), (25, 10.0), (49, 10.0)])]
        long_md = diag.build_follow_report(long_events, [], power, None)
        self.assertIn("| 0〜24 | 1 | 4.0 | 4.0 | 4.0 | 3.0 | 2.0 | 1 |", long_md)
        self.assertIn("| 25〜49 | 2 | 10.0 | 10.0 | 10.0 | 3.0 | 2.0 | 2 |", long_md)

    def test_follow_excludes_background_work(self):
        """@brief 要求の合間の先読みと積み直しは、件数・直前からの間隔・遅かった要求に含めない"""
        events = [{"t": t, "wall": 1000.0 + t, "event": {"type": kind, "total_ms": total, "stages": {}, "counters": {}}}
                  for t, kind, total in ((1.0, "getCandidates", 5.0), (1.1, "prepareReadingState", 90.0),
                                         (2.0, "rebuildNagamochiHistory", 80.0), (4.0, "inputChar", 1.0))]
        power = types.SimpleNamespace(window=lambda start, end: {})
        report = diag.build_follow_report(events, [], power, None)
        self.assertIn("- 要求の件数 : 2 (ほかに要求の合間の先読み 1件・訂正履歴の積み直し 1件)", report)
        self.assertIn("| prepareReadingState | 1 | 90.0 |", report)
        self.assertIn("| 0〜0.5 | 0 |", report)
        self.assertIn("| 2〜5 | 1 | 1.0 |", report)
        slowest = report.split("## 遅かった20件", 1)[1]
        self.assertNotIn("prepareReadingState", slowest)
        self.assertNotIn("rebuildNagamochiHistory", slowest)

    def test_l5_breakdown_subtracts_wait_and_handles_missing_wait(self):
        """@brief L5内訳は待機を除いた時間を表示し、待機欠測は「-」にする"""
        rec_ok = {
            "session": "Vulkan1 / m / 止めた後の1打鍵目", "device": "Vulkan1", "model": "m",
            "test": "idle", "phase": "first", "gap": 0.06,
            "rt_input_ms": 0.0, "rt_candidates_ms": 10.0, "rt_ms": 10.0,
            "server_input_ms": 0.0, "server_candidates_ms": 10.0, "server_ms": 10.0,
            "inference_count": 1, "compiles": 0, "stack_trial": False,
            "stages": {"akkc_call_ms": 10.0, "llama_api_ms": 8.0, "llama_wait_ms": 5.0,
                       "llama_compute_ms": 7.0, "llama_wait_compute_ms": 4.5,
                       "llama_other_ms": 1.0, "llama_wait_other_ms": 0.5,
                       "llama_cpu_split_ms": 0.4, "llama_memory_op_ms": 0.2},
            "counters": {"llama_wait_measured": 1},
            "input_stages": {}, "input_counters": {}, "zenzai": "on",
        }
        rec_missing = dict(rec_ok, counters={"llama_wait_measured": 0})
        self.assertAlmostEqual(diag._llama_cpu_phase_value(rec_ok, "compute"), 2.5)
        self.assertAlmostEqual(diag._llama_cpu_phase_value(rec_ok, "other"), 0.5)
        self.assertIsNone(diag._llama_cpu_phase_value(rec_missing, "compute"))
        ctx = types.SimpleNamespace(device_info={}, sessions=[], gguf={})
        lines = []
        diag.report_layers(ctx, [rec_ok], lines)
        joined = "\n".join(lines)
        self.assertIn("「CPU split」はcomputeの一部 (内数) です。", joined)
        self.assertIn("| 2.5 |", joined)

        lines_missing = []
        diag.report_layers(ctx, [rec_missing], lines_missing)
        self.assertIn("| - | - | - | - | - | - | - | - | - | - | - | 0.4 | 0.2 | - |", "\n".join(lines_missing))

    def test_report_hints_falls_back_to_nvml_clock_during_mhz(self):
        """@brief AMD/Intelのクロックが無い場合はNVMLのgpu.clock_during_mhzを代替に使用する"""
        rec = {
            "session": "Vulkan0 / m / 止めた後の1打鍵目", "device": "Vulkan0", "model": "m",
            "test": "idle", "phase": "first", "gap": 0.06,
            "rt_input_ms": 0.0, "rt_candidates_ms": 10.0, "rt_ms": 10.0,
            "server_input_ms": 0.0, "server_candidates_ms": 10.0, "server_ms": 10.0,
            "inference_count": 1, "compiles": 0, "stack_trial": False,
            "stages": {"akkc_call_ms": 10.0, "llama_api_ms": 10.0, "llama_wait_ms": 8.0},
            "counters": {"llama_wait_measured": 1},
            "gpu": {"clock_during_mhz": [200, 1200]},
            "input_stages": {}, "input_counters": {}, "zenzai": "on",
        }
        ctx = types.SimpleNamespace(device_info={}, sessions=[])
        lines = []
        diag.report_hints(ctx, [rec], lines)
        joined = "\n".join(lines)
        self.assertIn("起床・低クロック", joined)
        self.assertIn("200-1200MHz", joined)


if __name__ == "__main__":
    unittest.main()
