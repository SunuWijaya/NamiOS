# Project website

Three static pages, published with GitHub Pages: about, download (pick a phone, get its newest release) and kexts. They load nothing
from other hosts.

```bash
python3 tools/build-site.py --out /tmp/site && python3 -m http.server -d /tmp/site    # look at it: http://localhost:8000
python3 tools/build-site.py --check                                                  # check the sources, no network
```

Do not type facts into the pages if they exist elsewhere. [`tools/build-site.py`](../tools/build-site.py) collects them:

| On the site | Comes from |
|---|---|
| Phones and their kexts | `devices/<codename>/device.toml` and `kexts.toml` |
| What each kext does | `kexts/**/kext.toml` |
| What works, partly works | The two tables under Status in the main [README](../README.md); keep their headings and columns |
| Downloads | The newest GitHub release that has `namios-kexts-<codename>-*` and `namios-oss-*`. Kernel and kexts always come from one release |
| Installer | The newest release with `NamiOS-Installer-<system>` files, which [`installer.yml`](../.github/workflows/installer.yml) builds and adds |
| Community kexts | [`kexts/community/*.toml`](../kexts/community/README.md); also published as `catalog.json`, which the installer reads |

[`.github/workflows/pages.yml`](../.github/workflows/pages.yml) publishes the site when `main` changes one of these sources, and when a
release is published, edited or deleted. Repository setting it needs, once: Settings, Pages, Source: "GitHub Actions".
