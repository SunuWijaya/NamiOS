#!/usr/bin/env python3
"""
tools/tests/test_sys46_qcom_datadriven.py — Host unit tests for SYS-46:
Data-driven QcomSoC sweep (TLMM FDT reg-names & per-SoC 2-bit pin-to-tile tables,
GENI FDT pinctrl-0 & GCC QUP clock tables, dynamic /chosen/nami-board overrides,
nami_qcom_fdt.c st,fts / cirrus,cs40l25a matching, mkadt.py display-panel +
/reserved-memory carve-outs, and sibling Snapdragon device packs).
"""
from __future__ import annotations

import importlib.util
import shutil
import struct
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
CORE_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"
QCOM_DIR = REPO_ROOT / "xnu" / "src" / "bsd" / "dev" / "nami" / "qcom"
PEXPERT_INC = REPO_ROOT / "xnu" / "src" / "pexpert" / "pexpert" / "arm64"


def _load_tool(mod_name: str, path: Path):
    spec = importlib.util.spec_from_file_location(mod_name, str(path))
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[mod_name] = mod
    spec.loader.exec_module(mod)
    return mod


mkadt = _load_tool("mkadt_sys46", TOOLS_DIR / "mkadt.py")
adt = _load_tool("adt_sys46", TOOLS_DIR / "adt.py")
soc_args = _load_tool("soc_args_sys46", TOOLS_DIR / "soc-args.py")
bdk = _load_tool("bdk_sys46", TOOLS_DIR / "build-device-kexts.py")


# ---- Minimal pure-Python FDT builder (standard DTB v17) ----
def u32be(*vals: int) -> bytes:
    return struct.pack(f">{len(vals)}I", *vals)


def cstr_list(*strs: str) -> bytes:
    return b"".join(s.encode("ascii") + b"\0" for s in strs)


def build_dtb(root_node: tuple[str, list[tuple[str, bytes]], list]) -> bytes:
    strings = bytearray()
    str_offs: dict[str, int] = {}

    def str_off(s: str) -> int:
        if s not in str_offs:
            str_offs[s] = len(strings)
            strings.extend(s.encode("ascii") + b"\0")
        return str_offs[s]

    struct_buf = bytearray()

    def pad4(buf: bytearray) -> None:
        while len(buf) & 3:
            buf.append(0)

    def emit(node: tuple[str, list[tuple[str, bytes]], list]) -> None:
        name, props, children = node
        struct_buf.extend(struct.pack(">I", 1))  # FDT_BEGIN_NODE
        struct_buf.extend(name.encode("ascii") + b"\0")
        pad4(struct_buf)
        for k, v in props:
            struct_buf.extend(struct.pack(">III", 3, len(v), str_off(k)))  # FDT_PROP
            struct_buf.extend(v)
            pad4(struct_buf)
        for ch in children:
            emit(ch)
        struct_buf.extend(struct.pack(">I", 2))  # FDT_END_NODE

    emit(root_node)
    struct_buf.extend(struct.pack(">I", 9))  # FDT_END

    hdr_sz = 40
    rsv_sz = 16  # empty mem reserve entry
    off_rsv = hdr_sz
    off_struct = off_rsv + rsv_sz
    off_strings = off_struct + len(struct_buf)
    total = off_strings + len(strings)
    hdr = struct.pack(
        ">10I",
        0xD00DFEED,
        total,
        off_struct,
        off_strings,
        off_rsv,
        17,
        16,
        0,
        len(strings),
        len(struct_buf),
    )
    return hdr + (b"\0" * rsv_sz) + bytes(struct_buf) + bytes(strings)


