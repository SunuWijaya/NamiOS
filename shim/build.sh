#!/bin/bash
# Build the board-agnostic ARM64 NamiOS boot shim (`shim/out/Image` +
# compressed kernel) and wrap it into an Android boot image using `[boot]`
# packaging parameters from `devices/${NAMI_DEVICE:-redfin}/device.toml`
# (supporting header v0-v4, partition_size, os_version, os_patch_level,
# header_cmdline, gzip/lz4/no compression, optional AVB footer, and for header
# v1 when SHIM_DTB is set a validated raw DTB appended to the kernel stream in
# a temporary directory that is removed on exit).
#
#   shim/build.sh [PAYLOAD] [OUT]   PAYLOAD: tools/mkpayload.py output (ramdisk);
#                                   none -> probe-only image
#   NAMI_DEVICE=redfin shim/build.sh "" OUT
#                                   select device.toml for packaging (Image itself is board-agnostic)
#   NAMI_DEVICE=munch SHIM_DTB=FILE shim/build.sh "" OUT
#                                   append a validated raw DTB to the v1 kernel stream (HakiOS layout)
#   SHIM_CFLAGS=-DSHIM_SHOWLOG shim/build.sh "" OUT
#                                   show the logs on UFS on screen (showlog.c)
#   SHIM_CFLAGS="-DSHIM_NO_UFS_WRITE -DSHIM_HOLDLOG" shim/build.sh "" OUT
#                                   first-probe mode: never write UFS, hold log on screen
#
# Needs llvm + lld + lz4 + mkbootimg (AOSP), gzip when kernel_compression is
# gzip, and avbtool only when avb_footer is enabled.
set -euo pipefail
cd "$(dirname "$0")"
ROOT=$(cd .. && pwd)
# Validate SHIM_DTB up front so bad input fails before compiling the shim.
if [ -n "${SHIM_DTB:-}" ]; then
	[ -f "$SHIM_DTB" ] || { echo "error: SHIM_DTB not found: $SHIM_DTB" >&2; exit 1; }
	python3 -B - "$SHIM_DTB" <<'PY'
import os, struct, sys
path = sys.argv[1]
size = os.path.getsize(path)
with open(path, "rb") as f:
    hdr = f.read(40)
if len(hdr) < 40:
    sys.exit(f"error: SHIM_DTB is too small to be an FDT ({len(hdr)} bytes): {path}")
magic, total, off_struct, off_strings = struct.unpack_from(">IIII", hdr, 0)
if magic != 0xd00dfeed:
    sys.exit(f"error: SHIM_DTB is not an FDT (magic 0x{magic:08x}, expected 0xd00dfeed): {path}")
if total < 40 or total > size:
    sys.exit(f"error: SHIM_DTB has invalid totalsize {total} for a {size}-byte file: {path}")
if off_struct < 40 or off_struct >= total or off_strings < 40 or off_strings > total:
    sys.exit(f"error: SHIM_DTB has invalid header offsets (struct {off_struct}, strings {off_strings}, totalsize {total}): {path}")
PY
fi
if [ -d /opt/homebrew/opt/llvm/bin ]; then
	LLVM=/opt/homebrew/opt/llvm/bin LLD=/opt/homebrew/opt/lld/bin
else
	LLVM=$(dirname "$(command -v clang)") LLD=$(dirname "$(command -v ld.lld)")
fi
CC="$LLVM/clang --target=aarch64-none-elf"
CFLAGS="-O2 -ffreestanding -nostdlib -fno-builtin -fno-pic -fno-pie -mgeneral-regs-only -mstrict-align
	-fno-stack-protector -fno-asynchronous-unwind-tables -Wall -Wextra ${SHIM_CFLAGS:-}"
SRCS="start.S shim.c copy.c bootscreen.c console.c log.c util.c mmu.c fdt.c adt.c loader.c ufs.c spmi.c sde.c showlog.c diag.c disptest.c gpuprobe.c gpufw.S smmuprobe.c ramlog.c"
mkdir -p out
objs=
for f in $SRCS; do
	$CC $CFLAGS -c "$f" -o "out/${f%.*}.o"
	objs="$objs out/${f%.*}.o"
