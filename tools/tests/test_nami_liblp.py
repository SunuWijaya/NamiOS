#!/usr/bin/env python3
"""Host tests for core/nami_liblp.{c,h} (Android DSU lp_metadata parser)."""
from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
CORE_DIR = os.path.join(REPO_ROOT, "xnu", "src", "bsd", "dev", "nami", "core")

C_TEST = r"""
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nami_liblp.h"

static void w32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void w64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

#define SZ (4096 + 256 + 1024)
static uint8_t meta[SZ];

static void build_meta(int bad_target)
{
	memset(meta, 0, sizeof(meta));
	w32(meta + 0, 0x616c4467u);
	uint8_t *h = meta + 4096;
	w32(h + 0, 0x414c5030u);
	w32(h + 4, 10);
	w32(h + 8, 128);
	w32(h + 44, 1024);
	w32(h + 80, 0); w32(h + 84, 2); w32(h + 88, 52);
	w32(h + 92, 104); w32(h + 96, 4); w32(h + 100, 24);
	uint8_t *t = h + 128;
	strcpy((char *)t, "userdata_gsi");
	w32(t + 40, 0); w32(t + 44, 2); w32(t + 48, 0);
	uint8_t *s = t + 52;
	strcpy((char *)s, "system_gsi");
	w32(s + 40, 2); w32(s + 44, 1); w32(s + 48, 0);
	uint8_t *e = t + 104;
	/* extent 0: unaligned sector, 8 sectors */
	w64(e + 0, 8); w32(e + 8, 0); w64(e + 12, 257); w64(e + 20, 0);
	/* extent 1: 16 sectors */
	e += 24;
	w64(e + 0, 16); w32(e + 8, 0); w64(e + 12, 0x200); w64(e + 20, 0);
	e += 24;
	/* system_gsi extent */
	w64(e + 0, 8); w32(e + 8, 0); w64(e + 12, 0x300); w64(e + 20, 0);
	e += 24;
	/* spare */
	w64(e + 0, 8); w32(e + 8, bad_target ? 1u : 0u); w64(e + 12, 0x400); w64(e + 20, 0);
	if (bad_target) {
		w32((t + 104) + 8, 1u);	/* extent 0 (userdata_gsi) target_type must be 0 */
	}
}

int main(void)
{
	struct nami_liblp_extent out[4], scratch[4];
	size_t n = 0;
	int err;

	build_meta(0);
	err = nami_liblp_parse(meta, sizeof(meta), "userdata_gsi", 0x1000, out, 4, &n);
	assert(err == 0 && n == 2);
	assert(out[0].sector == 257 && out[0].count == 8 && out[0].vbyte == 0);
	assert(out[1].sector == 0x200 && out[1].count == 16 && out[1].vbyte == 4096);
	err = nami_liblp_parse(meta, sizeof(meta), "system_gsi", 0x1000, out, 4, &n);
	assert(err == 0 && n == 1 && out[0].sector == 0x300 && out[0].vbyte == 0);
	err = nami_liblp_parse(meta, sizeof(meta), "missing", 0x1000, out, 4, &n);
	assert(err == ENOENT);
	err = nami_liblp_parse(meta, sizeof(meta), "userdata_gsi", 0x1000, out, 1, &n);
	assert(err == ENOSPC);
	err = nami_liblp_parse(meta, sizeof(meta), "userdata_gsi", 0x20f, out, 4, &n);
	assert(err == EINVAL);	/* extent 1 ends past userdata */
	err = nami_liblp_parse(meta, 100, "userdata_gsi", 0x1000, out, 4, &n);
	assert(err == EINVAL);

	/* find: one copy surrounded by padding, then two identical copies. */
	uint8_t *buf = (uint8_t *)calloc(1, 6 * 4096);
	assert(buf != NULL);
	memcpy(buf + 4096, meta, sizeof(meta));
	memset(scratch, 0, sizeof(scratch));
	err = nami_liblp_find(buf, 6 * 4096, 4096, "userdata_gsi", 0x1000, out, 4, scratch, 4, &n);
	assert(err == 0 && n == 2 && out[0].sector == 257);
	memcpy(buf + 4 * 4096, meta, sizeof(meta));
	err = nami_liblp_find(buf, 6 * 4096, 4096, "userdata_gsi", 0x1000, out, 4, scratch, 4, &n);
	assert(err == 0 && n == 2);
	/* conflicting second copy (different extent sector) rejected */
	w32(buf + 4 * 4096 + 4096 + 128 + 104 + 24 + 12, 0x201);
	err = nami_liblp_find(buf, 6 * 4096, 4096, "userdata_gsi", 0x1000, out, 4, scratch, 4, &n);
	assert(err == EINVAL);
	free(buf);
	buf = (uint8_t *)calloc(1, 4 * 4096);
	memset(scratch, 0, sizeof(scratch));
	err = nami_liblp_find(buf, 4 * 4096, 4096, "userdata_gsi", 0x1000, out, 4, scratch, 4, &n);
	assert(err == ENODEV);
	free(buf);

	build_meta(1);
	err = nami_liblp_parse(meta, sizeof(meta), "userdata_gsi", 0x1000, out, 4, &n);
	assert(err == EINVAL);
	printf("ALL NAMI LIBLP TESTS PASSED\n");
	return 0;
}
"""


class NamiLiblpTest(unittest.TestCase):
    def test_host_c(self) -> None:
        cc = shutil.which("clang") or shutil.which("gcc")
        self.assertIsNotNone(cc, "no C compiler found")
        with tempfile.TemporaryDirectory() as td:
            src = os.path.join(td, "test_liblp.c")
            exe = os.path.join(td, "test_liblp")
            with open(src, "w", encoding="utf-8") as f:
                f.write(C_TEST)
            cmd = [
                cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                f"-I{CORE_DIR}", src,
                os.path.join(CORE_DIR, "nami_liblp.c"),
                "-o", exe,
            ]
            c = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(c.returncode, 0, f"compile failed:\n{c.stderr}")
            r = subprocess.run([exe], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, f"test failed:\n{r.stdout}\n{r.stderr}")
            self.assertIn("ALL NAMI LIBLP TESTS PASSED", r.stdout)


if __name__ == "__main__":
    unittest.main()
