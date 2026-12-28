# NamiOS kext SDK

Everything needed to compile a drop-in kext (`.kext`) for NamiOS without building the kernel first, except the compiler:

- `include/nami/core/`, `include/pexpert/`: NamiOS's kext interface
- `include/Kernel.framework/`, `include/EXTERNAL_HEADERS/`: the headers of the open-source XNU kernel this release is built from
- `kpi-exports.txt`: the kernel functions a kext may call
- `tools/`: `mk-nami-kext.py` compiles a kext, `nami-kext-link.py` inspects and checks it

You need Python 3, a clang that accepts `-mkernel` and `-fapple-kext` for arm64 iOS, and Apple's open-source linker
(cctools `ld64`). The NamiOS repository's `tools/agent/localbuild/setup.sh` builds both. If they are not in
`~/redfin27-build/toolchain`, name them with `XNU_CLANG` and `XNU_LD`.

```bash
python3 tools/mk-nami-kext.py -o MyDriver.kext my_driver.c
python3 tools/nami-kext-link.py inspect MyDriver.kext
gunzip -k kernel.development.nami.gz       # the driverless kernel of the same release
python3 tools/nami-kext-link.py check --kernel kernel.development.nami MyDriver.kext
```

Not included: `corecrypto`, because Apple does not allow its headers to be passed on. The few XNU headers that include it
(`libkern/crypto/*`, `sys/cprotect.h`) do not compile with this SDK.

The XNU headers are as a kernel build installs them, except that private e-mail addresses in comments were removed.
`TargetConditionals.h` is NamiOS's own.

How to write a kext: `docs/building-and-releasing-kexts.md` in the NamiOS repository. Licences: `licenses/`.
