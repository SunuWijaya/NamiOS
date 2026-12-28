# Contributing to NamiOS

**Please contribute upstream instead of forking and diverging.**

NamiOS is designed from the ground up so new devices live cleanly in `devices/<codename>/` and reusable hardware
backends live behind versioned `core/nami_*.h` kext interconnects (`qcom/`, `periph/`). When you upstream your device
pack, panel driver, IPA/GPU catalog entry, or generic kernel fix, **your device stays compatible with every future
kernel, Metal, iOS, and installer improvement** — and every other porter benefits from your work too.

---

## 1. What makes a great upstream PR

Keep each PR focused on **one** of these clean scopes:

| PR Type | What goes in the PR | Key Guides |
|---|---|---|
| **A. New Device Pack** | `devices/<codename>/{device.toml,kexts.toml,device.conf,pull-soc.sh}` selecting existing kexts from `kexts/`; `tools/fdt-to-device.py` writes a first version (plus optional custom bootfish entry in `xnu/src/bsd/dev/nami/core/nami_bootfish_art.h`) | [Porting to Your Device](docs/porting-to-your-device.md) |
| **B. Pluggable Driver / Kext / Catalog Entry** | A new kext in `kexts/{base,soc/<vendor>,periph/<type>}/<Name>/kext.toml` (panel driver, peripheral IC driver, non-Qualcomm backend behind `core/nami_*.h`), IPA version row (`qcom/nami_ipa.c`), or Adreno `ChipInfo` row (`metal/include/hakios-metal/a6xx_compute.hpp`) | [Building, Creating & Releasing Kexts](docs/building-and-releasing-kexts.md), [`kexts/README.md`](kexts/README.md) |
| **C. Generic Core / Shim / Installer / Tooling Fix** | Improvements to `core/`, `osfmk/platform/nami/`, `shim/`, `installer/`, or `tools/` that work across all devices without breaking existing packs | [NamiOS Architecture](docs/namios-architecture.md) |

