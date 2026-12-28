# NamiOS documentation

**Start here**

| You want to | Read |
|---|---|
| See what works | [Main README](../README.md#status), [Pixel 5 details](devices/redfin.md) |
| Install NamiOS from your own files | [installer/README.md](../installer/README.md) |
| Bring NamiOS to another phone | [porting-to-your-device.md](porting-to-your-device.md) |
| Write, build or release a driver | [building-and-releasing-kexts.md](building-and-releasing-kexts.md), [kexts/README.md](../kexts/README.md) |
| Build the kernel, shim or Metal driver | [tools/agent/localbuild/README.md](../tools/agent/localbuild/README.md) |
| Send a change | [CONTRIBUTING.md](../CONTRIBUTING.md) |
| Change the project website | [site/README.md](../site/README.md) |

**How it works**

- [namios-architecture.md](namios-architecture.md): layers, where hardware facts come from, kexts, names
- [ios27-bringup.md](ios27-bringup.md): what iOS 27.3 needs from the kernel, and how it differs from iOS 16.7
- [xnu/README.md](../xnu/README.md): the kernel source and the rules for Apple's files
- [metal/README.md](../metal/README.md): the Adreno Metal driver
- [profiles/README.md](../profiles/README.md): data for one iOS build, for features the kernel adjusts in memory
- [phone/store/README.md](../phone/store/README.md): Apple Account and App Store support

**Look things up**

- [tools.md](tools.md): every script and on-phone program, by purpose (generated)
- [learnings/INDEX.md](learnings/INDEX.md): what we found out about iOS 27.3 and the hardware, by topic. Search here before you work something out
  again
- [gpu-perf-guide.md](gpu-perf-guide.md): measuring graphics performance
- [gpu-driver-audit-2026-12.md](gpu-driver-audit-2026-12.md): review of the Metal driver, December 2026 (a dated report)
- [tasks/INDEX.md](../tasks/INDEX.md): open and finished work
