#!/usr/bin/env python3
"""Host unit tests for tools/fdt-to-device.py (synthetic Snapdragon DTBs compiled with dtc)."""

from __future__ import annotations

import importlib.util
import shutil
import subprocess
import sys
import tempfile
import tomllib
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO))
sys.path.insert(0, str(REPO / "tools"))


def _load_fdt_to_device():
    spec = importlib.util.spec_from_file_location("fdt_to_device", REPO / "tools" / "fdt-to-device.py")
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules["fdt_to_device"] = mod
    spec.loader.exec_module(mod)
    return mod


SM8250_DTS = r"""
/dts-v1/;
/ {
    #address-cells = <2>;
    #size-cells = <2>;
    model = "OnePlus 8 Pro (SM8250)";
    compatible = "oneplus,instantnoodlep", "qcom,sm8250";

    cpus {
        #address-cells = <2>;
        #size-cells = <0>;
        cpu@0 { device_type = "cpu"; compatible = "arm,cortex-a55"; reg = <0 0x000>; capacity-dmips-mhz = <512>; };
        cpu@1 { device_type = "cpu"; compatible = "arm,cortex-a55"; reg = <0 0x100>; capacity-dmips-mhz = <512>; };
        cpu@2 { device_type = "cpu"; compatible = "arm,cortex-a55"; reg = <0 0x200>; capacity-dmips-mhz = <512>; };
        cpu@3 { device_type = "cpu"; compatible = "arm,cortex-a55"; reg = <0 0x300>; capacity-dmips-mhz = <512>; };
        cpu@4 { device_type = "cpu"; compatible = "arm,cortex-a77"; reg = <0 0x400>; capacity-dmips-mhz = <900>; };
        cpu@5 { device_type = "cpu"; compatible = "arm,cortex-a77"; reg = <0 0x500>; capacity-dmips-mhz = <900>; };
        cpu@6 { device_type = "cpu"; compatible = "arm,cortex-a77"; reg = <0 0x600>; capacity-dmips-mhz = <900>; };
        cpu@7 { device_type = "cpu"; compatible = "arm,cortex-a77"; reg = <0 0x700>; capacity-dmips-mhz = <1024>; };
    };

    memory@80000000 {
        device_type = "memory";
        reg = <0x0 0x80000000 0x0 0x3bb00000>,
              <0x0 0xc0000000 0x1 0x40000000>;
    };

    reserved-memory {
        #address-cells = <2>;
        #size-cells = <2>;
        ranges;
        cont_splash_region@9c000000 {
            reg = <0x0 0x9c000000 0x0 0x2400000>;
        };
    };

    timer {
        compatible = "arm,armv8-timer";
        interrupts = <1 13 0xf08>, <1 14 0xf08>, <1 3 0xf08>, <1 10 0xf08>;
    };

    soc@0 {
        #address-cells = <2>;
        #size-cells = <2>;
        ranges;

        intc: interrupt-controller@17a00000 {
            compatible = "arm,gic-v3";
            #interrupt-cells = <3>;
            interrupt-controller;
            reg = <0 0x17a00000 0 0x10000>, <0 0x17a60000 0 0x100000>;
        };

        kgsl: qcom,kgsl-3d0@3d00000 {
            compatible = "qcom,kgsl-3d0";
            reg = <0 0x3d00000 0 0x40000>, <0 0x3de0000 0 0x8000>;
            reg-names = "kgsl_3d0_reg_memory", "rscc";
            qcom,chipid = <0x06050002>;
            interrupt-parent = <&intc>;
            interrupts = <0 300 4>;
        };

        mdss: qcom,mdss_mdp@ae00000 {
            compatible = "qcom,sde-kms";
            reg = <0 0xae00000 0 0x84000>;
            interrupt-parent = <&intc>;
            interrupts = <0 83 4>;
        };

        dsi_panel: qcom,mdss_dsi_samsung_sofef01 {
            qcom,mdss-dsi-panel-name = "sofef01 cmd mode dsi panel";
            qcom,mdss-dsi-panel-physical-type = "oled";
            qcom,mdss-pan-physical-width-dimension = <70>;
            qcom,mdss-pan-physical-height-dimension = <155>;
            timings {
                timing@0 {
                    qcom,mdss-dsi-panel-width = <1440>;
                    qcom,mdss-dsi-panel-height = <3168>;
                    qcom,mdss-dsi-panel-framerate = <120>;
                };
            };
        };

        dsi_display: qcom,dsi-display-primary {
            compatible = "qcom,dsi-display";
            label = "primary";
            qcom,dsi-default-panel = <&dsi_panel>;
        };

        spmi: qcom,spmi@c440000 {
            compatible = "qcom,spmi-pmic-arb";
            reg = <0 0xc440000 0 0x1100>, <0 0xc600000 0 0x2000000>;
            reg-names = "core", "chnls";
            interrupt-parent = <&intc>;
            interrupts = <0 481 4>;
        };

        ufshc: ufshc@1d84000 {
            compatible = "qcom,ufshc";
            reg = <0 0x1d84000 0 0x3000>;
            interrupt-parent = <&intc>;
            interrupts = <0 265 4>;
        };

        dwc3: dwc3@a600000 {
            compatible = "snps,dwc3";
            reg = <0 0xa600000 0 0xcd00>;
            interrupt-parent = <&intc>;
            interrupts = <0 240 4>;
        };

        tlmm: pinctrl@f100000 {
            compatible = "qcom,sm8250-pinctrl";
            reg = <0 0xf100000 0 0x300000>;
        };
    };
};
"""