def make_sm7250_dtb() -> bytes:
    """Realistic SM7250 (lito) downstream Android DTB fragment (single-region TLMM + child mux/config pinctrl)."""
    intc = (
        "interrupt-controller@17a00000",
        [
            ("compatible", cstr_list("arm,gic-v3")),
            ("interrupt-controller", b""),
            ("#interrupt-cells", u32be(3)),
            ("phandle", u32be(1)),
        ],
        [],
    )
    gcc = (
        "qcom,gcc@100000",
        [
            ("compatible", cstr_list("qcom,gcc-lito")),
            ("reg", u32be(0x100000, 0x1F0000)),
            ("#clock-cells", u32be(1)),
            ("phandle", u32be(0x4F)),
        ],
        [],
    )
    tlmm = (
        "pinctrl@f000000",
        [
            ("compatible", cstr_list("qcom,lito-pinctrl")),
            ("reg", u32be(0xF000000, 0x1000000)),
            ("interrupt-parent", u32be(1)),
            ("interrupts", u32be(0, 208, 4)),
            ("gpio-controller", b""),
            ("#gpio-cells", u32be(2)),
            ("phandle", u32be(0x50)),
        ],
        [
            (
                "qupv3_se0_spi_pins",
                [],
                [
                    (
                        "qupv3_se0_spi_active",
                        [("phandle", u32be(0x16B))],
                        [
                            ("mux", [("pins", cstr_list("gpio42", "gpio43", "gpio44", "gpio45")), ("function", cstr_list("qup00"))], []),
                            ("config", [("pins", cstr_list("gpio42", "gpio43", "gpio44", "gpio45")), ("drive-strength", u32be(6))], []),
                        ],
                    ),
                ],
            ),
            (
                "qupv3_se7_i2c_pins",
                [],
                [
                    (
                        "qupv3_se7_i2c_active",
                        [("phandle", u32be(0x17D))],
                        [
                            ("mux", [("pins", cstr_list("gpio6", "gpio7")), ("function", cstr_list("qup11"))], []),
                            ("config", [("pins", cstr_list("gpio6", "gpio7")), ("drive-strength", u32be(2))], []),
                        ],
                    ),
                ],
            ),
            (
                "qupv3_se9_i2c_pins",
                [],
                [
                    (
                        "qupv3_se9_i2c_active",
                        [("phandle", u32be(0x181))],
                        [
                            ("mux", [("pins", cstr_list("gpio46", "gpio47")), ("function", cstr_list("qup13"))], []),
                            ("config", [("pins", cstr_list("gpio46", "gpio47")), ("drive-strength", u32be(2))], []),
                        ],
                    ),
                ],
            ),
        ],
    )
    # Deliberately place disabled i2c@880000 before enabled spi@880000 (mirrors real vboot_0.dts!)
    se0_i2c_dis = (
        "i2c@880000",
        [
            ("compatible", cstr_list("qcom,i2c-geni")),
            ("reg", u32be(0x880000, 0x4000)),
            ("status", cstr_list("disabled")),
        ],
        [],
    )
    se0_spi = (
        "spi@880000",
        [
            ("compatible", cstr_list("qcom,spi-geni")),
            ("reg", u32be(0x880000, 0x4000)),
            ("clock-names", cstr_list("se-clk", "m-ahb", "s-ahb")),
            ("clocks", u32be(0x4F, 59, 0x4F, 85, 0x4F, 86)),
            ("pinctrl-names", cstr_list("default", "sleep")),
            ("pinctrl-0", u32be(0x16B)),
            ("status", cstr_list("ok")),
        ],
        [
            ("sec_ts@0", [("compatible", cstr_list("sec,sec_ts")), ("reg", u32be(0))], []),
        ],
    )
    se7_i2c = (
        "i2c@984000",
        [
            ("compatible", cstr_list("qcom,i2c-geni")),
            ("reg", u32be(0x984000, 0x4000)),
            ("clock-names", cstr_list("se-clk", "m-ahb", "s-ahb")),
            ("clocks", u32be(0x4F, 75, 0x4F, 87, 0x4F, 88)),
            ("pinctrl-names", cstr_list("default")),
            ("pinctrl-0", u32be(0x17D)),
            ("status", cstr_list("ok")),
        ],
        [
            ("rt5514@57", [("compatible", cstr_list("realtek,rt5514")), ("reg", u32be(0x57))], []),
        ],
    )
    se9_i2c = (
        "i2c@98c000",
        [
            ("compatible", cstr_list("qcom,i2c-geni")),
            ("reg", u32be(0x98C000, 0x4000)),
            ("clock-names", cstr_list("se-clk", "m-ahb", "s-ahb")),
            ("clocks", u32be(0x4F, 79, 0x4F, 87, 0x4F, 88)),
            ("pinctrl-names", cstr_list("default")),
            ("pinctrl-0", u32be(0x181)),
            ("status", cstr_list("ok")),
        ],
        [
            ("drv2624@5a", [("compatible", cstr_list("ti,drv2624")), ("reg", u32be(0x5A))], []),
        ],
    )
    rsv = (
        "reserved-memory",
        [("#address-cells", u32be(2)), ("#size-cells", u32be(2)), ("ranges", b"")],
        [
            ("cont_splash_region", [("reg", u32be(0, 0xA0000000, 0, 0x2300000)), ("label", cstr_list("cont_splash_region"))], []),
        ],
    )
    soc = (
        "soc",
        [("#address-cells", u32be(1)), ("#size-cells", u32be(1)), ("ranges", b"")],
        [intc, gcc, tlmm, se0_i2c_dis, se0_spi, se7_i2c, se9_i2c],
    )
    return build_dtb(("", [("#address-cells", u32be(2)), ("#size-cells", u32be(2)), ("compatible", cstr_list("google,redfin"))], [rsv, soc]))


