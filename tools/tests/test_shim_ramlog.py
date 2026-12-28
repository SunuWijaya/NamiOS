#!/usr/bin/env python3
"""Host unit tests for SYS-51: FDT /reserved-memory + /memreserve/ ramlog allocator,
ADT handoff patching (shim/adt.c + shim/ramlog.c), and FDT PMIC PON / PSCI discovery.

Compiles shim/fdt.c, shim/adt.c, and shim/ramlog.c directly on the host with
`-O2 -Wall -Wextra -Werror -DHOST_TEST` and exercises:
  1. Pixel 5 layout (synthetic + real ~/ios27-redfin-data/recon/krn22/fdt_ram_boot.dtb
     when present): both XNU boot and probe-only boot land on exact 0x27f200000 / 0x27f800000.
  2. Exynos / MediaTek top-of-DRAM TZ `/reserved-memory` carveout: shifts cleanly below TZ.
  3. FDT header `/memreserve/` carveout at top-of-DRAM: shifts cleanly below /memreserve/.
  4. Tight / unaligned top carveout: compact aligned fallback fits without overlapping TZ or pram.
  5. Fragmented RAM banks & runtime shim/DTB/initrd exclusions, plus split-bank fallback.
  6. No-space graceful disable (returns enabled=0, mirror=0, mailbox=0).
  7. FDT PMIC PON (`qcom,qpnp-power-on`) & PSCI (`hvc` vs `smc`, `/firmware/psci`, PSCI 0.1) discovery.
  8. Unaligned ADT `/chosen/nami-board` reads (+1/+3 byte offsets) and ADT ramlog patching
     roundtripped through tools/adt.py (both existing `klog_mirror` and newly inserted).
"""
from __future__ import annotations

import os
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
SHIM_DIR = REPO / "shim"
TOOLS_DIR = REPO / "tools"
sys.path.insert(0, str(TOOLS_DIR))

import adt  # noqa: E402
import mkadt  # noqa: E402

LIVE_REDFIN_DTB = Path.home() / "ios27-redfin-data/recon/krn22/fdt_ram_boot.dtb"

