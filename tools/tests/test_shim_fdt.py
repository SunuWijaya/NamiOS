#!/usr/bin/env python3
"""Host unit tests for shim/fdt.c (SYS-28 Step 1).

Compiles shim/fdt.c directly on the host (-Wall -Wextra -Werror) and exercises:
  1. Pixel 5 (SM7250/lito) live-equivalent DTB (built from ~/redfin27-work/re/ife/vboot_0.dts
     when present, plus a faithful self-contained SM7250 DTB so CI works everywhere).
  2. Non-Qualcomm ARM64 DTB with simple-framebuffer only (zero Qualcomm nodes).
  3. Edge cases: disabled nodes (status="disabled"), malformed/truncated blobs,
     non-32bpp simple-framebuffer rejection, and multi-level `ranges` translation.
"""
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
SHIM_DIR = REPO / "shim"
VBOOT_DTS = Path.home() / "redfin27-work/re/ife/vboot_0.dts"

# Reuse the tools/tests FDT builder (test_periph_fdt.py) for synthetic DTBs.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_periph_fdt import build_dtb, cstr, u32s  # noqa: E402

HARNESS_C = r"""
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "fdt.h"

static uint8_t *load_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return NULL; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return NULL; }
    uint8_t *buf = aligned_alloc(8, ((size_t)sz + 7) & ~7UL);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_len = (size_t)sz;
    return buf;
}

static void dump_fdt(const char *path) {
    size_t sz = 0;
    uint8_t *buf = load_file(path, &sz);
    if (!buf) exit(2);
    uintptr_t fdt = (uintptr_t)buf;

    printf("totalsize=%u\n", fdt_totalsize(fdt, 8U * 1024U * 1024U));

    char model[128] = {0};
    fdt_root_model(fdt, model, sizeof(model));
    printf("model=%s\n", model);

    char compat[256] = {0};
    uint32_t clen = fdt_root_compat(fdt, compat, sizeof(compat));
    printf("compat=");
    for (uint32_t i = 0; i < clen; ) {
        if (i > 0) printf(",");
        printf("%s", compat + i);
        while (i < clen && compat[i]) i++;
        if (i < clen) i++;
    }
    printf("\n");
    printf("compat_redfin=%d\n", fdt_root_compat_contains(fdt, "google,redfin"));

    uint64_t rds = 0, rde = 0;
    int has_rds = fdt_chosen_u64(fdt, "linux,initrd-start", &rds);
    int has_rde = fdt_chosen_u64(fdt, "linux,initrd-end", &rde);
    printf("initrd=%d:%#llx-%#llx\n", has_rds && has_rde,
           (unsigned long long)rds, (unsigned long long)rde);

    struct fdt_mem_region mem[FDT_MAX_MEM_REGIONS];
    int nmem = fdt_memory_ranges(fdt, mem, FDT_MAX_MEM_REGIONS);
    printf("mem_count=%d\n", nmem);
    for (int i = 0; i < nmem; i++) {
        printf("mem%d=%#llx+%#llx\n", i, (unsigned long long)mem[i].base,
               (unsigned long long)mem[i].size);
    }

    struct fdt_fb_info fb;
    memset(&fb, 0, sizeof(fb));
    int has_fb = fdt_find_framebuffer(fdt, &fb);
    printf("fb=%d:simple=%d:%#llx+%#llx:%ux%u:%u\n", has_fb, fb.is_simple_fb,
           (unsigned long long)fb.base, (unsigned long long)fb.size,
           fb.width, fb.height, fb.stride);

    uint64_t sp_base = 0, sp_size = 0;
    int has_splash = fdt_find_cont_splash(fdt, &sp_base, &sp_size);
    printf("splash=%d:%#llx+%#llx\n", has_splash,
           (unsigned long long)sp_base, (unsigned long long)sp_size);

    uint64_t pa = 0, size = 0;
    int ok = fdt_find_compat_reg(fdt, "qcom,sde-kms", "mdp_phys", 0, &pa, &size);
    if (!ok) ok = fdt_find_compat_reg(fdt, "qcom,mdss_mdp", "mdp_phys", 0, &pa, &size);
    printf("mdp=%d:%#llx\n", ok, (unsigned long long)pa);

    struct fdt_spmi_info spmi;
    memset(&spmi, 0, sizeof(spmi));
    ok = fdt_find_spmi(fdt, &spmi);
    printf("spmi=%d:%#llx:%#llx:%#llx:%#llx:ee=%u\n", ok,
           (unsigned long long)spmi.core, (unsigned long long)spmi.chnls,
           (unsigned long long)spmi.obsrvr, (unsigned long long)spmi.cnfg, spmi.ee);

    pa = 0;
    ok = fdt_find_compat_reg(fdt, "qcom,ufshc", "ufs_mem", 0, &pa, NULL);
    if (!ok) ok = fdt_find_compat_reg(fdt, "jedec,ufs-2.0", NULL, 0, &pa, NULL);
    printf("ufs=%d:%#llx\n", ok, (unsigned long long)pa);

    pa = 0;
    ok = fdt_find_compat_reg(fdt, "qcom,msm-watchdog", "wdt-base", 0, &pa, NULL);
    if (!ok) ok = fdt_find_compat_reg(fdt, "qcom,apss-wdt", NULL, 0, &pa, NULL);
    printf("wdt=%d:%#llx\n", ok, (unsigned long long)pa);

    pa = 0;
    ok = fdt_find_compat_reg(fdt, "qcom,msm-imem-restart_reason", NULL, 0, &pa, NULL);
    printf("imem=%d:%#llx\n", ok, (unsigned long long)pa);

    pa = 0;
    ok = fdt_find_compat_reg(fdt, "qcom,pshold", "pshold-base", 0, &pa, NULL);
    printf("pshold=%d:%#llx\n", ok, (unsigned long long)pa);

    struct fdt_gic_info gic;
    memset(&gic, 0, sizeof(gic));
    ok = fdt_find_gic(fdt, &gic);
    printf("gic=%d:%#llx:%#llx+%#llx:stride=%#llx\n", ok,
           (unsigned long long)gic.gicd, (unsigned long long)gic.gicr,
           (unsigned long long)gic.gicr_size, (unsigned long long)gic.gicr_stride);

    struct fdt_volup_info vol;
    memset(&vol, 0, sizeof(vol));
    ok = fdt_find_pmic_volup(fdt, &vol);
    printf("volup=%d:sid=%u:base=%#x:alow=%d\n", ok, vol.sid, vol.gpio_base, vol.active_low);

    free(buf);
}

int main(int argc, char **argv) {
    if (argc < 2) return 1;
    if (strcmp(argv[1], "--bad") == 0) {
        uint8_t bad[64] = {0};
        if (fdt_totalsize((uintptr_t)bad, 64) != 0) return 10;
        if (fdt_totalsize(0, 64) != 0) return 11;
        /* Valid magic but truncated totalsize */
        bad[0] = 0xd0; bad[1] = 0x0d; bad[2] = 0xfe; bad[3] = 0xed;
        bad[7] = 20;
        if (fdt_totalsize((uintptr_t)bad, 64) != 0) return 12;
        /* Corrupted magic but otherwise plausible size and offsets */
        uint8_t badmagic[64] = {0};
        badmagic[0] = 0xde; badmagic[1] = 0x0d; badmagic[2] = 0xfe; badmagic[3] = 0xed;
        badmagic[7] = 64;
        badmagic[11] = 40;
        badmagic[15] = 40;
        if (fdt_totalsize((uintptr_t)badmagic, 64) != 0) return 13;
        printf("bad_ok=1\n");
        return 0;
    }
    dump_fdt(argv[1]);
    return 0;
}
"""