def make_sm7150_dtb(upstream: bool = False) -> bytes:
    """SM7150 (sunfish) DTB with multi-region TLMM reg-names, st,fts touch on SE7, and asymmetric qup14 pins."""
    intc = (
        "interrupt-controller@17a00000",
        [("compatible", cstr_list("arm,gic-v3")), ("interrupt-controller", b""), ("#interrupt-cells", u32be(3)), ("phandle", u32be(1))],
        [],
    )
    gcc_compat = "qcom,sm7150-gcc" if upstream else "qcom,gcc-sdmmagpie"
    se7_clk_id = 73 if upstream else 83
    se14_clk_id = 89 if upstream else 99
    gcc = (
        "clock-controller@100000",
        [("compatible", cstr_list(gcc_compat)), ("reg", u32be(0x100000, 0x1F0000)), ("#clock-cells", u32be(1)), ("phandle", u32be(0x20))],
        [],
    )
    # Use shifted custom WEST/NORTH/SOUTH addresses in upstream mode to prove reg-names are read from FDT!
    w_pa = 0x03510000 if upstream else 0x03500000
    n_pa = 0x03920000 if upstream else 0x03900000
    s_pa = 0x03D30000 if upstream else 0x03D00000
    tlmm = (
        "pinctrl@3500000",
        [
            ("compatible", cstr_list("qcom,sm7150-tlmm" if upstream else "qcom,sdmmagpie-pinctrl")),
            ("reg", u32be(w_pa, 0x300000, n_pa, 0x300000, s_pa, 0x300000)),
            ("reg-names", cstr_list("west", "north", "south")),
            ("interrupt-parent", u32be(1)),
            ("interrupts", u32be(0, 208, 4)),
            ("gpio-controller", b""),
            ("#gpio-cells", u32be(2)),
            ("phandle", u32be(0x21)),
        ],
        [
            # Single-node pinctrl (upstream style) for SE7 SPI (qup07 -> func 1 on gpio34..37)
            (
                "qup-spi7-default",
                [
                    ("phandle", u32be(0x301)),
                    ("pins", cstr_list("gpio34", "gpio35", "gpio36", "gpio37")),
                    ("function", cstr_list("qup07")),
                    ("drive-strength", u32be(8)),
                ],
                [],
            ),
            # Asymmetric qup14 pins: gpio110/111 -> func 3, gpio112/113 -> func 2!
            (
                "qup-spi14-default",
                [
                    ("phandle", u32be(0x302)),
                    ("pins", cstr_list("gpio110", "gpio111", "gpio112", "gpio113")),
                    ("function", cstr_list("qup14")),
                    ("drive-strength", u32be(4)),
                ],
                [],
            ),
        ],
    )
    se7_spi = (
        "spi@89c000",
        [
            ("compatible", cstr_list("qcom,geni-spi" if upstream else "qcom,spi-geni")),
            ("reg", u32be(0x89C000, 0x4000)),
            ("clock-names", cstr_list("se" if upstream else "se-clk")),
            ("clocks", u32be(0x20, se7_clk_id)),
            ("pinctrl-names", cstr_list("default")),
            ("pinctrl-0", u32be(0x301)),
            ("status", cstr_list("okay")),
        ],
        [
            ("fts@0", [("compatible", cstr_list("st,fts")), ("reg", u32be(0))], []),
        ],
    )
    se14_spi = (
        "spi@998000",
        [
            ("compatible", cstr_list("qcom,geni-spi")),
            ("reg", u32be(0x998000, 0x4000)),
            ("clock-names", cstr_list("se")),
            ("clocks", u32be(0x20, se14_clk_id)),
            ("pinctrl-names", cstr_list("default")),
            ("pinctrl-0", u32be(0x302)),
            ("status", cstr_list("okay")),
        ],
        [],
    )
    rsv = (
        "reserved-memory",
        [("#address-cells", u32be(2)), ("#size-cells", u32be(2)), ("ranges", b"")],
        [
            ("cont_splash_region@9c000000", [("reg", u32be(0, 0x9C000000, 0, 0x1700000))], []),
        ],
    )
    soc = (
        "soc",
        [("#address-cells", u32be(1)), ("#size-cells", u32be(1)), ("ranges", b"")],
        [intc, gcc, tlmm, se7_spi, se14_spi],
    )
    return build_dtb(("", [("#address-cells", u32be(2)), ("#size-cells", u32be(2)), ("compatible", cstr_list("google,sunfish"))], [rsv, soc]))


def make_sm8150_dtb() -> bytes:
    """SM8150 (flame) DTB: 4-tile TLMM reg-names, SE4 multi-phandle pinctrl, st,fts + cirrus,cs40l25a."""
    intc = (
        "interrupt-controller@17a00000",
        [("compatible", cstr_list("arm,gic-v3")), ("interrupt-controller", b""), ("#interrupt-cells", u32be(3)), ("phandle", u32be(1))],
        [],
    )
    gcc = (
        "clock-controller@100000",
        [("compatible", cstr_list("qcom,sm8150-gcc")), ("reg", u32be(0x100000, 0x1F0000)), ("#clock-cells", u32be(1)), ("phandle", u32be(0x30))],
        [],
    )
    tlmm = (
        "pinctrl@3100000",
        [
            ("compatible", cstr_list("qcom,sm8150-pinctrl")),
            ("reg", u32be(0x03100000, 0x300000, 0x03500000, 0x300000, 0x03900000, 0x300000, 0x03D00000, 0x300000)),
            ("reg-names", cstr_list("west", "east", "north", "south")),
            ("interrupt-parent", u32be(1)),
            ("interrupts", u32be(0, 208, 4)),
            ("gpio-controller", b""),
            ("#gpio-cells", u32be(2)),
            ("phandle", u32be(0x31)),
        ],
        [
            # Multi-phandle pinctrl-0: data+clk phandle + cs phandle (testing multi-phandle chain!)
            (
                "qup-spi4-data-clk",
                [("phandle", u32be(0x401)), ("pins", cstr_list("gpio88", "gpio89", "gpio90")), ("function", cstr_list("qup8")), ("drive-strength", u32be(6))],
                [],
            ),
            (
                "qup-spi4-cs",
                [("phandle", u32be(0x402)), ("pins", cstr_list("gpio91")), ("function", cstr_list("qup8"))],
                [],
            ),
            (
                "qup-i2c14-default",
                [("phandle", u32be(0x403)), ("pins", cstr_list("gpio23", "gpio24")), ("function", cstr_list("qup18")), ("drive-strength", u32be(2))],
                [],
            ),
        ],
    )
    se4_spi = (
        "spi@890000",
        [
            ("compatible", cstr_list("qcom,geni-spi")),
            ("reg", u32be(0x890000, 0x4000)),
            ("clock-names", cstr_list("se")),
            ("clocks", u32be(0x30, 89)),
            ("pinctrl-names", cstr_list("default")),
            ("pinctrl-0", u32be(0x401, 0x402)),
            ("status", cstr_list("okay")),
        ],
        [
            ("fts@0", [("compatible", cstr_list("st,fts")), ("reg", u32be(0))], []),
        ],
    )
    se14_i2c = (
        "i2c@c80000",
        [
            ("compatible", cstr_list("qcom,geni-i2c")),
            ("reg", u32be(0xC80000, 0x4000)),
            ("clock-names", cstr_list("se")),
            ("clocks", u32be(0x30, 109)),
            ("pinctrl-names", cstr_list("default")),
            ("pinctrl-0", u32be(0x403)),
            ("status", cstr_list("okay")),
        ],
        [
            ("cs40l25a@43", [("compatible", cstr_list("cirrus,cs40l25a")), ("reg", u32be(0x43))], []),
        ],
    )
    qup0 = (
        "geniqup@8c0000",
        [("compatible", cstr_list("qcom,geni-se-qup")), ("reg", u32be(0x8C0000, 0x6000))],
        [],
    )
    soc = (
        "soc",
        [("#address-cells", u32be(1)), ("#size-cells", u32be(1)), ("ranges", b"")],
        [intc, gcc, tlmm, qup0, se4_spi, se14_i2c],
    )
    return build_dtb(("", [("#address-cells", u32be(2)), ("#size-cells", u32be(2)), ("compatible", cstr_list("google,flame"))], [soc]))