HARNESS_C = r"""
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "fdt.h"
#include "adt.h"
#include "ramlog.h"

static uint8_t *load_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return NULL; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return NULL; }
    uint8_t *buf = aligned_alloc(8, ((size_t)sz + 15) & ~15UL);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_len = (size_t)sz;
    return buf;
}

static int parse_u64_arg(const char *s, uint64_t *out) {
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 0);
    if (!end || *end != '\0') return 0;
    *out = (uint64_t)v;
    return 1;
}

static int cmd_fdt(int argc, char **argv) {
    if (argc < 3) return 2;
    size_t sz = 0;
    uint8_t *buf = load_file(argv[2], &sz);
    if (!buf) return 2;
    uintptr_t dtb = (uintptr_t)buf;

    uint64_t xnu_base = 0, xnu_size = 0;
    if (argc >= 5) {
        parse_u64_arg(argv[3], &xnu_base);
        parse_u64_arg(argv[4], &xnu_size);
    }

    struct fdt_mem_region mem[FDT_MAX_MEM_REGIONS];
    struct fdt_mem_region rsv[FDT_MAX_RESERVED_REGIONS];
    int n_mem = fdt_memory_ranges(dtb, mem, FDT_MAX_MEM_REGIONS);
    int n_rsv = fdt_reserved_ranges(dtb, rsv, FDT_MAX_RESERVED_REGIONS);

    struct fdt_pmic_pon_info pon;
    int has_pon = fdt_find_pmic_pon(dtb, &pon);

    struct fdt_psci_info psci;
    int has_psci = fdt_find_psci(dtb, &psci);

    uint64_t imem_pa = 0;
    int has_imem = fdt_find_compat_reg(dtb, "qcom,msm-imem-restart_reason", NULL, 0, &imem_pa, NULL);

    struct fdt_mem_region extra[3];
    int n_extra = 0;
    for (int i = 5; i + 1 < argc && n_extra < 3; i += 2) {
        uint64_t b = 0, s = 0;
        parse_u64_arg(argv[i], &b);
        parse_u64_arg(argv[i + 1], &s);
        extra[n_extra].base = b;
        extra[n_extra].size = s;
        n_extra++;
    }

    struct ramlog_placement pl;
    int ok = ramlog_select_regions(mem, n_mem, rsv, n_rsv, extra, n_extra, xnu_base, xnu_size, &pl);

    printf("n_mem=%d\n", n_mem);
    printf("n_rsv=%d\n", n_rsv);
    printf("pon=%d:sid=%u:base=%#x:ctl=%#x:ctl2=%#x:spare=%#x:sr=%d:hr=%d\n",
           has_pon, pon.sid, pon.base, pon.pshold_ctl, pon.pshold_ctl2,
           pon.spare_reg, pon.has_system_reset, pon.has_store_reason);
    printf("psci=%d:hvc=%d:reset_id=%#x\n", has_psci, psci.use_hvc, psci.sys_reset_id);
    printf("imem=%d:%#llx\n", has_imem, (unsigned long long)imem_pa);
    printf("ramlog_ok=%d\n", ok);
    printf("mirror=%#llx\n", (unsigned long long)pl.mirror_pa);
    printf("mailbox=%#llx\n", (unsigned long long)pl.mailbox_pa);
    free(buf);
    return 0;
}

static int cmd_adt_read(int argc, char **argv) {
    if (argc < 4) return 2;
    size_t sz = 0;
    uint8_t *raw = load_file(argv[2], &sz);
    if (!raw) return 2;
    unsigned align_off = (unsigned)strtoul(argv[3], NULL, 0);
    /* Intentionally copy into an unaligned buffer (+align_off) to test strict byte access. */
    uint8_t *buf = malloc(sz + align_off + 16);
    if (!buf) { free(raw); return 2; }
    memcpy(buf + align_off, raw, sz);
    uintptr_t a = (uintptr_t)(buf + align_off);

    uint64_t v64 = 0;
    uint32_t c0 = 0, c1 = 0;
    int has_imem = adt_board_u64(a, (uint32_t)sz, "qcom,imem-restart", &v64);
    printf("qcom,imem-restart=%d:%#llx\n", has_imem, (unsigned long long)v64);

    uint32_t cookie = 0;
    int has_cookie = adt_board_u32(a, (uint32_t)sz, "qcom,imem-restart-cookie", &cookie);
    printf("qcom,imem-restart-cookie=%d:%#x\n", has_cookie, cookie);

    int cells = adt_board_u32_cells(a, (uint32_t)sz, "pmic-pon-spare", &c0, &c1);
    printf("pmic-pon-spare=%d:%#x:%#x\n", cells, c0, c1);

    uint64_t km = 0;
    int has_km = adt_board_u64(a, (uint32_t)sz, "klog_mirror", &km);
    printf("klog_mirror=%d:%#llx\n", has_km, (unsigned long long)km);

    free(buf);
    free(raw);
    return 0;
}

static int cmd_adt_patch(int argc, char **argv) {
    if (argc < 7) return 2;
    size_t dtb_sz = 0, adt_sz = 0;
    uint8_t *dtb = load_file(argv[2], &dtb_sz);
    uint8_t *adt_in = load_file(argv[3], &adt_sz);
    if (!dtb || !adt_in) return 2;
    uint64_t xnu_base = 0, xnu_size = 0;
    parse_u64_arg(argv[5], &xnu_base);
    parse_u64_arg(argv[6], &xnu_size);

    struct fdt_mem_region mem[FDT_MAX_MEM_REGIONS];
    struct fdt_mem_region rsv[FDT_MAX_RESERVED_REGIONS];
    int n_mem = fdt_memory_ranges((uintptr_t)dtb, mem, FDT_MAX_MEM_REGIONS);
    int n_rsv = fdt_reserved_ranges((uintptr_t)dtb, rsv, FDT_MAX_RESERVED_REGIONS);

    int ok = ramlog_init(mem, n_mem, rsv, n_rsv, NULL, 0, xnu_base, xnu_size);

    uint32_t cap = (uint32_t)adt_sz + 4096U;
    uint8_t *buf = calloc(1, cap);
    if (!buf) return 2;
    memcpy(buf, adt_in, adt_sz);
    uint32_t cur_sz = (uint32_t)adt_sz;
    int patched = ramlog_patch_adt((uintptr_t)buf, &cur_sz, cap);

    FILE *out = fopen(argv[4], "wb");
    if (!out) { perror(argv[4]); return 2; }
    fwrite(buf, 1, cur_sz, out);
    fclose(out);

    printf("ramlog_ok=%d\n", ok);
    printf("patched=%d\n", patched);
    printf("mirror=%#llx\n", (unsigned long long)ramlog_mirror_pa());
    printf("mailbox=%#llx\n", (unsigned long long)ramlog_mailbox_pa());
    printf("old_size=%zu\n", adt_sz);
    printf("new_size=%u\n", cur_sz);

    free(buf);
    free(adt_in);
    free(dtb);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) return 1;
    if (strcmp(argv[1], "fdt") == 0) return cmd_fdt(argc, argv);
    if (strcmp(argv[1], "adt-read") == 0) return cmd_adt_read(argc, argv);
    if (strcmp(argv[1], "adt-patch") == 0) return cmd_adt_patch(argc, argv);
    return 1;
}
"""

