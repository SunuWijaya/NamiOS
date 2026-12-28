#!/usr/bin/env python3
"""SYS-49: releases take only current builds, and redfin.toml must hold what finished tasks left on the phone."""
import gzip
import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
from installer import InstallerError  # noqa: E402
from installer import release_builds as rb  # noqa: E402

spec = importlib.util.spec_from_file_location("record_check", ROOT / "tools" / "agent" / "record-check.py")
rc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(rc)


class ReleaseBuilds(unittest.TestCase):
    def setUp(self):
        td = tempfile.TemporaryDirectory(prefix="sys49-")
        self.addCleanup(td.cleanup)
        self.repo, self.pf, self.work = (Path(td.name) / n for n in ("repo", "pf", "work"))
        for rel in ("xnu/src/a.c", "shim/a.c", "metal/a.cpp", "phone/a.c", "kexts/a/kext.toml", "devices/redfin/kexts.toml"):
            self.write(self.repo / rel, "1")
        self.git("init", "-q")
        self.old = self.commit()
        for target, f in (("xnu", "kernel.development.nami.gz"), ("shim", "shim-Image.lz4"),
                          ("metal-mesa", "bench/NamiMetal.bundle/NamiMetal"), ("ios27-userland", "var/local/bin/namictl")):
            self.build(target, f, self.old)

    @staticmethod
    def write(p, text):
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(gzip.compress(text.encode()) if p.suffix == ".gz" else text.encode())

    def git(self, *a):
        env = {**os.environ, "GIT_CONFIG_GLOBAL": "/dev/null", "GIT_CONFIG_SYSTEM": "/dev/null"}
        return subprocess.run(["git", "-C", str(self.repo), "-c", "user.name=t", "-c", "user.email=t@example.com", *a],
                              check=True, capture_output=True, text=True, env=env).stdout.strip()

    def commit(self):
        self.git("add", "-A")
        self.git("commit", "-qm", "x")
        return self.git("rev-parse", "HEAD")

    def build(self, target, f, sha, result="ok"):
        d = self.pf / "builds" / target / (sha[:10] + ("-nodrivers" if target == "xnu" else ""))
        self.write(d / f, sha)
        (d / "BUILD.txt").write_text(f"source {sha}\nresult {result}\n")
        if target == "ios27-userland":
            self.write(d / "System/Library/Audio/Plug-Ins/HAL/RedwoodAudio.driver/RedwoodAudio", "a")

    def stage(self, **kw):
        return rb.stage_current_builds(self.repo, self.pf, self.work, log=lambda _: None, **kw)

    def test_current_builds_are_taken(self):
        self.write(self.repo / "metal/README.md", "docs do not make a build old")
        self.commit()
        pf, kernel = self.stage()
        self.assertEqual(kernel.read_text(), self.old)
        self.assertTrue(list(pf.glob("builds/hmetal-mesa/*/bench/NamiMetal.bundle/NamiMetal")))

    def test_old_metal_driver_is_refused(self):
        """What went wrong in v27.3-alpha3."""
        self.write(self.repo / "metal/a.cpp", "2")
        new = self.commit()
        with self.assertRaisesRegex(InstallerError, r"No current metal-mesa build.*metal/a\.cpp.*build\.sh metal-mesa"):
            self.stage()
        self.build("metal-mesa", "bench/NamiMetal.bundle/NamiMetal", new, result="FAILED")
        with self.assertRaises(InstallerError):
            self.stage()

    def test_newer_build_of_other_sources_is_passed_over(self):
        self.git("checkout", "-qb", "other")
        self.write(self.repo / "metal/a.cpp", "3")
        other = self.commit()
        self.git("checkout", "-q", "-")
        self.build("metal-mesa", "bench/NamiMetal.bundle/NamiMetal", other)
        pf, _ = self.stage()
        self.assertEqual([p.name for p in pf.glob("builds/hmetal-mesa/*")], [self.old[:10]])

    def test_uncommitted_source_and_foreign_kernel_are_refused(self):
        self.write(self.pf / "k", "another kernel")
        with self.assertRaisesRegex(InstallerError, "not the kernel"):
            self.stage(generic_kernel=self.pf / "k")
        self.write(self.repo / "phone/a.c", "2")
        with self.assertRaisesRegex(InstallerError, "Uncommitted"):
            self.stage()

    def test_kexts(self):
        d = self.pf / "kexts"
        entry = {"name": "NamiA", "git_sha": self.old, "dirty": False, "sources": ["xnu/src/a.c"]}
        self.write(d / "kexts-manifest.json", json.dumps({"kext_entries": [entry]}))
        rb.check_kexts(self.repo, d, "redfin")
        self.write(self.repo / "xnu/src/b.h", "a header any kext may include")
        self.commit()
        with self.assertRaisesRegex(InstallerError, "NamiA.*out of date"):
            rb.check_kexts(self.repo, d, "redfin")
        self.write(d / "kexts-manifest.json", json.dumps({"kext_entries": [{**entry, "dirty": True}]}))
        with self.assertRaisesRegex(InstallerError, "uncommitted"):
            rb.check_kexts(self.repo, d, "redfin")


class RecordCheck(unittest.TestCase):
    M = {"flashed": {"image": "r1"}, "file": [{"path": "/var/local/bin/namictl", "sha256": "old"}],
         "bundle": [{"path": "/S/NamiMetal.bundle", "files": {"NamiMetal": "old"}}]}

    def run_check(self, path, value="new", task="GPU-53", done=True, at="2026-12-28T08:00Z", recorded=0, image="r1"):
        o = {f"file:{path}": {"value": value, "actor": f"{task}/x", "at": at}}
        return rc.behind(self.M, o, {"image": image}, lambda t: done, lambda s: recorded)

    def test_finished_task_left_a_newer_file(self):
        self.assertEqual(len(self.run_check("/var/local/bin/namictl")), 1)
        self.assertIn("GPU-53", self.run_check("/S/NamiMetal.bundle/NamiMetal")[0])

    def test_not_reported(self):
        self.assertEqual(self.run_check("/var/local/bin/namictl", value="old"), [])      # recorded
        self.assertEqual(self.run_check("/var/local/bin/namictl", done=False), [])       # still being worked on
        self.assertEqual(self.run_check("/var/local/bin/myprobe"), [])                   # not a managed file
        self.assertEqual(self.run_check("/var/local/bin/namictl", recorded=4e9), [])     # the record is newer

    def test_flashed_image(self):
        self.assertIn("r2", self.run_check("/x", image="r2")[0])


if __name__ == "__main__":
    unittest.main()