def make_synthetic_future_soc_dtb() -> bytes:
    """Brand-new unknown Snapdragon SoC (qcom,sm9999-tlmm / qcom,sm9999-gcc) to test board overrides & warm fallback."""
    intc = (
        "interrupt-controller@17a00000",
        [("compatible", cstr_list("arm,gic-v3")), ("interrupt-controller", b""), ("#interrupt-cells", u32be(3)), ("phandle", u32be(1))],
        [],
    )
    gcc = (
        "clock-controller@100000",
        [("compatible", cstr_list("qcom,sm9999-gcc")), ("reg", u32be(0x100000, 0x1F0000)), ("#clock-cells", u32be(1)), ("phandle", u32be(0x60))],
        [],
    )
    tlmm = (
        "pinctrl@f100000",
        [
            ("compatible", cstr_list("qcom,sm9999-tlmm")),
            ("reg", u32be(0x0F100000, 0x100000, 0x0F200000, 0x100000, 0x0F300000, 0x100000, 0x0F400000, 0x100000)),
            ("reg-names", cstr_list("south", "west", "east", "north")),
            ("interrupt-parent", u32be(1)),
            ("interrupts", u32be(0, 212, 4)),
            ("gpio-controller", b""),
            ("#gpio-cells", u32be(2)),
            ("phandle", u32be(0x61)),
        ],
        [
            ("se2-pins", [("phandle", u32be(0x701)), ("pins", cstr_list("gpio10", "gpio11")), ("function", cstr_list("func3")), ("drive-strength", u32be(4))], []),
        ],
    )
    se = (
        "i2c@a90000",
        [
            ("compatible", cstr_list("qcom,geni-i2c")),
            ("reg", u32be(0xA90000, 0x4000)),
            ("clock-names", cstr_list("se")),
            ("clocks", u32be(0x60, 42)),
            ("pinctrl-0", u32be(0x701)),
            ("status", cstr_list("okay")),
        ],
        [],
    )
    soc = (
        "soc",
        [("#address-cells", u32be(1)), ("#size-cells", u32be(1)), ("ranges", b"")],
        [intc, gcc, tlmm, se],
    )
    return build_dtb(("", [("#address-cells", u32be(2)), ("#size-cells", u32be(2)), ("compatible", cstr_list("vendor,future"))], [soc]))


C_HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nami_fdt.h"
#include "nami_tlmm.h"
#include "nami_geni.h"

extern void nami_tlmm_host_reset(void);
extern void nami_tlmm_host_set_board(const char *soc, const char *pin_tiles_override,
    uint64_t base_pa, uint64_t south_pa, uint64_t west_pa, uint64_t east_pa, uint64_t north_pa,
    uint32_t irq);
extern bool nami_tlmm_host_probe(void);
extern uint64_t nami_tlmm_host_pin_pa(unsigned pin);
extern uint32_t nami_tlmm_host_summary_irq(void);
extern uint64_t nami_tlmm_host_tile_pa(unsigned tile);
extern bool nami_tlmm_host_used_fdt_reg_names(void);

extern void nami_geni_host_reset(void);
extern void nami_geni_host_set_board(const char *soc, const char *clk_override,
    const char *per_se_key, const char *per_se_val);

extern void nami_qcom_fdt_register(void);

static uint8_t *
load_file(const char *path, size_t *out_len)
{
	FILE *f = fopen(path, "rb");
	assert(f != NULL);
	fseek(f, 0, SEEK_END);
	long sz = ftell(f);
	assert(sz > 0);
	fseek(f, 0, SEEK_SET);
	uint8_t *buf = (uint8_t *)malloc((size_t)sz);
	assert(buf != NULL);
	assert(fread(buf, 1, (size_t)sz, f) == (size_t)sz);
	fclose(f);
	*out_len = (size_t)sz;
	return buf;
}

static void
load_dtb(const char *path)
{
	static uint8_t *prev = NULL;
	free(prev);
	size_t sz = 0;
	prev = load_file(path, &sz);
	nami_fdt_reset();
	nami_fdt_clear_resolvers();
	nami_qcom_fdt_register();
	assert(nami_fdt_init_blob(prev, sz));
}

