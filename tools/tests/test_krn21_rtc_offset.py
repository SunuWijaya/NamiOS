#!/usr/bin/env python3
"""Host unit tests for KRN-21: kernel RTC offset persistence and validation.

Compiles xnu/src/bsd/dev/nami/core/nami_rtc.c directly on the host (!KERNEL)
with -Wall -Wextra -Werror and tests:
  1. Formatting & parsing roundtrips (including negative offsets and bounds).
  2. Missing file (with and without sweetrtcoff boot-arg fallback).
  3. Damaged / truncated / malformed / oversized / inconsistent / NUL-bearing files.
  4. Chip reset detection (rtc_now < saved_rtc).
  5. Stale file detection (rtc_now - saved_rtc > NAMI_RTC_MAX_STALE_SECS).
  6. Epoch bounds (before 2026-01-01 and absurdly late >= 2100-01-01, both saved and computed).
  7. Writable RTC skip when hardware already reports a valid epoch >= 2026 (and fallback if < 2026).
  8. Precedence vs sweetrtcoff boot-arg (valid file wins over older sweetrtcoff; invalid file falls back).
  9. Save deadband (> 2 s) and out-of-range save suppression.
 10. Compatibility of kernel klog lines with tools/agent/mkimage.py RTC_SET_RX.
"""
from __future__ import annotations

import importlib.util
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
CORE_DIR = REPO / "xnu" / "src" / "bsd" / "dev" / "nami" / "core"


