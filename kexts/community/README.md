# Community kexts

Kexts that other people build and host. The website and the installer list them next to the NamiOS kexts; none exist yet. A file here is only an
entry in that list: the code and the `.kext` stay in the author's own repository.

**A kext runs inside the kernel and can read and change everything on the phone.** NamiOS checks an entry's format, not the
kext's code. Install one only if you trust its author.

If your driver is for a chip that other phones have too, consider sending it upstream instead ([CONTRIBUTING.md](../../CONTRIBUTING.md)).
Then it is built and checked with every release.

## Add yours

1. Build and check the kext: [docs/building-and-releasing-kexts.md](../../docs/building-and-releasing-kexts.md).
2. Publish the `.kext` and its source, for example as a GitHub release. The file behind the link must never change; a new version
   gets a new link.
3. Send a pull request with one file, `kexts/community/<Name>.toml`:

```toml
[kext]
name = "MyTouchFTM5"              # the file's name; not the name of a NamiOS kext
version = "1.0.0"
author = "your GitHub name"
description = "One sentence: what it drives"
license = "MIT"
source = "https://github.com/you/my-kext"
kpi_abi_version = 1               # NAMI_KPI_ABI_VERSION it was built against
devices = ["bramble", "barbet"]   # codenames from devices/, or ["any"]
verification = "host-only"        # host-only | verified (driver) | verified (userland) | human-verified
tested_on = []                    # codenames it ran on; required unless host-only
replaces = ""                     # optional: the NamiOS kext to leave out when using this one

[download]
url = "https://github.com/you/my-kext/releases/download/v1.0.0/MyTouchFTM5.kext"
sha256 = "..."                    # sha256sum MyTouchFTM5.kext
size_bytes = 21836
```

4. Check it with `python3 tools/build-site.py --check`. GitHub runs the same check on your pull request.

No Apple files, firmware or device dumps, neither in the kext nor in the repository it links to.