SYNTH_REDFIN_DTS = r"""
/dts-v1/;
/ {
    model = "Google Inc. MSM sm7250 v2 Redfin PVT";
    compatible = "google,redfin-sm7250", "google,redfin", "qcom,sm7250";
    #address-cells = <2>;
    #size-cells = <2>;

    chosen {
        linux,initrd-start = <0x0 0x84700000>;
        linux,initrd-end = <0x0 0x86700000>;
    };

    memory {
        device_type = "memory";
        reg = <0x0 0x80000000 0x0 0x3bb00000
               0x0 0xc0000000 0x0 0xc0000000
               0x1 0x80000000 0x1 0x00000000>;
    };

    reserved-memory {
        #address-cells = <2>;
        #size-cells = <2>;
        ranges;
        cont_splash_region {
            reg = <0x0 0xa0000000 0x0 0x2300000>;
            label = "cont_splash_region";
        };
    };

    soc {
        #address-cells = <1>;
        #size-cells = <1>;
        ranges = <0x0 0x0 0x0 0xffffffff>;

        interrupt-controller@17a00000 {
            compatible = "arm,gic-v3";
            reg = <0x17a00000 0x10000 0x17a60000 0x100000>;
            redistributor-stride = <0x0 0x20000>;
        };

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

        restart@c264000 {
            compatible = "qcom,pshold";
            reg = <0xc264000 0x4 0x1fd3000 0x4>;
            reg-names = "pshold-base", "tcsr-boot-misc-detect";
        };

        qcom,wdt@17c10000 {
            compatible = "qcom,msm-watchdog";
            reg = <0x17c10000 0x1000>;
            reg-names = "wdt-base";
        };

        qcom,spmi@c440000 {
            compatible = "qcom,spmi-pmic-arb";
            reg = <0xc440000 0x1100 0xc600000 0x2000000 0xe600000 0x100000 0xe700000 0xa0000 0xc40a000 0x26000>;
            reg-names = "core", "chnls", "obsrvr", "intr", "cnfg";
            qcom,ee = <0>;
            #address-cells = <2>;
            #size-cells = <0>;

            qcom,pm8150l@4 {
                compatible = "qcom,spmi-pmic";
                reg = <0x4 0x0>;
                #address-cells = <2>;
                #size-cells = <0>;

                pm8150l_gpios: pinctrl@c000 {
                    compatible = "qcom,spmi-gpio";
                    reg = <0xc000 0xc00>;
                    gpio-controller;
                    #gpio-cells = <2>;
                };
            };
        };

        ufshc@1d84000 {
            compatible = "qcom,ufshc";
            reg = <0x1d84000 0x3000 0x1d90000 0x8000>;
            reg-names = "ufs_mem", "ufs_ice";
        };

        qcom,mdss_mdp {
            compatible = "qcom,sde-kms";
            reg = <0xae00000 0x84208 0xaeb0000 0x2008>;
            reg-names = "mdp_phys", "vbif_phys";
        };

        gpio_keys {
            compatible = "gpio-keys";
            vol_up {
                label = "volume_up";
                gpios = <&pm8150l_gpios 5 1>;
                linux,code = <0x73>;
            };
        };
    };
};
"""

