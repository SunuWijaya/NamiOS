# USR-21: Faster digital zoom on the CPU camera path (integer code from CowiOS)

| | |
|---|---|
| State | todo |
| Owner | unassigned |
| Branch | `task/USR-21` (worktree `~/wt27/USR-21`) |
| Priority | tier 4 of 4 |
| Value / complexity | 2/5 (zoomed preview and video on the CPU path only) / 1/5 |
| Phone use | light (Camera at 2x, before and after) |
| Owner needed | optional (a look at the zoomed picture) |
| Depends on | SYS-40 (decide after it: the hardware path may make this unnecessary) |
| Related | SYS-40 (hardware camera path), SYS-04 |
| Learnings | `camera`, `video` |
| Visual check | no |
| Kernel changes | none: `phone/camera/camera_isp.c` (our own camera plug-in) |

## Problem

With digital zoom above 1.05x, `render_line()` in `phone/camera/camera_isp.c` uses floating-point code that unpacks four sensor
cells for every pixel. The virtual 2x lens always takes this path (`digital_zoom_base`). CowiOS rewrote it in integers
(github.com/mubixbyte/cowios, `96bfa613`, MIT): each cell row is unpacked once.

Measured on the PC on 2026-12-28, with their code put into our file (x86, one thread, 2304x1728 in; not a phone figure):

| Case | Speed-up | Largest difference |
|---|---|---|
| 2x and 4x zoom | 1.2-1.6x | 2 of 255 |
| 1x, lens shading off | 1.3x | none |
| 1x, lens shading on | none | none |

SYS-40's branch already streams the hardware picture path (NV12, 30 fps), which does not use this code. The CPU path then stays only
as the fall-back.

## Goal

Cheaper zoomed preview and video where the CPU path is still used, or a clear decision that it is not worth it.

## Steps

1. Wait for SYS-40. If the hardware path is the default for all lenses and zoom levels, close this task with that reason.
2. Otherwise port `render_zoom_fast()` and `render_row_fast()`. Their hunk in `render_line()` does not apply as it is: our slow path
   has the extra condition `isp->reference || isp->zoom > 1.05f`; keep it, and keep the float code for `isp->reference`.
3. Port their `isp_bench.c` as a host test (difference at most 2). Add the attribution to `CREDITS.md`.
4. Measure on the phone at 2x in Photo and Video mode, same boot and temperature: fps and `cameracaptured` CPU time.

## Done when

- **host-only:** the comparison test passes at 1x, 2x and 4x, turned and not, with and without lens shading.
- **verified (userland):** less `cameracaptured` CPU time or more fps at 2x, picture unchanged; or the task is closed after step 1.

## Stop and report if

- The gain on the phone is under 10%: leave the code as it is.

## Result log