int
main(int argc, char **argv)
{
	assert(argc == 6);
	const char *dtb_7250 = argv[1];
	const char *dtb_7150_aosp = argv[2];
	const char *dtb_7150_up = argv[3];
	const char *dtb_8150 = argv[4];
	const char *dtb_future = argv[5];

	/* 1. SM7250 (lito) single-region TLMM + child mux/config GENI pinctrl + GCC clocks */
	load_dtb(dtb_7250);
	nami_tlmm_host_reset();
	nami_geni_host_reset();
	assert(nami_tlmm_host_probe());
	assert(!nami_tlmm_host_used_fdt_reg_names());
	assert(nami_tlmm_host_summary_irq() == 240u);
	assert(nami_tlmm_host_tile_pa(1) == 0xf100000ULL); /* SOUTH */
	assert(nami_tlmm_host_tile_pa(2) == 0xf500000ULL); /* WEST */
	assert(nami_tlmm_host_tile_pa(3) == 0xf900000ULL); /* EAST */
	/* Spot-check pins including newly fixed pins from AOSP pinctrl-lito.c */
	assert(nami_tlmm_host_pin_pa(0)   == 0xf900000ULL + 0ULL * 0x1000ULL);   /* EAST */
	assert(nami_tlmm_host_pin_pa(6)   == 0xf500000ULL + 6ULL * 0x1000ULL);   /* WEST */
	assert(nami_tlmm_host_pin_pa(42)  == 0xf900000ULL + 42ULL * 0x1000ULL);  /* EAST */
	assert(nami_tlmm_host_pin_pa(46)  == 0xf500000ULL + 46ULL * 0x1000ULL);  /* WEST */
	assert(nami_tlmm_host_pin_pa(64)  == 0xf900000ULL + 64ULL * 0x1000ULL);  /* EAST */
	assert(nami_tlmm_host_pin_pa(79)  == 0xf100000ULL + 79ULL * 0x1000ULL);  /* SOUTH */
	assert(nami_tlmm_host_pin_pa(145) == 0xf500000ULL + 145ULL * 0x1000ULL); /* WEST */

	unsigned mux = 99;
	assert(nami_tlmm_resolve_func(42, "qup00", &mux) && mux == 1u);
	assert(nami_tlmm_resolve_func(49, "qup12", &mux) && mux == 2u);
	assert(nami_tlmm_resolve_func(63, "qup10", &mux) && mux == 3u);
	assert(nami_tlmm_resolve_func(42, "gpio",  &mux) && mux == 0u);
	assert(nami_tlmm_resolve_func(42, "func5", &mux) && mux == 5u);

	/* GENI SE0 SPI (skipping disabled i2c@880000), SE7 I2C, SE9 I2C */
	struct nami_geni_resolved_se res;
	assert(nami_geni_resolve_se_config(0x880000ULL, NAMI_GENI_PROTO_SPI, &res));
	assert(strcmp(res.name, "spi@880000") == 0);
	assert(res.pins_from_fdt && res.npins == 4u);
	assert(res.pins[0] == 42u && res.pins[1] == 43u && res.pins[2] == 44u && res.pins[3] == 45u);
	assert(res.pin_funcs[0] == 1u && res.pin_funcs[3] == 1u);
	assert(res.pin_drive == NAMI_GPIO_DRV_6MA);
	assert(res.clk_found && strcmp(res.clk_src, "fdt-clocks") == 0);
	assert(res.clk.vote_off == 0x52008u && res.clk.vote_bits == ((0xfu << 6) | (1u << 10)));
	assert(res.clk.rcg_off == 0x17010u && res.clk.nbranches == 3u && res.clk.branches[2] == 0x1700cu);

	assert(nami_geni_resolve_se_config(0x984000ULL, NAMI_GENI_PROTO_I2C, &res));
	assert(res.pins_from_fdt && res.npins == 2u && res.pins[0] == 6u && res.pins[1] == 7u);
	assert(res.pin_funcs[0] == 1u && res.pin_funcs[1] == 1u && res.pin_drive == NAMI_GPIO_DRV_2MA);
	assert(res.clk.vote_off == 0x52008u && res.clk.vote_bits == ((0xfu << 18) | (1u << 23)));
	assert(res.clk.rcg_off == 0x18140u && res.clk.nbranches == 5u && res.clk.branches[4] == 0x1813cu);

	assert(nami_geni_resolve_se_config(0x98c000ULL, NAMI_GENI_PROTO_I2C, &res));
	assert(res.pins_from_fdt && res.npins == 2u && res.pins[0] == 46u && res.pins[1] == 47u);
	assert(res.clk.vote_off == 0x52008u && res.clk.vote_bits == ((0xfu << 18) | (1u << 25)));
	assert(res.clk.rcg_off == 0x183a0u && res.clk.nbranches == 5u && res.clk.branches[4] == 0x1839cu);

	/* qcom_fdt board schema on SM7250 */
	uint64_t pa = 0;
	assert(nami_fdt_resolve_pa(NAMI_PA_TOUCH_SE, &pa) && pa == 0x880000ULL);
	assert(nami_fdt_resolve_pa(NAMI_PA_HAPTICS_SE, &pa) && pa == 0x98c000ULL);
	assert(nami_fdt_resolve_pa(NAMI_PA_MIC_SE, &pa) && pa == 0x984000ULL);

	/* 2. SM7150 AOSP (sunfish: qcom,sdmmagpie-pinctrl, qcom,gcc-sdmmagpie, SE7 clk_id=83, st,fts) */
	load_dtb(dtb_7150_aosp);
	nami_tlmm_host_reset();
	nami_geni_host_reset();
	assert(nami_tlmm_host_probe());
	assert(nami_tlmm_host_used_fdt_reg_names());
	assert(nami_tlmm_host_summary_irq() == 240u);
	assert(nami_tlmm_host_pin_pa(0)  == 0x03d00000ULL + 0ULL * 0x1000ULL);  /* SOUTH */
	assert(nami_tlmm_host_pin_pa(4)  == 0x03900000ULL + 4ULL * 0x1000ULL);  /* NORTH */
	assert(nami_tlmm_host_pin_pa(31) == 0x03500000ULL + 31ULL * 0x1000ULL); /* WEST */
	assert(nami_tlmm_host_pin_pa(118) == 0x03900000ULL + 118ULL * 0x1000ULL); /* NORTH */

	assert(nami_fdt_resolve_pa(NAMI_PA_TOUCH_SE, &pa) && pa == 0x89c000ULL); /* st,fts */
	assert(nami_geni_resolve_se_config(0x89c000ULL, NAMI_GENI_PROTO_SPI, &res));
	assert(res.pins_from_fdt && res.npins == 4u && res.pins[0] == 34u && res.pins[3] == 37u);
	assert(res.pin_drive == NAMI_GPIO_DRV_8MA);
	assert(res.clk_found && strcmp(res.clk_src, "fdt-clocks") == 0);
	assert(res.clk.vote_off == 0x5200cu && res.clk.vote_bits == ((0xfu << 6) | (1u << 17)));
	assert(res.clk.rcg_off == 0x17884u && res.clk.branches[4] == 0x17880u);

	/* Asymmetric qup14 pins on SM7150: gpio110/111 -> func 3, gpio112/113 -> func 2 */
	assert(nami_geni_resolve_se_config(0x998000ULL, NAMI_GENI_PROTO_SPI, &res));
	assert(res.npins == 4u && res.pins[0] == 110u && res.pins[3] == 113u);
	assert(res.pin_funcs[0] == 3u && res.pin_funcs[1] == 3u && res.pin_funcs[2] == 2u && res.pin_funcs[3] == 2u);
	assert(res.clk.vote_off == 0x5200cu && res.clk.vote_bits == ((0xfu << 18) | (1u << 28)));
	assert(res.clk.rcg_off == 0x18738u && res.clk.branches[4] == 0x18734u);

	/* 3. SM7150 upstream (qcom,sm7150-tlmm shifted reg-names + qcom,sm7150-gcc clk_id=73) */
	load_dtb(dtb_7150_up);
	nami_tlmm_host_reset();
	nami_geni_host_reset();
	assert(nami_tlmm_host_probe());
	assert(nami_tlmm_host_used_fdt_reg_names());
	assert(nami_tlmm_host_pin_pa(31) == 0x03510000ULL + 31ULL * 0x1000ULL);
	assert(nami_tlmm_host_pin_pa(4)  == 0x03920000ULL + 4ULL * 0x1000ULL);
	assert(nami_tlmm_host_pin_pa(0)  == 0x03d30000ULL + 0ULL * 0x1000ULL);
	assert(nami_fdt_resolve_pa(NAMI_PA_TLMM, &pa) && pa == 0x03510000ULL);
	assert(nami_fdt_resolve_pa(NAMI_PA_GCC, &pa) && pa == 0x100000ULL);
	assert(nami_geni_resolve_se_config(0x89c000ULL, NAMI_GENI_PROTO_SPI, &res));
	assert(res.clk_found && res.clk.rcg_off == 0x17884u && res.clk.branches[4] == 0x17880u);

	/* 4. SM8150 (flame: 4-tile reg-names, SE4 multi-phandle pinctrl, st,fts & cirrus,cs40l25a) */
	load_dtb(dtb_8150);
	nami_tlmm_host_reset();
	nami_geni_host_reset();
	assert(nami_tlmm_host_probe());
	assert(nami_tlmm_host_used_fdt_reg_names());
	assert(nami_tlmm_host_pin_pa(0)   == 0x03d00000ULL + 0ULL * 0x1000ULL);   /* SOUTH */
	assert(nami_tlmm_host_pin_pa(8)   == 0x03900000ULL + 8ULL * 0x1000ULL);   /* NORTH */
	assert(nami_tlmm_host_pin_pa(21)  == 0x03500000ULL + 21ULL * 0x1000ULL);  /* EAST */
	assert(nami_tlmm_host_pin_pa(105) == 0x03100000ULL + 105ULL * 0x1000ULL); /* WEST */
	assert(nami_tlmm_host_pin_pa(174) == 0x03900000ULL + 174ULL * 0x1000ULL); /* NORTH */

	assert(nami_fdt_resolve_pa(NAMI_PA_TOUCH_SE, &pa) && pa == 0x890000ULL);   /* st,fts */
	assert(nami_fdt_resolve_pa(NAMI_PA_HAPTICS_SE, &pa) && pa == 0xc80000ULL); /* cirrus,cs40l25a */
	assert(nami_fdt_resolve_pa(NAMI_PA_QUP0_WRAPPER, &pa) && pa == 0x8c0000ULL);

	assert(nami_geni_resolve_se_config(0x890000ULL, NAMI_GENI_PROTO_SPI, &res));
	assert(res.pins_from_fdt && res.npins == 4u);
	assert(res.pins[0] == 88u && res.pins[1] == 89u && res.pins[2] == 90u && res.pins[3] == 91u);
	assert(res.pin_funcs[0] == 2u && res.pin_funcs[3] == 2u); /* qup8 on SM8150 is mux 2! */
	assert(res.clk_found && res.clk.vote_off == 0x5200cu && res.clk.vote_bits == ((0x3u << 6) | (1u << 14)));
	assert(res.clk.rcg_off == 0x17608u && res.clk.branches[2] == 0x17604u);

	/* SM8150 wrap2 SE14 (0xc80000): asymmetric qup18 pins (gpio23 -> 2, gpio24 -> 3) */
	assert(nami_geni_resolve_se_config(0xc80000ULL, NAMI_GENI_PROTO_I2C, &res));
	assert(res.npins == 2u && res.pins[0] == 23u && res.pins[1] == 24u);
	assert(res.pin_funcs[0] == 2u && res.pin_funcs[1] == 3u);
	assert(res.clk.vote_off == 0x52014u && res.clk.vote_bits == ((1u << 1) | (1u << 2) | (1u << 4)));
	assert(res.clk.rcg_off == 0x1e148u && res.clk.branches[2] == 0x1e144u);

	/* 5. Synthetic future SoC: dynamic /chosen/nami-board tlmm-pin-tiles + geni-clk-override + warm fallback */
	load_dtb(dtb_future);
	nami_tlmm_host_reset();
	nami_tlmm_host_set_board("sm9999", "SWEN EWNS", 0, 0, 0, 0, 0, 0);
	assert(nami_tlmm_host_probe());
	assert(nami_tlmm_host_used_fdt_reg_names());
	assert(nami_tlmm_host_summary_irq() == 244u);
	assert(nami_tlmm_host_pin_pa(0) == 0x0f100000ULL + 0ULL * 0x1000ULL); /* S */
	assert(nami_tlmm_host_pin_pa(1) == 0x0f200000ULL + 1ULL * 0x1000ULL); /* W */
	assert(nami_tlmm_host_pin_pa(2) == 0x0f300000ULL + 2ULL * 0x1000ULL); /* E */
	assert(nami_tlmm_host_pin_pa(3) == 0x0f400000ULL + 3ULL * 0x1000ULL); /* N */
	assert(nami_tlmm_host_pin_pa(4) == 0x0f300000ULL + 4ULL * 0x1000ULL); /* E */
	assert(nami_tlmm_host_pin_pa(7) == 0x0f100000ULL + 7ULL * 0x1000ULL); /* S */

	/* Also verify hex: packed 2-bit override format (0xe4 = pin0:0(S), pin1:1(W), pin2:2(E), pin3:3(N)) */
	nami_tlmm_host_reset();
	nami_tlmm_host_set_board("sm9999", "hex:e4", 0, 0, 0, 0, 0, 0);
	assert(nami_tlmm_host_probe());
	assert(nami_tlmm_host_pin_pa(0) == 0x0f100000ULL + 0ULL * 0x1000ULL);
	assert(nami_tlmm_host_pin_pa(1) == 0x0f200000ULL + 1ULL * 0x1000ULL);
	assert(nami_tlmm_host_pin_pa(2) == 0x0f300000ULL + 2ULL * 0x1000ULL);
	assert(nami_tlmm_host_pin_pa(3) == 0x0f400000ULL + 3ULL * 0x1000ULL);

	/* GENI on unknown SoC without override -> graceful warm-clock fallback + FDT pinctrl still works */
	nami_geni_host_reset();
	nami_geni_host_set_board("sm9999", NULL, NULL, NULL);
	assert(nami_geni_resolve_se_config(0xa90000ULL, NAMI_GENI_PROTO_I2C, &res));
	assert(res.pins_from_fdt && res.npins == 2u && res.pins[0] == 10u && res.pins[1] == 11u);
	assert(res.pin_funcs[0] == 3u && res.pin_funcs[1] == 3u && res.pin_drive == NAMI_GPIO_DRV_4MA);
	assert(!res.clk_found && strcmp(res.clk_src, "warm-fallback") == 0);
	assert(res.clk.vote_off == 0u && res.clk.rcg_off == 0u && res.clk.nbranches == 0u);

	/* GENI on unknown SoC WITH /chosen/nami-board geni-clk-override -> exact clock override */
	nami_geni_host_set_board("sm9999", "0x880000:0x1,0x2,0x3;0xa90000:0x52020,0x3f,0x19100,0x19004,0x190fc", NULL, NULL);
	assert(nami_geni_resolve_se_config(0xa90000ULL, NAMI_GENI_PROTO_I2C, &res));
	assert(res.clk_found && strcmp(res.clk_src, "board-override") == 0);
	assert(res.clk.vote_off == 0x52020u && res.clk.vote_bits == 0x3fu && res.clk.rcg_off == 0x19100u);
	assert(res.clk.nbranches == 2u && res.clk.branches[0] == 0x19004u && res.clk.branches[1] == 0x190fcu);

	printf("SYS-46 C11 TLMM/GENI/QcomFDT unit tests PASSED\n");
	return 0;
}
"""


class Sys46QcomDataDrivenTests(unittest.TestCase):
    def test_c11_tlmm_geni_qcom_fdt_resolution(self):
        cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
        self.assertIsNotNone(cc, "host C compiler required")
        with tempfile.TemporaryDirectory(prefix="sys46-c11-") as td:
            tdp = Path(td)
            d_7250 = tdp / "sm7250.dtb"
            d_7150_a = tdp / "sm7150_aosp.dtb"
            d_7150_u = tdp / "sm7150_up.dtb"
            d_8150 = tdp / "sm8150.dtb"
            d_fut = tdp / "future.dtb"
            d_7250.write_bytes(make_sm7250_dtb())
            d_7150_a.write_bytes(make_sm7150_dtb(upstream=False))
            d_7150_u.write_bytes(make_sm7150_dtb(upstream=True))
            d_8150.write_bytes(make_sm8150_dtb())
            d_fut.write_bytes(make_synthetic_future_soc_dtb())

            harness = tdp / "test_sys46.c"
            harness.write_text(C_HARNESS, encoding="utf-8")
            exe = tdp / "test_sys46"
            cmd = [
                cc,
                "-std=c11",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-DNAMI_FDT_WITH_BOARD_SCHEMA",
                f"-I{CORE_DIR}",
                f"-I{QCOM_DIR}",
                f"-I{PEXPERT_INC}",
                f"-I{REPO_ROOT / 'xnu' / 'src' / 'pexpert'}",
                str(CORE_DIR / "nami_fdt.c"),
                str(QCOM_DIR / "nami_qcom_fdt.c"),
                str(QCOM_DIR / "nami_tlmm.c"),
                str(QCOM_DIR / "nami_geni.c"),
                str(harness),
                "-o",
                str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"compile failed:\n{r.stderr}")
            run = subprocess.run(
                [str(exe), str(d_7250), str(d_7150_a), str(d_7150_u), str(d_8150), str(d_fut)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(run.returncode, 0, f"test binary failed:\nstdout={run.stdout}\nstderr={run.stderr}")
            self.assertIn("PASSED", run.stdout)

    def test_mkadt_emits_display_panel_and_overrides_across_all_5_devices(self):
        expected_panels = {
            "redfin": ("s6e3hc2", 1080, 2340),
            "bramble": ("sofef01", 1080, 2340),
            "barbet": ("sofef01", 1080, 2400),
            "sunfish": ("sofef01", 1080, 2340),
            "flame": ("nt37280", 1080, 2280),
        }
        req_keys = mkadt.load_required_board_keys(repo_dir=REPO_ROOT)
        for dev, (panel, w, h) in expected_panels.items():
            data = mkadt.load_device_toml(repo_dir=REPO_ROOT, codename=dev)
            self.assertEqual(data["display"]["panel"], panel)
            self.assertEqual(data["display"]["width"], w)
            self.assertEqual(data["display"]["height"], h)
            root = mkadt.build(device_data=data)
            mkadt.apply_nami_board(root, device_data=data)
            blob = adt.serialize(root)
            parsed, _ = adt.parse(blob)
            chosen = next(c for c in parsed.children if c.name == "chosen")
            board = next(c for c in chosen.children if c.name == "nami-board")
            self.assertEqual(board.prop("display-panel"), panel.encode("ascii") + b"\0")
            fdt_only = bool((data.get("soc") or {}).get("fdt_first", False))
            mkadt.validate_nami_board_node(
                parsed,
                req_keys,
                fdt_only=fdt_only,
                board_only_addrs=(data.get("soc") or {}).get("board_only_addrs"),
                device_data=data,
            )

        # Verify optional tlmm_pin_tiles & geni_clk_override emission + non-Qcom validation
        synth = {
            "device": {"codename": "future", "model": "Future Phone", "soc": "sm9999"},
            "display": {"panel": "sofef01"},
            "boot": {"defaults": {"wdt": "-1"}},
            "soc": {
                "fdt_first": True,
                "tlmm_pin_tiles": "SWEN",
                "geni_clk_override": "0xa90000:0x52020,0x3f,0x19100",
            },
        }
        nb = mkadt.build_nami_board_node(synth, 42, fdt_only=True)
        self.assertEqual(nb.prop("display-panel"), b"sofef01\0")
        self.assertEqual(nb.prop("tlmm-pin-tiles"), b"SWEN\0")
        self.assertEqual(nb.prop("geni-clk-override"), b"0xa90000:0x52020,0x3f,0x19100\0")

    def test_mkadt_reserved_memory_dsi_pkt_mem_derivation(self):
        carve_7250 = mkadt.derive_reserved_memory_carveouts(make_sm7250_dtb())
        self.assertEqual(carve_7250["splash_fb"], 0xA0000000)
        self.assertEqual(carve_7250["splash_fb_size"], 0x2300000)
        self.assertEqual(carve_7250["dsi_pkt_mem"], 0xA22FF000)

        sunfish_dtb = make_sm7150_dtb(upstream=False)
        carve_7150 = mkadt.derive_reserved_memory_carveouts(sunfish_dtb)
        self.assertEqual(carve_7150["splash_fb"], 0x9C000000)
        self.assertEqual(carve_7150["splash_fb_size"], 0x1700000)
        self.assertEqual(carve_7150["dsi_pkt_mem"], 0x9D6FF000)

        # Auto-injection into /chosen/nami-board when fdt_source is passed on an FDT-first pack
        sunfish_data = mkadt.load_device_toml(repo_dir=REPO_ROOT, codename="sunfish")
        nb = mkadt.build_nami_board_node(sunfish_data, 77, fdt_only=True, fdt_source=sunfish_dtb)
        self.assertEqual(struct.unpack("<Q", nb.prop("dsi_pkt_mem"))[0], 0x9D6FF000)

    def test_soc_args_matches_st_fts_and_cirrus_cs40l25a(self):
        root_8150 = soc_args.parse(make_sm8150_dtb())
        rows = {k: hits for k, _, _, hits in soc_args.resolve(root_8150)}
        self.assertTrue(rows["touch_se"] and rows["touch_se"][0][0] == 0x890000)
        self.assertTrue(rows["haptics_se"] and rows["haptics_se"][0][0] == 0xC80000)

    def test_sibling_device_packs_hardware_accuracy_and_sync(self):
        sync = bdk.check_all_devices_kexts_sync(repo_root=REPO_ROOT)
        self.assertEqual(sync["registry_count"], 20)
        by_dev = {d["device"]: set(d["kexts"]) for d in sync["devices"]}
        self.assertNotIn("NamiTouchSecTS", by_dev["bramble"])
        self.assertIn("NamiRT5514", by_dev["bramble"])
        self.assertNotIn("NamiTouchSecTS", by_dev["barbet"])
        self.assertNotIn("NamiAmpCS35L41", by_dev["barbet"])
        self.assertIn("NamiRT5514", by_dev["barbet"])
        self.assertIn("NamiRT5514", by_dev["sunfish"])
        self.assertNotIn("NamiHapticDRV2624", by_dev["flame"])
        self.assertNotIn("NamiAmpCS35L41", by_dev["flame"])
        self.assertNotIn("NamiRT5514", by_dev["flame"])

        # Ensure stale A618/A640/IPA-missing claims were cleaned from sunfish & flame device.conf
        for dev in ("sunfish", "flame"):
            conf = (REPO_ROOT / "devices" / dev / "device.conf").read_text(encoding="utf-8")
            self.assertNotIn("needs live /sys/firmware/fdt dump, NamiMetal", conf)


if __name__ == "__main__":
    unittest.main()