REDFIN_SYNTH_DTS = r"""
/dts-v1/;
/ {
    model = "Google Inc. MSM sm7250 v2 Redfin PVT";
    compatible = "google,redfin-sm7250", "qcom,sm7250";
    #address-cells = <2>;
    #size-cells = <2>;

    psci {
        compatible = "arm,psci-1.0";
        method = "smc";
    };

    memory {
        device_type = "memory";
        /* Intentionally unsorted exactly like ABL's live Pixel 5 FDT */
        reg = <0x0 0x80000000 0x0 0x3bb00000
               0x1 0x80000000 0x1 0x00000000
               0x0 0xc0000000 0x0 0xc0000000>;
    };

    reserved-memory {
        #address-cells = <2>;
        #size-cells = <2>;
        ranges;
        hyp_region@80000000 { reg = <0x0 0x80000000 0x0 0x600000>; no-map; };
        cont_splash_region { reg = <0x0 0xa0000000 0x0 0x2300000>; };
        kregistry@c8000000 { reg = <0x0 0xc8000000 0x0 0x10000>; no-map; };
    };

    soc {
        #address-cells = <1>;
        #size-cells = <1>;
        ranges = <0x0 0x0 0x0 0xffffffff>;

        qcom,msm-imem@146ab000 {
            compatible = "qcom,msm-imem";
            reg = <0x146ab000 0x1000>;
            ranges = <0x0 0x146ab000 0x1000>;
            #address-cells = <1>;
            #size-cells = <1>;
            restart_reason@65c {
                compatible = "qcom,msm-imem-restart_reason";
                reg = <0x65c 0x4>;
            };
        };

        qcom,spmi@c440000 {
            compatible = "qcom,spmi-pmic-arb";
            reg = <0xc440000 0x1100 0xc600000 0x2000000 0xe600000 0x100000 0xe700000 0xa0000 0xc40a000 0x26000>;
            reg-names = "core", "chnls", "obsrvr", "intr", "cnfg";
            #address-cells = <2>;
            #size-cells = <0>;

            qcom,pm8150@0 {
                compatible = "qcom,spmi-pmic";
                reg = <0x0 0x0>;
                #address-cells = <2>;
                #size-cells = <0>;

                qcom,power-on@800 {
                    compatible = "qcom,qpnp-power-on";
                    reg = <0x800 0x100>;
                    qcom,system-reset;
                    qcom,store-hard-reset-reason;
                };
            };
        };
    };
};
"""

EXYNOS_TOP_TZ_DTS = r"""
/dts-v1/;
/ {
    model = "Synthetic Exynos 2400 with top-of-DRAM TZ/modem carveout";
    compatible = "samsung,exynos2400";
    #address-cells = <2>;
    #size-cells = <2>;

    firmware {
        psci {
            compatible = "arm,psci-1.0";
            method = "hvc";
        };
    };

    memory@100000000 {
        device_type = "memory";
        reg = <0x1 0x00000000 0x1 0x80000000>;
    };

    reserved-memory {
        #address-cells = <2>;
        #size-cells = <2>;
        ranges;
        tz_secure_top@270000000 {
            reg = <0x2 0x70000000 0x0 0x10000000>;
            no-map;
        };
    };
};
"""

MEMRESERVE_TOP_DTS = r"""
/dts-v1/;
/memreserve/ 0x0000000278000000 0x0000000008000000;
/ {
    model = "Synthetic MediaTek with /memreserve/ top carveout";
    compatible = "mediatek,mt6989";
    #address-cells = <2>;
    #size-cells = <2>;

    psci {
        compatible = "arm,psci-0.2";
        method = "smc";
    };

    memory@100000000 {
        device_type = "memory";
        reg = <0x1 0x00000000 0x1 0x80000000>;
    };
};
"""