@unittest.skipUnless(shutil.which("dtc"), "dtc not installed")
class TestFdtToDevice(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.mod = _load_fdt_to_device()
        cls.td = tempfile.TemporaryDirectory(prefix="fdt2dev-test-")
        dts = Path(cls.td.name) / "sm8250.dts"
        cls.dtb = Path(cls.td.name) / "sm8250.dtb"
        dts.write_text(SM8250_DTS, encoding="utf-8")
        subprocess.run(["dtc", "-I", "dts", "-O", "dtb", "-o", str(cls.dtb), str(dts)],
                       check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.td.cleanup()

    def test_generates_complete_sm8250_pack_and_validates_with_mkadt(self):
        pack = self.mod.generate_device_pack(self.dtb.read_bytes())
        self.assertEqual(pack["identity"]["codename"], "instantnoodlep")
        self.assertEqual(pack["identity"]["vendor"], "OnePlus")
        self.assertEqual(pack["identity"]["soc"], "sm8250")
        self.assertEqual(pack["identity"]["gpu"], "Adreno 650")
        self.assertEqual(pack["identity"]["gpu_chip_id"], 0x06050002)

        # 3-cluster E/M/P topology inferred from capacity-dmips-mhz
        self.assertEqual(pack["cpu"]["cpus"], 8)
        self.assertTrue(pack["cpu"]["amp"])
        self.assertEqual(pack["cpu"]["amp_first_p"], 4)
        self.assertEqual(pack["cpu"]["cpu_clusters"], ["E", "E", "E", "E", "M", "M", "M", "P"])
        self.assertEqual(pack["vtimer_intid"], 19)

        # Memory & splash inferred cleanly
        self.assertEqual(pack["memory"]["high_phys_base"], 0x100000000)
        self.assertEqual(pack["memory"]["high_mem_size"], 0x100000000 - 0x1400000)
        self.assertEqual(pack["memory"]["early_fb_pa"], 0x9C000000)
        self.assertEqual(pack["memory"]["splash_fb_size"], 0x2400000)

        # Kexts matched against central registry; redfin-only peripherals excluded
        self.assertIn("NamiCoreCrypto", pack["kexts"])
        self.assertIn("NamiAMFI", pack["kexts"])
        self.assertIn("QcomSoC", pack["kexts"])
        self.assertIn("QcomAdrenoA6xx", pack["kexts"])
        self.assertIn("QcomDisplayMDSS", pack["kexts"])
        self.assertIn("NamiPMICQcom", pack["kexts"])
        self.assertNotIn("NamiPanelS6E3HC2", pack["kexts"])
        self.assertNotIn("NamiRT5514", pack["kexts"])
        self.assertNotIn("NamiFPC", pack["kexts"])

        # Written pack parses cleanly with installer.catalog + tools/mkadt.py
        with tempfile.TemporaryDirectory(prefix="fdt2dev-out-") as out_root:
            dev_dir = Path(out_root) / "instantnoodlep"
            written = self.mod.write_device_pack(pack, dev_dir)
            self.assertEqual(len(written), 4)
            self.mod.validate_generated_pack(pack, Path(out_root))

            # Refuses overwrite without --force
            with self.assertRaises(FileExistsError):
                self.mod.write_device_pack(pack, dev_dir, force=False)

            parsed = tomllib.loads((dev_dir / "device.toml").read_text(encoding="utf-8"))
            self.assertEqual(parsed["display"]["width"], 1440)
            self.assertEqual(parsed["display"]["height"], 3168)
            self.assertEqual(parsed["display"]["refresh_hz"], 120)
            self.assertEqual(parsed["soc"]["addrs"]["gpu"], 0x3D00000)
            self.assertEqual(parsed["soc"]["irqs"]["ufs"], 297)

    def test_cli_check_adt_and_json(self):
        r = subprocess.run(
            [sys.executable, str(REPO / "tools" / "fdt-to-device.py"), str(self.dtb), "--check-adt", "--json"],
            capture_output=True, text=True, check=True,
        )
        self.assertIn('"instantnoodlep"', r.stdout)
        self.assertIn('"QcomAdrenoA6xx"', r.stdout)

    def test_sm7250_coalesces_split_memory_and_matches_registry_kexts(self):
        sm7250_dts = r"""
        /dts-v1/;
        / {
            #address-cells = <2>;
            #size-cells = <2>;
            model = "Google Inc. MSM sm7250 v2 Redfin PVT";
            compatible = "google,redfin-sm7250", "qcom,sm7250";
            cpus {
                #address-cells = <2>;
                #size-cells = <0>;
                cpu@0 { device_type = "cpu"; compatible = "arm,cortex-a55"; reg = <0 0>; };
                cpu@1 { device_type = "cpu"; compatible = "arm,cortex-a55"; reg = <0 1>; };
                cpu@2 { device_type = "cpu"; compatible = "arm,cortex-a55"; reg = <0 2>; };
                cpu@3 { device_type = "cpu"; compatible = "arm,cortex-a55"; reg = <0 3>; };
                cpu@4 { device_type = "cpu"; compatible = "arm,cortex-a55"; reg = <0 4>; };
                cpu@5 { device_type = "cpu"; compatible = "arm,cortex-a55"; reg = <0 5>; };
                cpu@6 { device_type = "cpu"; compatible = "arm,cortex-a76"; reg = <0 6>; };
                cpu@7 { device_type = "cpu"; compatible = "arm,cortex-a76"; reg = <0 7>; };
            };
            memory {
                device_type = "memory";
                reg = <0x0 0x80000000 0x0 0x3bb00000>,
                      <0x0 0xc0000000 0x0 0xc0000000>,
                      <0x1 0x80000000 0x1 0x00000000>;
            };
            soc@0 {
                #address-cells = <2>; #size-cells = <2>; ranges;
                gpu@3d00000 { compatible = "qcom,kgsl-3d0"; reg = <0 0x3d00000 0 0x40000>; qcom,chipid = <0x06020000>; };
                mdp@ae00000 { compatible = "qcom,sde-kms"; reg = <0 0xae00000 0 0x84000>; };
                icnss@18800000 { compatible = "qcom,icnss"; reg = <0 0x18800000 0 0x10000>; };
                lpass@0 { compatible = "qcom,lpass"; };
                ipa@1e40000 { compatible = "qcom,ipa"; };
                vidc@aa00000 { compatible = "qcom,msm-vidc"; };
                spmi@c440000 { compatible = "qcom,spmi-pmic-arb"; reg = <0 0xc440000 0 0x1000>; reg-names = "core"; };
                panel_s6e3hc2 { compatible = "samsung,s6e3hc2"; };
                ts@48 { compatible = "sec,sec_ts"; };
                amp@40 { compatible = "cirrus,cs35l41"; };
                hap@5a { compatible = "ti,drv2624"; };
                nfc@8 { compatible = "st,st21nfc"; };
                fpc@0 { compatible = "fpc,fpc1020"; };
                mic@57 { compatible = "realtek,rt5514"; };
            };
        };
        """
        dts = Path(self.td.name) / "sm7250.dts"
        dtb = Path(self.td.name) / "sm7250.dtb"
        dts.write_text(sm7250_dts, encoding="utf-8")
        subprocess.run(["dtc", "-I", "dts", "-O", "dtb", "-o", str(dtb), str(dts)], check=True, capture_output=True)
        pack = self.mod.generate_device_pack(dtb.read_bytes())
        self.assertEqual(pack["identity"]["codename"], "redfin")
        self.assertEqual(pack["memory"]["high_phys_base"], 0x100000000)
        self.assertEqual(pack["memory"]["high_mem_size"], 0x17EC00000)
        self.assertEqual(pack["memory"]["panic_log_pa"], 0x27F000000)
        self.assertEqual(pack["cpu"]["amp_first_p"], 6)
        self.assertEqual(len(pack["kexts"]), 17)
        # Every selected kext must exist in the central kexts/ registry
        registry = {p.parent.name for p in (REPO / "kexts").rglob("kext.toml")}
        self.assertTrue(set(pack["kexts"]).issubset(registry), set(pack["kexts"]) - registry)


if __name__ == "__main__":
    unittest.main()
