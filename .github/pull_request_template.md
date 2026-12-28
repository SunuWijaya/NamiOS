## Summary

<!-- What does this PR add or fix, and why? Keep PRs focused on one device pack, one driver backend, or one generic fix. -->

## PR Type

- [ ] New / updated device pack (`devices/<codename>/`)
- [ ] New / updated pluggable driver, kext, or hardware catalog entry (`qcom/`, `periph/`, `metal/`)
- [ ] Generic base kernel, boot shim, installer, or tooling improvement (`core/`, `shim/`, `installer/`, `tools/`)
- [ ] Documentation / tests

## Verification Level

<!-- Check all that apply and name the exact device / commit / QEMU command used. Never claim hardware verification for host-only work. -->

- [ ] `host-only` (audits / unit tests / `tools/qemu-smoke.py`)
- [ ] `verified (driver)` (kernel probe / sysctl / klog on real hardware: `<device>`)
- [ ] `verified (userland)` (seen working from iOS app / daemon / UI on `<device>`)
- [ ] `human-verified` (hands-on test on `<device>`)

**Evidence (command outputs / logs / hardware details):**

## Upstream Standards Checklist

- [ ] Zero hardcoded board facts or per-device `#ifdef`s in `core/`, `osfmk/platform/nami/`, general `iokit/`, `shim/`, or `installer/`
- [ ] Zero proprietary Apple/OEM/Qualcomm binaries, firmware blobs, raw DTBs, serials, or credentials (`python3 tools/agent/secret-scan.py --staged` clean)
- [ ] `python3 tools/validate-repo.py`, `python3 tools/build-device-kexts.py --all-devices --check-sync`, `pytest -q installer/tests`, and `tools/tests` pass
- [ ] *(If `xnu/src/` changed)* `tools/layer-audit.py --check` (`call: 0, kpi: 0`), `tools/check-nami-abi.py --check`, `tools/xnu-diff-audit.py --check`, and `tools/qemu-smoke.py` pass
- [ ] *(If AI-assisted)* Agent followed [`AGENTS.md`](../AGENTS.md) and [`CONTRIBUTING.md`](../CONTRIBUTING.md); diff and verification outputs were reviewed before opening this PR