NON_QCOM_DTS = r"""
/dts-v1/;
/ {
    model = "Acme Generic ARM64 Phone";
    compatible = "acme,generic-arm64", "arm,virt";
    #address-cells = <2>;
    #size-cells = <2>;

    chosen {
        linux,initrd-start = <0x48000000>;
        linux,initrd-end = <0x4a000000>;
        #address-cells = <2>;
        #size-cells = <2>;
        ranges;

        framebuffer@90000000 {
            compatible = "simple-framebuffer";
            reg = <0x0 0x90000000 0x0 0x00800000>;
            width = <720>;
            height = <1600>;
            stride = <2880>;
            format = "a8r8g8b8";
        };
    };

    memory@40000000 {
        device_type = "memory";
        reg = <0x0 0x40000000 0x1 0x00000000>;
    };

    intc@8000000 {
        compatible = "arm,gic-v3";
        reg = <0x0 0x08000000 0x0 0x10000
               0x0 0x080a0000 0x0 0xf60000>;
    };
};
"""

DISABLED_DTS = r"""
/dts-v1/;
/ {
    model = "Minimal Disabled Test";
    compatible = "test,disabled-board";
    #address-cells = <2>;
    #size-cells = <2>;

    chosen {
        #address-cells = <2>;
        #size-cells = <2>;
        ranges;

        fb_bad@90000000 {
            compatible = "simple-framebuffer";
            reg = <0x0 0x90000000 0x0 0x400000>;
            width = <800>;
            height = <600>;
            stride = <1600>;
            format = "r5g6b5";
        };

        fb_off@91000000 {
            compatible = "simple-framebuffer";
            status = "disabled";
            reg = <0x0 0x91000000 0x0 0x800000>;
            width = <800>;
            height = <600>;
            stride = <3200>;
            format = "a8r8g8b8";
        };
    };

    soc {
        #address-cells = <1>;
        #size-cells = <1>;
        ranges = <0x0 0x0 0x0 0xffffffff>;

        qcom,wdt@17c10000 {
            compatible = "qcom,msm-watchdog";
            status = "disabled";
            reg = <0x17c10000 0x1000>;
        };

        qcom,mdss_mdp {
            compatible = "qcom,sde-kms";
            status = "disabled";
            reg = <0xae00000 0x84208>;
        };
    };
};
"""