TIGHT_UNALIGNED_DTS = r"""
/dts-v1/;
/ {
    model = "Synthetic tight unaligned top carveout";
    compatible = "test,tight";
    #address-cells = <2>;
    #size-cells = <2>;

    memory@100000000 {
        device_type = "memory";
        reg = <0x1 0x00000000 0x0 0x40000000>;
    };

    reserved-memory {
        #address-cells = <2>;
        #size-cells = <2>;
        ranges;
        /* Leaves [0x13f480000, 0x13fa00000) = 5.5 MiB above pram (0x13f400000..0x13f480000) */
        tz_top@13fa00000 {
            reg = <0x1 0x3fa00000 0x0 0x00600000>;
            no-map;
        };
    };
};
"""

FRAGMENTED_BANKS_DTS = r"""
/dts-v1/;
/ {
    model = "Synthetic fragmented DRAM banks";
    compatible = "test,fragmented";
    #address-cells = <2>;
    #size-cells = <2>;

    memory {
        device_type = "memory";
        /* 3 disjoint banks: low 64M, mid 16M, high 8M (high bank fully reserved!) */
        reg = <0x0 0x80000000 0x0 0x04000000
               0x1 0x00000000 0x0 0x01000000
               0x2 0x00000000 0x0 0x00800000>;
    };

    reserved-memory {
        #address-cells = <2>;
        #size-cells = <2>;
        ranges;
        high_tz@200000000 {
            reg = <0x2 0x00000000 0x0 0x00800000>;
            no-map;
        };
        mid_modem@100c00000 {
            reg = <0x1 0x00c00000 0x0 0x00400000>;
            no-map;
        };
    };
};
"""

SPLIT_FRAG_DTS = r"""
/dts-v1/;
/ {
    model = "Synthetic split-fragment bank layout";
    compatible = "test,split";
    #address-cells = <2>;
    #size-cells = <2>;

    memory {
        device_type = "memory";
        /* One tiny 64K hole and one exact 4M+16K hole: neither fits both together, split fits! */
        reg = <0x0 0x80000000 0x0 0x00010000
               0x1 0x00000000 0x0 0x00404000
               0x2 0x00000000 0x0 0x00400000>;
    };
};
"""

NO_SPACE_DTS = r"""
/dts-v1/;
/memreserve/ 0x0000000100000000 0x0000000004000000;
/ {
    model = "Synthetic zero-space board";
    compatible = "test,nospace";
    #address-cells = <2>;
    #size-cells = <2>;

    memory@100000000 {
        device_type = "memory";
        reg = <0x1 0x00000000 0x0 0x10000000>;
    };

    reserved-memory {
        #address-cells = <2>;
        #size-cells = <2>;
        ranges;
        /* Only 2 MiB left at 0x10fe00000..0x110000000 (covered by top 4 MiB guard) */
        big_rsv@104000000 {
            reg = <0x1 0x04000000 0x0 0x0be00000>;
            no-map;
        };
    };
};
"""


def compile_dts(dts_text: str, out_dtb: Path) -> Path:
    r = subprocess.run(
        ["dtc", "-I", "dts", "-O", "dtb", "-Wno-unit_address_vs_reg", "-o", str(out_dtb)],
        input=dts_text,
        text=True,
        capture_output=True,
    )
    if r.returncode != 0:
        raise RuntimeError(f"dtc failed:\n{r.stderr}")
    return out_dtb


def parse_kv(text: str) -> dict[str, str]:
    out = {}
    for line in text.strip().splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            out[k.strip()] = v.strip()
    return out


