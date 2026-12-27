#!/bin/bash
# Pull this device's live FDT (/sys/firmware/fdt) over adb (Android with su, or TWRP)
# and run tools/soc-args.py to emit or check SoC addresses, IRQs, and SMMU stream IDs.
#
#   ./devices/<codename>/pull-soc.sh            # write devices/<codename>/soc.args
#   ./devices/<codename>/pull-soc.sh --emit-toml # print [soc.addrs]/[soc.irqs]/[soc.streams] snippet
#   ./devices/<codename>/pull-soc.sh --check    # compare against device.toml
#
# Read-only on the phone; the raw FDT (which carries device serials) stays in a temp dir and is deleted.
set -e -o pipefail
here=$(cd "$(dirname "$0")" && pwd)
cd "$here/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
adb get-state >/dev/null
if ! adb pull /sys/firmware/fdt "$tmp/fdt" >/dev/null 2>&1; then
	# /sys/firmware/fdt is root-only on many phones. Stream it through su without staging a copy on the phone.
	if ! adb exec-out "su -c 'cat /sys/firmware/fdt'" > "$tmp/fdt" 2>/dev/null || \
		[ "$(head -c 4 "$tmp/fdt" | od -An -tx1 | tr -d ' \n')" != "d00dfeed" ]; then
		echo "pull-soc.sh: cannot read /sys/firmware/fdt over adb, with or without su" >&2
		exit 1
	fi
fi
if [ "${1:-}" = --check ] || [ "${1:-}" = --emit-toml ]; then
	exec python3 -I tools/soc-args.py "$tmp/fdt" "$1"
fi
python3 -I tools/soc-args.py "$tmp/fdt" > "$tmp/soc.args"
cp "$tmp/soc.args" "$here/soc.args"
cat "$here/soc.args"
echo "pull-soc.sh: wrote ${here#$PWD/}/soc.args"