def compile_dts(dts_text: str, out_dtb: Path):
    r = subprocess.run(
        ["dtc", "-I", "dts", "-O", "dtb", "-Wno-unit_address_vs_reg", "-o", str(out_dtb)],
        input=dts_text,
        text=True,
        capture_output=True,
    )
    if r.returncode != 0:
        raise RuntimeError(f"dtc failed:\n{r.stderr}")


def parse_kv(text: str) -> dict[str, str]:
    out = {}
    for line in text.strip().splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            out[k.strip()] = v.strip()
    return out


def run_harness(bin_path: Path, arg: str) -> dict[str, str]:
    r = subprocess.run([str(bin_path), arg], text=True, capture_output=True, check=True)
    return parse_kv(r.stdout)


def check_eq(got: dict[str, str], expected: dict[str, str], label: str):
    for k, want in expected.items():
        if got.get(k) != want:
            raise AssertionError(f"[{label}] {k}: got {got.get(k)!r}, expected {want!r}\nFull: {got}")


def main():
    with tempfile.TemporaryDirectory(prefix="shim-fdt-test-") as td:
        tmp = Path(td)
        harness_c = tmp / "harness.c"
        harness_bin = tmp / "harness"
        harness_c.write_text(HARNESS_C)
        subprocess.run(
            ["cc", "-O2", "-Wall", "-Wextra", "-Werror", "-I", str(SHIM_DIR),
             str(harness_c), str(SHIM_DIR / "fdt.c"), "-o", str(harness_bin)],
            check=True,
        )

        # 0. Malformed FDT safety
        got = run_harness(harness_bin, "--bad")
        assert got.get("bad_ok") == "1", got
        print("PASS: malformed/NULL FDT checks")

        # 1. Synthetic faithful Pixel 5 (SM7250/redfin) DTB
        dtb_redfin = tmp / "synth_redfin.dtb"
        compile_dts(SYNTH_REDFIN_DTS, dtb_redfin)
        got = run_harness(harness_bin, str(dtb_redfin))
        check_eq(got, {
            "model": "Google Inc. MSM sm7250 v2 Redfin PVT",
            "compat": "google,redfin-sm7250,google,redfin,qcom,sm7250",
            "compat_redfin": "1",
            "initrd": "1:0x84700000-0x86700000",
            "mem_count": "3",
            "mem0": "0x80000000+0x3bb00000",
            "mem1": "0xc0000000+0xc0000000",
            "mem2": "0x180000000+0x100000000",
            "fb": "1:simple=0:0xa0000000+0x2300000:0x0:0",
            "splash": "1:0xa0000000+0x2300000",
            "mdp": "1:0xae00000",
            "spmi": "1:0xc440000:0xc600000:0xe600000:0xc40a000:ee=0",
            "ufs": "1:0x1d84000",
            "wdt": "1:0x17c10000",
            "imem": "1:0x146ab65c",
            "pshold": "1:0xc264000",
            "gic": "1:0x17a00000:0x17a60000+0x100000:stride=0x20000",
            "volup": "1:sid=4:base=0xc400:alow=1",
        }, "synth-redfin")
        print("PASS: synthetic Pixel 5 (SM7250/redfin) DTB")

        # 2. Real Pixel 5 vendor_boot DTS (if present on this host)
        if VBOOT_DTS.is_file():
            vboot_dtb = tmp / "vboot_0.dtb"
            raw_dts = VBOOT_DTS.read_text()
            # 2a. Unmodified vboot_0.dts: ufshc@1d84000 is status="disabled" until DTBO enables it
            compile_dts(raw_dts, vboot_dtb)
            got = run_harness(harness_bin, str(vboot_dtb))
            check_eq(got, {
                "model": "Qualcomm Technologies, Inc. Lito SoC",
                "compat": "qcom,lito",
                "compat_redfin": "0",
                "mem_count": "0",  # placeholder <0 0 0 0> skipped cleanly
                "fb": "1:simple=0:0xa0000000+0x2300000:0x0:0",
                "splash": "1:0xa0000000+0x2300000",
                "mdp": "1:0xae00000",
                "spmi": "1:0xc440000:0xc600000:0xe600000:0xc40a000:ee=0",
                "ufs": "0:0",  # disabled in base vboot_0.dts before DTBO overlay
                "wdt": "1:0x17c10000",
                "imem": "1:0x146ab65c",
                "pshold": "1:0xc264000",
                "gic": "1:0x17a00000:0x17a60000+0x100000:stride=0x20000",
                "volup": "0:sid=0:base=0:alow=0",
            }, "real-vboot_0-raw")
            # 2b. Simulate DTBO enabling ufshc@1d84000 (as redfin.dts does on live boot)
            patched = re.sub(
                r'(ufshc@1d84000\s*\{[^}]*?)status\s*=\s*"disabled";',
                r'\1status = "ok";',
                raw_dts,
                count=1,
                flags=re.S,
            )
            vboot_en_dtb = tmp / "vboot_0_ufs_ok.dtb"
            compile_dts(patched, vboot_en_dtb)
            got = run_harness(harness_bin, str(vboot_en_dtb))
            check_eq(got, {
                "ufs": "1:0x1d84000",
                "mdp": "1:0xae00000",
                "imem": "1:0x146ab65c",
            }, "real-vboot_0-ufs-enabled")
            print(f"PASS: real Pixel 5 vendor_boot DTB ({VBOOT_DTS}, {vboot_dtb.stat().st_size} bytes)")
        else:
            print(f"SKIP: {VBOOT_DTS} not present on host")

        # 3. Synthetic non-Qualcomm ARM64 DTB (simple-framebuffer only, zero Qualcomm nodes)
        dtb_nonq = tmp / "non_qcom.dtb"
        compile_dts(NON_QCOM_DTS, dtb_nonq)
        got = run_harness(harness_bin, str(dtb_nonq))
        check_eq(got, {
            "model": "Acme Generic ARM64 Phone",
            "compat": "acme,generic-arm64,arm,virt",
            "compat_redfin": "0",
            "initrd": "1:0x48000000-0x4a000000",
            "mem_count": "1",
            "mem0": "0x40000000+0x100000000",
            "fb": "1:simple=1:0x90000000+0x800000:720x1600:2880",
            "splash": "0:0+0",
            "mdp": "0:0",
            "spmi": "0:0:0:0:0:ee=0",
            "ufs": "0:0",
            "wdt": "0:0",
            "imem": "0:0",
            "pshold": "0:0",
            "gic": "1:0x8000000:0x80a0000+0xf60000:stride=0x20000",
            "volup": "0:sid=0:base=0:alow=0",
        }, "non-qcom")
        print("PASS: synthetic non-Qualcomm ARM64 (simple-framebuffer only) DTB")

        # 4. Disabled nodes & unsupported framebuffer formats
        dtb_dis = tmp / "disabled.dtb"
        compile_dts(DISABLED_DTS, dtb_dis)
        got = run_harness(harness_bin, str(dtb_dis))
        check_eq(got, {
            "model": "Minimal Disabled Test",
            "fb": "0:simple=0:0+0:0x0:0",
            "mdp": "0:0",
            "wdt": "0:0",
            "spmi": "0:0:0:0:0:ee=0",
        }, "disabled")
        print("PASS: disabled nodes & unsupported format rejection")