class TestKrn21RtcOffset(unittest.TestCase):
    def test_host_c_validation_and_policy(self) -> None:
        c_src = textwrap.dedent("""\
            #include <assert.h>
            #include <limits.h>
            #include <stdbool.h>
            #include <stdint.h>
            #include <stdio.h>
            #include <string.h>

            #include "nami_rtc.h"

            static void
            format_valid(char *buf, size_t cap, int64_t off, uint64_t saved_rtc, uint64_t saved_utc)
            {
                struct nami_rtc_offset_record rec = {
                    .offset = off,
                    .saved_rtc = saved_rtc,
                    .saved_utc = saved_utc,
                };
                int n = nami_rtc_format_offset_record(buf, cap, &rec);
                assert(n > 0 && (size_t)n < cap);
            }

            int main(void)
            {
                const int64_t  OFF_A = 1797327828LL;
                const uint64_t RTC_A = 224772ULL;
                const uint64_t UTC_A = (uint64_t)(OFF_A + (int64_t)RTC_A); /* 2026-12-18 */

                /* 1. Format + parse roundtrip (normal positive offset & negative offset). */
                char buf[128];
                format_valid(buf, sizeof(buf), OFF_A, RTC_A, UTC_A);
                struct nami_rtc_offset_record rec;
                assert(nami_rtc_parse_offset_record(buf, strlen(buf), &rec) == NAMI_RTC_VAL_OK);
                assert(rec.offset == OFF_A);
                assert(rec.saved_rtc == RTC_A);
                assert(rec.saved_utc == UTC_A);

                /* Negative offset (e.g. hardware counter ahead of Unix epoch). */
                char neg_buf[128];
                format_valid(neg_buf, sizeof(neg_buf), -5000LL, 1798005000ULL, 1798000000ULL);
                assert(nami_rtc_parse_offset_record(neg_buf, strlen(neg_buf), &rec) == NAMI_RTC_VAL_OK);
                assert(rec.offset == -5000LL && rec.saved_rtc == 1798005000ULL && rec.saved_utc == 1798000000ULL);
                uint64_t neg_utc = 0;
                assert(nami_rtc_validate_offset_record(&rec, 1798005060ULL, &neg_utc) == NAMI_RTC_VAL_OK);
                assert(neg_utc == 1798000060ULL);

                /* Formatter rejects inconsistent sum or out-of-range epoch. */
                struct nami_rtc_offset_record bad_rec = { .offset = OFF_A, .saved_rtc = RTC_A, .saved_utc = UTC_A + 1 };
                assert(nami_rtc_format_offset_record(buf, sizeof(buf), &bad_rec) < 0);
                struct nami_rtc_offset_record early_rec = {
                    .offset = 1000LL, .saved_rtc = 500ULL, .saved_utc = 1500ULL
                };
                assert(nami_rtc_format_offset_record(buf, sizeof(buf), &early_rec) < 0);

                /* 2. Damaged / truncated / malformed / inconsistent / embedded-NUL files. */
                const char *damaged_cases[] = {
                    "",
                    "NAMIRTC1",
                    "NAMIRTC1 ",
                    "NAMIRTC2 1797327828 224772 1797552600\\n",
                    "NAMIRTC1 1797327828 224772 1797552600",           /* missing newline (truncated) */
                    "NAMIRTC1 1797327828 224772 17975526",             /* truncated mid-number */
                    "NAMIRTC1 1797327828 224772\\n",                   /* missing third field */
                    "NAMIRTC1 1797327828 224772 1797552600 extra\\n",  /* trailing garbage */
                    "NAMIRTC1 1797327828 224772 1797552600\\nmore",    /* trailing bytes after LF */
                    "NAMIRTC1 1797327828 224772 1797552601\\n",        /* inconsistent sum */
                    "NAMIRTC1 abc 224772 1797552600\\n",               /* non-numeric */
                    "NAMIRTC1  1797327828 224772 1797552600\\n",       /* extra space */
                    "NAMIRTC1 99999999999999999999999 1 1\\n",         /* int64 overflow */
                    "NAMIRTC1 1797327828 -5 1797327823\\n",            /* negative saved_rtc */
                };
                for (size_t i = 0; i < sizeof(damaged_cases) / sizeof(damaged_cases[0]); i++) {
                    enum nami_rtc_validate_status st =
                        nami_rtc_parse_offset_record(damaged_cases[i], strlen(damaged_cases[i]), &rec);
                    assert(st == NAMI_RTC_VAL_DAMAGED);
                }
                /* Embedded NUL byte. */
                char nul_buf[64];
                format_valid(nul_buf, sizeof(nul_buf), OFF_A, RTC_A, UTC_A);
                size_t nul_len = strlen(nul_buf);
                nul_buf[12] = '\\0';
                assert(nami_rtc_parse_offset_record(nul_buf, nul_len, &rec) == NAMI_RTC_VAL_DAMAGED);

                /* 3. Epoch bounds: before 2026 and absurdly late (>= 2100). */
                char bound_buf[128];
                snprintf(bound_buf, sizeof(bound_buf), "NAMIRTC1 %lld 1000 %lld\\n",
                    (long long)(NAMI_RTC_MIN_VALID_EPOCH - 1 - 1000),
                    (long long)(NAMI_RTC_MIN_VALID_EPOCH - 1));
                assert(nami_rtc_parse_offset_record(bound_buf, strlen(bound_buf), &rec) == NAMI_RTC_VAL_EPOCH_EARLY);

                snprintf(bound_buf, sizeof(bound_buf), "NAMIRTC1 %lld 1000 %lld\\n",
                    (long long)(NAMI_RTC_MAX_VALID_EPOCH - 1000),
                    (long long)NAMI_RTC_MAX_VALID_EPOCH);
                assert(nami_rtc_parse_offset_record(bound_buf, strlen(bound_buf), &rec) == NAMI_RTC_VAL_EPOCH_LATE);

                /* Saved UTC valid (2099-12-31 23:59:00), but rtc_now pushes target >= 2100 -> EPOCH_LATE. */
                format_valid(bound_buf, sizeof(bound_buf),
                    NAMI_RTC_MAX_VALID_EPOCH - 60 - 1000, 1000ULL, (uint64_t)(NAMI_RTC_MAX_VALID_EPOCH - 60));
                assert(nami_rtc_parse_offset_record(bound_buf, strlen(bound_buf), &rec) == NAMI_RTC_VAL_OK);
                uint64_t out_utc = 0;
                assert(nami_rtc_validate_offset_record(&rec, 1059ULL, &out_utc) == NAMI_RTC_VAL_OK);
                assert(out_utc == (uint64_t)(NAMI_RTC_MAX_VALID_EPOCH - 1));
                assert(nami_rtc_validate_offset_record(&rec, 1060ULL, &out_utc) == NAMI_RTC_VAL_EPOCH_LATE);

                /* 4. Chip reset (rtc_now < saved_rtc) and stale file (elapsed > NAMI_RTC_MAX_STALE_SECS). */
                format_valid(buf, sizeof(buf), OFF_A, RTC_A, UTC_A);
                assert(nami_rtc_parse_offset_record(buf, strlen(buf), &rec) == NAMI_RTC_VAL_OK);
                /* Exact match (elapsed == 0) is valid. */
                assert(nami_rtc_validate_offset_record(&rec, RTC_A, &out_utc) == NAMI_RTC_VAL_OK);
                assert(out_utc == UTC_A);
                /* Chip reset by 1 second -> refused. */
                assert(nami_rtc_validate_offset_record(&rec, RTC_A - 1, &out_utc) == NAMI_RTC_VAL_CHIP_RESET);
                /* Chip reset to 0 -> refused. */
                assert(nami_rtc_validate_offset_record(&rec, 0, &out_utc) == NAMI_RTC_VAL_CHIP_RESET);
                /* Exact stale boundary is allowed; +1 s is stale. */
                assert(nami_rtc_validate_offset_record(&rec, RTC_A + NAMI_RTC_MAX_STALE_SECS, &out_utc) == NAMI_RTC_VAL_OK);
                assert(out_utc == UTC_A + NAMI_RTC_MAX_STALE_SECS);
                assert(nami_rtc_validate_offset_record(&rec, RTC_A + NAMI_RTC_MAX_STALE_SECS + 1, &out_utc) == NAMI_RTC_VAL_STALE);

                /* 5. Full restore planning & precedence rules. */
                struct nami_rtc_restore_plan plan;

                /* 5a. Missing file, no boot-arg -> NONE. */
                nami_rtc_plan_restore(true, RTC_A + 60, false, NULL, 0, false, 0, &plan);
                assert(plan.source == NAMI_RTC_SRC_NONE);
                assert(plan.file_status == NAMI_RTC_VAL_MISSING);
                assert(!plan.apply_calendar);

                /* 5b. Missing file, valid sweetrtcoff -> BOOT_ARG fallback. */
                nami_rtc_plan_restore(true, RTC_A + 60, false, NULL, 0, true, OFF_A, &plan);
                assert(plan.source == NAMI_RTC_SRC_BOOT_ARG);
                assert(plan.file_status == NAMI_RTC_VAL_MISSING);
                assert(!plan.apply_calendar);
                assert(plan.offset == OFF_A);
                assert(plan.target_utc == UTC_A + 60);

                /* 5c. Valid file WITHOUT boot-arg -> SAVED_FILE (apply_calendar = true). */
                nami_rtc_plan_restore(true, RTC_A + 120, true, buf, strlen(buf), false, 0, &plan);
                assert(plan.source == NAMI_RTC_SRC_SAVED_FILE);
                assert(plan.file_status == NAMI_RTC_VAL_OK);
                assert(plan.apply_calendar);
                assert(plan.offset == OFF_A);
                assert(plan.saved_rtc == RTC_A);
                assert(plan.target_utc == UTC_A + 120);

                /* 5d. Valid file WITH older/different sweetrtcoff -> SAVED_FILE wins! */
                nami_rtc_plan_restore(true, RTC_A + 120, true, buf, strlen(buf), true, OFF_A - 3600, &plan);
                assert(plan.source == NAMI_RTC_SRC_SAVED_FILE);
                assert(plan.file_status == NAMI_RTC_VAL_OK);
                assert(plan.apply_calendar);
                assert(plan.offset == OFF_A);
                assert(plan.target_utc == UTC_A + 120);

                /* 5e. Damaged file WITH valid sweetrtcoff -> falls back to BOOT_ARG. */
                const char *corrupt = "NAMIRTC1 broken\\n";
                nami_rtc_plan_restore(true, RTC_A + 120, true, corrupt, strlen(corrupt), true, OFF_A, &plan);
                assert(plan.source == NAMI_RTC_SRC_BOOT_ARG);
                assert(plan.file_status == NAMI_RTC_VAL_DAMAGED);
                assert(plan.offset == OFF_A);

                /* 5f. Chip-reset file WITH valid sweetrtcoff -> falls back to BOOT_ARG. */
                nami_rtc_plan_restore(true, 100ULL, true, buf, strlen(buf), true, 1798000000LL, &plan);
                assert(plan.source == NAMI_RTC_SRC_BOOT_ARG);
                assert(plan.file_status == NAMI_RTC_VAL_CHIP_RESET);
                assert(plan.offset == 1798000000LL);
                assert(plan.target_utc == 1798000100ULL);

                /* 5g. Stale file WITH NO boot-arg -> NONE. */
                nami_rtc_plan_restore(true, RTC_A + NAMI_RTC_MAX_STALE_SECS + 10, true, buf, strlen(buf), false, 0, &plan);
                assert(plan.source == NAMI_RTC_SRC_NONE);
                assert(plan.file_status == NAMI_RTC_VAL_STALE);

                /* 5h. Invalid boot-arg (yields pre-2026 epoch) ignored -> NONE. */
                nami_rtc_plan_restore(true, 100ULL, false, NULL, 0, true, 500LL, &plan);
                assert(plan.source == NAMI_RTC_SRC_NONE);

                /* 5i. Writable RTC already reporting valid epoch >= 2026 -> WRITABLE_HW, skips file & boot-arg! */
                nami_rtc_plan_restore(false, UTC_A + 500, true, corrupt, strlen(corrupt), true, OFF_A, &plan);
                assert(plan.source == NAMI_RTC_SRC_WRITABLE_HW);
                assert(!plan.apply_calendar);
                assert(plan.offset == 0);
                assert(plan.target_utc == UTC_A + 500);

                /* 5j. Writable RTC reporting < 2026 (e.g. write_seconds previously failed) -> may still use valid file. */
                nami_rtc_plan_restore(false, RTC_A + 30, true, buf, strlen(buf), false, 0, &plan);
                assert(plan.source == NAMI_RTC_SRC_SAVED_FILE);
                assert(plan.apply_calendar);
                assert(plan.target_utc == UTC_A + 30);

                /* 6. Save deadband (> 2 s) and valid-epoch gating. */
                /* Out-of-range epochs never saved even when no file exists yet. */
                assert(!nami_rtc_should_save_offset(false, 0, 1000, NAMI_RTC_MIN_VALID_EPOCH - 1));
                assert(!nami_rtc_should_save_offset(false, 0, 1000, NAMI_RTC_MAX_VALID_EPOCH));
                /* First valid epoch always saved regardless of offset value. */
                assert(nami_rtc_should_save_offset(false, 0, 0, (int64_t)UTC_A));
                assert(nami_rtc_should_save_offset(false, OFF_A, OFF_A, (int64_t)UTC_A));
                /* Once persisted, delta in [-2, +2] s is skipped; >= 3 s or <= -3 s writes. */
                assert(!nami_rtc_should_save_offset(true, OFF_A, OFF_A, (int64_t)UTC_A));
                assert(!nami_rtc_should_save_offset(true, OFF_A, OFF_A + 1, (int64_t)UTC_A));
                assert(!nami_rtc_should_save_offset(true, OFF_A, OFF_A + 2, (int64_t)UTC_A));
                assert(!nami_rtc_should_save_offset(true, OFF_A, OFF_A - 2, (int64_t)UTC_A));
                assert(nami_rtc_should_save_offset(true, OFF_A, OFF_A + 3, (int64_t)UTC_A));
                assert(nami_rtc_should_save_offset(true, OFF_A, OFF_A - 3, (int64_t)UTC_A));

                printf("KRN21_HOST_C_OK\\n");
                return 0;
            }
        """)
        with tempfile.TemporaryDirectory(prefix="krn21-rtc-") as td:
            t = Path(td)
            src = t / "test_krn21.c"
            exe = t / "test_krn21"
            src.write_text(c_src, encoding="utf-8")
            subprocess.check_call([
                "cc", "-Wall", "-Wextra", "-Werror",
                f"-I{CORE_DIR}",
                str(src),
                str(CORE_DIR / "nami_rtc.c"),
                "-o", str(exe),
            ])
            out = subprocess.check_output([str(exe)], text=True)
            self.assertIn("KRN21_HOST_C_OK", out)

    def test_klog_lines_match_mkimage_rx(self) -> None:
        spec = importlib.util.spec_from_file_location("mkimage", REPO / "tools" / "agent" / "mkimage.py")
        mk = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mk)

        samples = [
            b"[ 573.436] SWEET RTC: time set to 1797534587 (RTC 206759, offset 1797327828); saving offset\n",
            b"[ 574.100] SWEET RTC: time set to 1797534588 (RTC 206760, offset 1797327828); offset delta <= 2s, not rewritten\n",
            b"[   2.400] SWEET RTC: time set to 1797534587 (RTC 206759, offset 1797327828); restored from saved offset\n",
            b"[  10.000] SWEET RTC: time set to 1797534587 (RTC 1797534587, offset 0)\n",
        ]
        for s in samples:
            m = mk.RTC_SET_RX.search(s)
            self.assertIsNotNone(m, f"RTC_SET_RX failed to match: {s!r}")


if __name__ == "__main__":
    unittest.main()