class TestShimRamlogAndRestart(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._td = tempfile.TemporaryDirectory(prefix="shim-ramlog-test-")
        cls.tmp = Path(cls._td.name)
        harness_c = cls.tmp / "harness.c"
        cls.harness = cls.tmp / "harness"
        harness_c.write_text(HARNESS_C)
        subprocess.run(
            [
                "cc", "-O2", "-Wall", "-Wextra", "-Werror", "-DHOST_TEST",
                "-I", str(SHIM_DIR),
                str(harness_c),
                str(SHIM_DIR / "fdt.c"),
                str(SHIM_DIR / "adt.c"),
                str(SHIM_DIR / "ramlog.c"),
                "-o", str(cls.harness),
            ],
            check=True,
        )

    @classmethod
    def tearDownClass(cls) -> None:
        cls._td.cleanup()

    def run_h(self, *args: str) -> dict[str, str]:
        r = subprocess.run([str(self.harness), *args], text=True, capture_output=True, check=True)
        return parse_kv(r.stdout)

    def test_pixel5_exact_addresses_and_pon_discovery(self) -> None:
        dtb = compile_dts(REDFIN_SYNTH_DTS, self.tmp / "redfin.dtb")
        # 1. With XNU payload (exact Pixel 5 dram-base/dram-size)
        got = self.run_h("fdt", str(dtb), "0x100000000", "0x17ec00000")
        self.assertEqual(got["ramlog_ok"], "1")
        self.assertEqual(got["mirror"], "0x27f200000")
        self.assertEqual(got["mailbox"], "0x27f800000")
        self.assertEqual(got["pon"], "1:sid=0:base=0x800:ctl=0x85a:ctl2=0x85b:spare=0x88f:sr=1:hr=1")
        self.assertEqual(got["psci"], "1:hvc=0:reset_id=0")
        self.assertEqual(got["imem"], "1:0x146ab65c")

        # 2. Probe-only boot (xnu_size = 0) must land on the EXACT same Pixel 5 addresses
        got_probe = self.run_h("fdt", str(dtb), "0", "0")
        self.assertEqual(got_probe["ramlog_ok"], "1")
        self.assertEqual(got_probe["mirror"], "0x27f200000")
        self.assertEqual(got_probe["mailbox"], "0x27f800000")

    def test_real_live_pixel5_fdt_when_present(self) -> None:
        if not LIVE_REDFIN_DTB.is_file():
            self.skipTest(f"{LIVE_REDFIN_DTB} not present on host")
        got = self.run_h(
            "fdt", str(LIVE_REDFIN_DTB),
            "0x100000000", "0x17ec00000",
            "0xa7e80000", "0x100000",     # shim
            "0xae280000", "0xb0000",      # dtb
            "0xafe00000", "0x3100000",    # initrd
        )
        self.assertGreaterEqual(int(got["n_rsv"]), 20)
        self.assertEqual(got["ramlog_ok"], "1")
        self.assertEqual(got["mirror"], "0x27f200000")
        self.assertEqual(got["mailbox"], "0x27f800000")
        self.assertEqual(got["pon"], "1:sid=0:base=0x800:ctl=0x85a:ctl2=0x85b:spare=0x88f:sr=1:hr=1")
        self.assertEqual(got["psci"], "1:hvc=0:reset_id=0")
        self.assertEqual(got["imem"], "1:0x146ab65c")

    def test_exynos_top_tz_carveout_shifts_below(self) -> None:
        dtb = compile_dts(EXYNOS_TOP_TZ_DTS, self.tmp / "exynos_tz.dtb")
        got = self.run_h("fdt", str(dtb), "0x100000000", "0x160000000")
        self.assertEqual(got["ramlog_ok"], "1")
        mir = int(got["mirror"], 16)
        mb = int(got["mailbox"], 16)
        # Must shift cleanly below 0x270000000 TZ carveout and above XNU+pram (0x260480000)
        self.assertEqual(mir, 0x26F600000)
        self.assertEqual(mb, 0x26FC00000)
        self.assertLessEqual(mir + 0x401000, 0x270000000)
        self.assertLessEqual(mb + 0x1000, 0x270000000)
        self.assertGreaterEqual(mir, 0x260480000)
        # Non-Qualcomm board: zero PON, zero IMEM, HVC PSCI discovered under /firmware/psci
        self.assertEqual(got["pon"], "0:sid=0:base=0:ctl=0:ctl2=0:spare=0:sr=0:hr=0")
        self.assertEqual(got["imem"], "0:0")
        self.assertEqual(got["psci"], "1:hvc=1:reset_id=0")

    def test_memreserve_top_carveout_respected(self) -> None:
        dtb = compile_dts(MEMRESERVE_TOP_DTS, self.tmp / "memreserve.dtb")
        got = self.run_h("fdt", str(dtb), "0x100000000", "0x170000000")
        self.assertEqual(got["n_rsv"], "1")
        self.assertEqual(got["ramlog_ok"], "1")
        mir = int(got["mirror"], 16)
        mb = int(got["mailbox"], 16)
        self.assertEqual(mir, 0x277600000)
        self.assertEqual(mb, 0x277C00000)
        self.assertLessEqual(mb + 0x1000, 0x278000000)

    def test_tight_unaligned_carveout_compact_fallback(self) -> None:
        dtb = compile_dts(TIGHT_UNALIGNED_DTS, self.tmp / "tight.dtb")
        # XNU = 0x100000000..0x13f000000, pram = 0x13f400000..0x13f480000, TZ = 0x13fa00000..0x140000000
        # Free gap = [0x13f480000, 0x13fa00000) = 5.5 MiB (< 10 MiB canonical, >= 4 MiB + 32 KiB compact)
        got = self.run_h("fdt", str(dtb), "0x100000000", "0x3f000000")
        self.assertEqual(got["ramlog_ok"], "1")
        mir = int(got["mirror"], 16)
        mb = int(got["mailbox"], 16)
        self.assertGreaterEqual(mir, 0x13F480000)
        self.assertLessEqual(mir + 0x401000, mb)
        self.assertLessEqual(mb + 0x1000, 0x13FA00000)
        self.assertEqual(mir & 0x3FFF, 0)
        self.assertEqual(mb & 0x3FFF, 0)

    def test_fragmented_banks_and_runtime_exclusions(self) -> None:
        dtb = compile_dts(FRAGMENTED_BANKS_DTS, self.tmp / "frag.dtb")
        # High bank [0x200000000..0x200800000) is fully reserved.
        # Mid bank has [0x100000000..0x100c00000) = 12 MiB free -> canonical 10 MiB window fits!
        got = self.run_h("fdt", str(dtb), "0", "0")
        self.assertEqual(got["ramlog_ok"], "1")
        mir = int(got["mirror"], 16)
        mb = int(got["mailbox"], 16)
        self.assertEqual(mir, 0x100200000)
        self.assertEqual(mb, 0x100800000)

        # Now exclude mid bank via runtime initrd exclusion -> must descend into low bank [0x80000000..0x84000000)
        got2 = self.run_h("fdt", str(dtb), "0", "0", "0x100000000", "0x00c00000")
        self.assertEqual(got2["ramlog_ok"], "1")
        mir2 = int(got2["mirror"], 16)
        mb2 = int(got2["mailbox"], 16)
        self.assertEqual(mir2, 0x83600000)
        self.assertEqual(mb2, 0x83C00000)

    def test_split_fragment_fallback(self) -> None:
        dtb = compile_dts(SPLIT_FRAG_DTS, self.tmp / "split.dtb")
        # Top bank 0x200000000..0x200400000 is consumed by top 4 MiB guard.
        # Mid bank 0x100000000..0x100404000 fits ONLY mirror (4 MiB + 16 KiB).
        # Low bank 0x80000000..0x80010000 fits mailbox (4 KiB).
        got = self.run_h("fdt", str(dtb), "0", "0")
        self.assertEqual(got["ramlog_ok"], "1")
        self.assertEqual(int(got["mirror"], 16), 0x100000000)
        self.assertEqual(int(got["mailbox"], 16), 0x8000C000)

    def test_no_space_graceful_disable(self) -> None:
        dtb = compile_dts(NO_SPACE_DTS, self.tmp / "nospace.dtb")
        got = self.run_h("fdt", str(dtb), "0", "0")
        self.assertEqual(got["ramlog_ok"], "0")
        self.assertEqual(got["mirror"], "0")
        self.assertEqual(got["mailbox"], "0")

    def test_unaligned_adt_reads(self) -> None:
        # Build a QEMU ADT and inject custom restart/PON board properties
        root = mkadt.build(qemu=True, qemu_cpus=4)
        chosen = next(c for c in root.children if c.name == "chosen")
        board = next(c for c in chosen.children if c.name == "nami-board")
        board.props.append(("qcom,imem-restart", 0, struct.pack("<Q", 0x146AB65C)))
        board.props.append(("qcom,imem-restart-cookie", 0, struct.pack("<I", 0x77665501)))
        board.props.append(("pmic-pon-spare", 0, struct.pack("<II", 2, 0x88F)))
        adt_path = self.tmp / "unaligned.adt"
        adt_path.write_bytes(adt.serialize(root))

        for off in ("0", "1", "3"):
            got = self.run_h("adt-read", str(adt_path), off)
            self.assertEqual(got["qcom,imem-restart"], "1:0x146ab65c")
            self.assertEqual(got["qcom,imem-restart-cookie"], "1:0x77665501")
            self.assertEqual(got["pmic-pon-spare"], "2:0x2:0x88f")
            self.assertEqual(got["klog_mirror"], "0:0")

    def test_adt_ramlog_patching_roundtrip(self) -> None:
        # Case A: QEMU ADT (no existing klog_mirror) + Exynos top TZ carveout -> inserts props cleanly
        dtb_tz = compile_dts(EXYNOS_TOP_TZ_DTS, self.tmp / "patch_tz.dtb")
        qemu_adt = self.tmp / "qemu_in.adt"
        qemu_out = self.tmp / "qemu_out.adt"
        qemu_adt.write_bytes(adt.serialize(mkadt.build(qemu=True, qemu_cpus=4)))
        got = self.run_h("adt-patch", str(dtb_tz), str(qemu_adt), str(qemu_out), "0x100000000", "0x160000000")
        self.assertEqual(got["ramlog_ok"], "1")
        self.assertEqual(got["patched"], "1")
        self.assertEqual(int(got["mirror"], 16), 0x26F600000)
        self.assertEqual(int(got["mailbox"], 16), 0x26FC00000)

        root, end_off = adt.parse(qemu_out.read_bytes())
        self.assertEqual(end_off, qemu_out.stat().st_size)
        chosen = next(c for c in root.children if c.name == "chosen")
        board = next(c for c in chosen.children if c.name == "nami-board")
        mmap = next(c for c in chosen.children if c.name == "memory-map")
        self.assertEqual(struct.unpack("<Q", board.prop("klog_mirror"))[0], 0x26F600000)
        self.assertEqual(struct.unpack("<Q", board.prop("ramlog-mailbox"))[0], 0x26FC00000)
        self.assertEqual(struct.unpack("<2Q", mmap.prop("NamiRamlogMirror")), (0x26F600000, 0x401000))
        self.assertEqual(struct.unpack("<2Q", mmap.prop("NamiRamlogMailbox")), (0x26FC00000, 0x1000))

        # Case B: ADT with existing klog_mirror (in-place update) + no-space disable -> klog_mirror becomes 0
        dtb_ns = compile_dts(NO_SPACE_DTS, self.tmp / "patch_ns.dtb")
        ns_out = self.tmp / "ns_out.adt"
        got2 = self.run_h("adt-patch", str(dtb_ns), str(qemu_out), str(ns_out), "0", "0")
        self.assertEqual(got2["ramlog_ok"], "0")
        self.assertEqual(got2["patched"], "1")
        root2, end_off2 = adt.parse(ns_out.read_bytes())
        self.assertEqual(end_off2, ns_out.stat().st_size)
        chosen2 = next(c for c in root2.children if c.name == "chosen")
        board2 = next(c for c in chosen2.children if c.name == "nami-board")
        self.assertEqual(struct.unpack("<Q", board2.prop("klog_mirror"))[0], 0)
        self.assertEqual(struct.unpack("<Q", board2.prop("ramlog-mailbox"))[0], 0)

    def test_production_shim_zero_abs64_and_no_diag_symbols(self) -> None:
        env = os.environ.copy()
        env["SHIM_IMAGE_ONLY"] = "1"
        r = subprocess.run(["bash", str(SHIM_DIR / "build.sh")], cwd=str(REPO), env=env,
                           capture_output=True, text=True, check=False)
        self.assertEqual(r.returncode, 0, f"shim/build.sh failed:\n{r.stderr}\n{r.stdout}")
        elf = SHIM_DIR / "out" / "shim.elf"
        self.assertTrue(elf.is_file())
        nm = subprocess.run(["llvm-nm", str(elf)], capture_output=True, text=True, check=True)
        for forbidden in ("smmuprobe_run", "disptest_run", "showlog_run", "diag_run", "gpuprobe_run"):
            self.assertNotIn(forbidden, nm.stdout, f"production shim.elf leaked {forbidden}")


if __name__ == "__main__":
    unittest.main(verbosity=2)