If NamiOS does not start on your phone, open an issue with the file that
[`ios27-installer report`](installer/README.md#when-a-boot-fails) writes. It says how far the boot got, and has serial numbers
and other private data removed.

---

## 2. Non-negotiable standards (enforced by audits)

Every PR — whether written by hand or with an AI coding agent — must satisfy these six rules:

1. **Keep the base kernel and boot shim generic.**
   - Zero device-specific `#ifdef`s or hardcoded MMIO addresses, IRQs, SMMU stream IDs, RAM sizes, or panel dimensions
     in `core/`, `osfmk/platform/nami/`, general `iokit/`, `shim/`, or `installer/`.
   - Board facts belong in `devices/<codename>/device.toml` (or discovered dynamically from the bootloader's live Linux
     FDT via `core/nami_fdt`).
2. **One-way layering, kext KPIs, and versioned ABIs.**
   - Drivers in `qcom/` and `periph/` may call `core/`; general code must **never** call a hardware driver by name.
   - Use Apple kext-exported KPIs (`xnu/src/config/*.exports`) or `core/nami_kpi.{h,c}`.
   - Every registration ops struct uses `NAMI_ABI_HEADER` (`NAMI_OPS_INIT`) and fails closed on ABI mismatch.
   - Every driver must **cope with missing hardware** (log one line and do not start — never panic).
3. **Keep Apple kernel diffs minimal and iOS userland untouched.**
   - Put logic in our own `nami/` files, not Apple's files.
   - Make iOS work through the kernel/ADT/drivers — do not patch Apple userland binaries or plists.
4. **Zero proprietary, copyrighted, or device-private files (strict!).**
   - **Never** commit Apple IPSWs, DMGs, AEAs, ADTs, shared caches, kernelcaches, or FairPlay assets.
   - **Never** commit OEM/Qualcomm firmware blobs (`.mbn`, `.mdt`, `.b00`+, `.fw`, `.bin`, `.acdb`).
   - **Never** commit raw `/sys/firmware/fdt` DTBs (they contain device serial numbers), IMEIs, Wi-Fi passwords, or
     Apple ID info.
   - Always enable the repo hooks (`git config core.hooksPath tools/hooks`) or run `secret-scan.py --staged` yourself.
5. **Do not regress existing devices or the zero-driver kernel.**
   - `NAMI_NO_DRIVERS=1` must keep booting cleanly on QEMU `virt` (`tools/qemu-smoke.py`).
   - Existing device packs (`devices/redfin/`, etc.) and `installer/tests` must keep passing.
6. **Be explicit and honest about verification level.**
   - State clearly in your PR what was verified as:
     - **`host-only`** (builds, host unit tests, `qemu-smoke.py`)
     - **`verified (driver)`** (kernel probe, sysctl, klog, register read on real hardware)
     - **`verified (userland)`** (working from iOS itself: app, daemon, UI, screenshot)
     - **`human-verified`** (hands-on audio/haptics/camera/call/display check on a real phone)
   - Never mark a device pack or driver as "working" on hardware if it was only compiled or booted on QEMU; mark
     untested packs `status = "experimental"` honestly.

---

## 3. Guidelines for AI-assisted contributions

AI coding agents (Claude, Gemini, Codex, Antigravity, etc.) are very welcome here — **when guided to follow NamiOS's
architecture instead of hacking around it:**

- **Point your agent at these files first:** [`AGENTS.md`](AGENTS.md) (most agents load it by themselves; `MAINTAINER.md` is not
  for you, it describes the maintainer's own machine), [`CONTRIBUTING.md`](CONTRIBUTING.md),
  [`docs/namios-architecture.md`](docs/namios-architecture.md), and either
  [`docs/porting-to-your-device.md`](docs/porting-to-your-device.md) or
  [`docs/building-and-releasing-kexts.md`](docs/building-and-releasing-kexts.md).
- **Work cleanly on a feature branch** from up-to-date `main` and open an upstream PR rather than letting a private
  fork accumulate device-specific hacks.
- **Keep PRs focused and reviewable:** one device pack, one driver backend, or one generic fix per PR. Avoid massive
  unrelated rewrites or sweeping renames mixed into feature PRs (follow the touch-driven rule in `AGENTS.md`).
- **Verify every claim before opening the PR:** run the audit suite below and paste real command output / hardware logs
  in your PR description — never paste unverified AI claims or copy-paste code from third-party repos without proper
  licensing and attribution in [`CREDITS.md`](CREDITS.md).

---

## 4. Pre-PR verification checklist

Run the applicable checks from the repo root before opening your PR. GitHub runs the first group again, and builds the Apple device
tree of every pack:

```bash
# Always run (security, repo integrity, kext registry sync, installer, host tests)
python3 tools/agent/secret-scan.py --staged
python3 tools/validate-repo.py    # a new script also needs a line in GROUPS of tools/agent/tools-doc.py, then run that file
python3 tools/build-device-kexts.py --all-devices --check-sync
python3 tools/check-nami-abi.py --check
python3 tools/layer-audit.py --check --source-only
python3 tools/xnu-diff-audit.py --check
python3 -m pytest -q installer/tests
python3 -m unittest discover -s tools/tests -p 'test_*.py'

# Whenever touching xnu/src/ (build it first: tools/agent/localbuild/README.md)
python3 tools/layer-audit.py --check                             # all checks; needs a full kernel build
python3 tools/build-device-kexts.py --device redfin --out /tmp/kexts   # needs a NAMI_NO_DRIVERS=1 build
python3 tools/qemu-smoke.py

# Whenever adding or editing a bootfish entry in nami_bootfish_art.h
mkdir -p /tmp/bf && cc -O2 -Wall -Wextra -o /tmp/bf-test tools/tests/bootfish-render.c && /tmp/bf-test /tmp/bf && rm -rf /tmp/bf /tmp/bf-test

# Whenever adding or editing devices/<codename>/device.toml
python3 tools/mkadt.py /tmp/check.adt --device <codename> --highmem && rm -f /tmp/check.adt
```

Thank you for helping make NamiOS work cleanly across more devices!
