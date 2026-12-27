#!/bin/bash
# Pull this device's live FDT (/sys/firmware/fdt) over adb (Android with su, or TWRP)
# and run tools/soc-args.py to emit or check SoC addresses, IRQs, and SMMU stream IDs.
#
#   ./devices/<codename>/pull-soc.sh            # write devices/<codename>/soc.args
#   ./devices/<codename>/pull-soc.sh --emit-toml # print [soc.addrs]/[soc.irqs]/[soc.streams] snippet
#   ./devices/<codename>/pull-soc.sh --check    # compare against device.toml
#
# Read-only on the phone; the raw FDT (which carries device serials) stays in a temp dir and is deleted on exit.
set -e -o pipefail
here=$(cd "$(dirname "$0")" && pwd)
cd "$here/../.."
case "$#" in
	0) mode="" ;;
	1) mode=$1 ;;
	*) echo "pull-soc.sh: too many arguments" >&2; echo "usage: $0 [--emit-toml|--check]" >&2; exit 2 ;;
esac
case "$mode" in
	""|--check|--emit-toml) ;;
	*) echo "pull-soc.sh: unknown argument: $mode" >&2; echo "usage: $0 [--emit-toml|--check]" >&2; exit 2 ;;
esac
if ! adb get-state >/dev/null 2>&1; then
	echo "pull-soc.sh: adb get-state failed; connect one phone with USB debugging authorized" >&2
	exit 1
fi
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
if ! adb pull /sys/firmware/fdt "$tmp/fdt" >/dev/null 2>&1; then
	# /sys/firmware/fdt is root-only on many phones. Stream it through su without staging a copy on the phone.
	adb exec-out "su -c 'cat /sys/firmware/fdt'" > "$tmp/fdt" 2>/dev/null || true
fi
if [ ! -s "$tmp/fdt" ] || [ "$(head -c 4 "$tmp/fdt" | od -An -tx1 | tr -d ' \n')" != "d00dfeed" ]; then
	echo "pull-soc.sh: cannot read /sys/firmware/fdt over adb, with or without su" >&2
	exit 1
fi
case "$mode" in
	--check|--emit-toml)
		rc=0
		python3 -I tools/soc-args.py "$tmp/fdt" "$mode" || rc=$?
		exit "$rc"
		;;
esac
python3 -I tools/soc-args.py "$tmp/fdt" > "$tmp/soc.args"
cp "$tmp/soc.args" "$here/soc.args"
cat "$here/soc.args"
echo "pull-soc.sh: wrote ${here#$PWD/}/soc.args"