done
# The image runs wherever the bootloader puts it with no relocation pass: only
# the header's image_size (start.o, linked at 0) may be an absolute address.
# (llvm-objdump, not readelf: the Linux toolchain has no llvm-readelf and the check passed without checking.)
rel=$($LLVM/llvm-objdump -r $(echo "$objs" | sed 's| out/start.o||'))
[[ $rel == *R_AARCH64_* ]] || { echo "error: no relocations listed: the check does not work" >&2; exit 1; }
if grep -q R_AARCH64_ABS64 <<<"$rel"; then
	grep -E 'file format|R_AARCH64_ABS64' <<<"$rel" >&2
	echo "error: absolute relocations in C objects" >&2
	exit 1
fi
$LLD/ld.lld -static -nostdlib -T shim.ld --build-id=none -N $objs -o out/shim.elf
$LLVM/llvm-objcopy -O binary out/shim.elf out/Image
# Bootloaders copy the file; pad to image_size so .bss/stacks exist as zeroed bytes.
size=$($LLVM/llvm-nm out/shim.elf | awk '$3=="_end"{print $1}')
truncate -s $((16#$size)) out/Image
OUT=${2:-out/shim-boot.img}

# Read [boot] packaging settings from devices/${NAMI_DEVICE:-redfin}/device.toml
# through shim/bootimg_cfg.py (the single source of defaults and mkbootimg
# arguments; a missing device pack falls back to the redfin v3 defaults).
DEV_NAME="${NAMI_DEVICE:-redfin}"
DEV_TOML="$ROOT/devices/$DEV_NAME/device.toml"
BOOT_CFG=$(python3 -B - "$DEV_TOML" "$ROOT/shim" <<'PY'
import importlib.util, os, shlex, sys

toml_path, shim_dir = sys.argv[1], sys.argv[2]
spec = importlib.util.spec_from_file_location(
    "bootimg_cfg", os.path.join(shim_dir, "bootimg_cfg.py"))
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
cfg = mod.boot_packaging(toml_path)

def emit(k, v):
    print(f"{k}={shlex.quote(str(v))}")

emit("BOOT_HDR_VER", cfg["header_version"])
emit("BOOT_PART_SIZE", cfg["partition_size"])
emit("BOOT_OS_VER", cfg["os_version"])
emit("BOOT_OS_PATCH", cfg["os_patch_level"])
emit("BOOT_CMDLINE", cfg["header_cmdline"])
emit("BOOT_AVB_FOOTER", "1" if cfg["avb_footer"] else "0")
emit("BOOT_AVB_NAME", cfg["avb_partition_name"])
emit("BOOT_COMPRESS", cfg["kernel_compression"])
emit("BOOT_BASE", cfg["base"])
emit("BOOT_PAGESIZE", cfg["pagesize"])
emit("BOOT_KERNEL_OFF", cfg["kernel_offset"])
emit("BOOT_RAMDISK_OFF", cfg["ramdisk_offset"])
emit("BOOT_TAGS_OFF", cfg["tags_offset"])
PY
) || exit 1
eval "$BOOT_CFG"

# Google's ABL requires LZ4-compressed kernels (stock and TWRP are LZ4 frames).
lz4 -q -9 -B7 -f out/Image out/Image.lz4
IMAGE_LIST="out/Image out/Image.lz4"
if [ "$BOOT_COMPRESS" = "gzip" ]; then
	gzip -9 -n -c out/Image > out/Image.gz
	IMAGE_LIST="$IMAGE_LIST out/Image.gz"
fi

if [ "${SHIM_IMAGE_ONLY:-0}" = "1" ]; then
	ls -l $IMAGE_LIST
	exit 0
fi

if [ -n "${1:-}" ]; then
	cp "$1" out/ramdisk.bin
else
	# Bootloaders dislike a zero-size ramdisk on some builds: an empty newc cpio.
	if command -v cpio >/dev/null; then
		(cd out && rm -rf rd && mkdir rd && cd rd && find . | cpio -o -H newc --quiet | gzip -9 > ../ramdisk.bin)
	else
		python3 -I - out/ramdisk.bin <<'PY'
import gzip, sys
def ent(name, mode, nlink):
    n = name.encode() + b'\0'
    h = b'070701' + b''.join(b'%08X' % v for v in (0, mode, 0, 0, nlink, 0, 0, 0, 0, 0, 0, len(n), 0))
    h += n
    return h + b'\0' * (-len(h) % 4)
data = ent('.', 0o40755, 2) + ent('TRAILER!!!', 0, 1)
data += b'\0' * (-len(data) % 512)
open(sys.argv[1], 'wb').write(gzip.compress(data, 9))
PY
	fi
fi

find_tool() {
	local var="$1" bin="$2"
	shift 2
	if [ -n "${!var:-}" ]; then
		echo "${!var}"
		return 0
	fi
	if command -v "$bin" >/dev/null 2>&1; then
		command -v "$bin"
		return 0
	fi
	local p
	for p in "$@"; do
		if [ -f "$p" ]; then
			echo "python3 $p"
			return 0
		fi
	done
	echo "error: $bin not found (set $var)" >&2
	return 1
}

MKBOOTIMG=$(find_tool MKBOOTIMG mkbootimg \
	"$ROOT/tools/agent/vendor/mkbootimg/mkbootimg.py" \
	"$ROOT/downloads/mkbootimg/mkbootimg.py" \
	"$HOME/redfin27-build/src/mkbootimg/mkbootimg.py" \
	"$HOME/redfin-build/tools/mkbootimg/mkbootimg.py")

KERNEL_BIN="out/Image.lz4"
if [ "$BOOT_COMPRESS" = "none" ] || [ "$BOOT_COMPRESS" = "raw" ]; then
	KERNEL_BIN="out/Image"
elif [ "$BOOT_COMPRESS" = "gzip" ]; then
	KERNEL_BIN="out/Image.gz"
fi

# Boot header v1 has no dtb_size/dtb_addr fields. Match the HakiOS mkboot.py
# layout: kernel = compressed(kernel) + raw dtb. The appended stream is staged
# in a temporary directory (never under shim/out/) and removed on exit. The
# optional .dtb-meta sidecar beside OUT is host/debug metadata only: the shim
# does not read it, and its offset is relative to the compressed kernel stream,
# not to RAM after decompression.
DTB_FOR_ARGS="${SHIM_DTB:-}"
if [ "$BOOT_HDR_VER" = "1" ] && [ -n "${SHIM_DTB:-}" ]; then
	COMPRESSED_SIZE=$(wc -c < "$KERNEL_BIN" | tr -d ' ')
	DTB_SIZE=$(wc -c < "$SHIM_DTB" | tr -d ' ')
	APPEND_TMP=$(mktemp -d "${TMPDIR:-/tmp}/namios-shim-v1.XXXXXX")
	trap 'rm -rf "$APPEND_TMP"' EXIT
	APPENDED_KERNEL="$APPEND_TMP/kernel-v1-dtb.bin"
	cat "$KERNEL_BIN" "$SHIM_DTB" > "$APPENDED_KERNEL"
	KERNEL_BIN="$APPENDED_KERNEL"
	printf '# host/debug metadata only (the shim does not read this sidecar)\n' > "${OUT}.dtb-meta"
	printf 'dtb_offset=%s\ndtb_size=%s\ncompressed_kernel_size=%s\nkernel_size=%s\n' \
		"$COMPRESSED_SIZE" "$DTB_SIZE" "$COMPRESSED_SIZE" \
		"$((COMPRESSED_SIZE + DTB_SIZE))" >> "${OUT}.dtb-meta"
	echo "dtb: appended at +$COMPRESSED_SIZE ($DTB_SIZE bytes) in $APPENDED_KERNEL (removed on exit)"
fi

MK_ARGS_OUT=$(python3 -B - "$DEV_TOML" "$ROOT/shim" "$KERNEL_BIN" out/ramdisk.bin "$OUT" "$DTB_FOR_ARGS" <<'PY'
import importlib.util, os, shlex, sys

toml_path, shim_dir, kernel, ramdisk, out, dtb = sys.argv[1:7]
spec = importlib.util.spec_from_file_location(
    "bootimg_cfg", os.path.join(shim_dir, "bootimg_cfg.py"))
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
cfg = mod.boot_packaging(toml_path)
args = mod.mkboot_args(cfg, kernel, ramdisk, out, dtb=dtb or None)
print("MK_ARGS=(" + " ".join(shlex.quote(a) for a in args) + ")")
PY
) || exit 1
eval "$MK_ARGS_OUT"
$MKBOOTIMG "${MK_ARGS[@]}"

if [ "$BOOT_AVB_FOOTER" = "1" ]; then
	AVBTOOL=$(find_tool AVBTOOL avbtool \
		"$ROOT/tools/agent/vendor/avb/avbtool.py" \
		"$ROOT/downloads/avb/avbtool.py" \
		"$HOME/redfin27-build/src/avb/avbtool.py" \
		"$HOME/redfin-build/tools/avb/avbtool.py")
	$AVBTOOL add_hash_footer --image "$OUT" \
		--partition_size "$BOOT_PART_SIZE" --partition_name "$BOOT_AVB_NAME"
fi
ls -l $IMAGE_LIST "$OUT"
