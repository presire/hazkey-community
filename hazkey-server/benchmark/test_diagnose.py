#!/usr/bin/env python3
"""
@file test_diagnose.py
@brief neural_diagnose.pyのデバイス特定・GPU状態取得・ログ解析・遅延要因判定を検査する

サーバやGPUを使用せずに、擬似sysfsとログ文字列のみで検証する

使用方法: python3 -m unittest discover -s hazkey-server/benchmark -p 'test_*.py' -v
終了コード: 0 = 全て成功、1 = 失敗またはエラーがある
"""

import os
import sys
import tempfile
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
ggml_vulkan: 0 = AMD Radeon Graphics (RADV RAPHAEL_MENDOCINO) (radv) | uma: 1 | fp16: 1 | matrix cores: none
ggml_vulkan: 1 = AMD Radeon RX 550 Series (RADV POLARIS11) (radv) | uma: 0 | fp16: 0 | matrix cores: none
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


if __name__ == "__main__":
    unittest.main()