APPEND_HARNESS_C = r"""
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "fdt.h"

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 3;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return 4; }
    size_t alloc = ((size_t)sz + 7) & ~7UL;
    if (alloc == 0) alloc = 8;
    uint8_t *buf = aligned_alloc(8, alloc);
    if (!buf) { fclose(f); return 5; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return 6; }
    fclose(f);
    size_t len = (size_t)strtoull(argv[2], NULL, 0);
    uintptr_t off = fdt_find_appended_dtb((uintptr_t)buf, (uintptr_t)len);
    if (off == FDT_APPENDED_NOT_FOUND)
        printf("none\n");
    else
        printf("%lu\n", (unsigned long)off);
    free(buf);
    return 0;
}
"""


class AppendedDtbLocatorTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cc = shutil.which("clang") or shutil.which("gcc")
        if not cc:
            raise unittest.SkipTest("no C compiler for shim/fdt.c host harness")
        cls._tmp = tempfile.TemporaryDirectory(prefix="shim-fdt-append-")
        cls._dir = Path(cls._tmp.name)
        src = cls._dir / "append_harness.c"
        src.write_text(APPEND_HARNESS_C)
        cls._bin = cls._dir / "append_harness"
        r = subprocess.run(
            [cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
             "-I", str(SHIM_DIR), str(src), str(SHIM_DIR / "fdt.c"),
             "-o", str(cls._bin)],
            capture_output=True, text=True,
        )
        if r.returncode != 0:
            raise RuntimeError(f"append harness build failed:\n{r.stdout}{r.stderr}")

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def _run(self, data: bytes, length: int | None = None) -> str:
        p = self._dir / "blob.bin"
        p.write_bytes(data)
        n = len(data) if length is None else length
        r = subprocess.run([str(self._bin), str(p), str(n)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        return r.stdout.strip()

    def _dtb(self) -> bytes:
        return build_dtb({
            "props": {
                "model": cstr("Synthetic Appended Board"),
                "compatible": cstr("test,appended"),
                "#address-cells": u32s(2),
                "#size-cells": u32s(2),
            },
        })

    def test_trailing_dtb_offset(self):
        dtb = self._dtb()
        self.assertEqual(self._run(b"\xaa" * 256 + dtb), "256")

    def test_dtb_at_buffer_start(self):
        self.assertEqual(self._run(self._dtb()), "0")

    def test_dtb_after_aligned_padding(self):
        dtb = self._dtb()
        self.assertEqual(self._run(b"\xaa" * 128 + b"\x00" * 12 + dtb), "140")

    def test_truncated_dtb_not_found(self):
        dtb = self._dtb()
        data = b"\xaa" * 256 + dtb
        self.assertEqual(self._run(data, len(data) - 1), "none")

    def test_no_dtb_not_found(self):
        self.assertEqual(self._run(b"\xaa" * 128), "none")
        self.assertEqual(self._run(b""), "none")
        self.assertEqual(self._run(b"\x00" * 16), "none")

    def test_malformed_fdt_magic_not_found(self):
        dtb = bytearray(self._dtb())
        struct.pack_into(">I", dtb, 4, 20)  # totalsize < header
        self.assertEqual(self._run(b"\xaa" * 64 + bytes(dtb)), "none")


class MalformedFdtHeaderTests(unittest.TestCase):
    def test_bad_header_cases(self):
        cc = shutil.which("clang") or shutil.which("gcc")
        if not cc:
            self.skipTest("no C compiler for shim/fdt.c host harness")
        with tempfile.TemporaryDirectory(prefix="shim-fdt-bad-") as td:
            tmp = Path(td)
            src = tmp / "harness.c"
            src.write_text(HARNESS_C)
            harness = tmp / "harness"
            r = subprocess.run(
                [cc, "-O2", "-Wall", "-Wextra", "-Werror", "-I", str(SHIM_DIR),
                 str(src), str(SHIM_DIR / "fdt.c"), "-o", str(harness)],
                capture_output=True, text=True,
            )
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            out = subprocess.run([str(harness), "--bad"], capture_output=True, text=True)
            self.assertEqual(out.returncode, 0, out.stderr)
            self.assertIn("bad_ok=1", out.stdout)


class ExistingRedfinFdtTests(unittest.TestCase):
    def test_redfin_fdt_script(self):
        if not shutil.which("dtc"):
            self.skipTest("dtc not installed")
        main()


if __name__ == "__main__":
    main()
