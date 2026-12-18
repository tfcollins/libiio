#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Host qualification of UDP sample mode through a raw DAQIRI engine on a real
# NIC: runs test_udp_raw_engine against iiod-emu's mock provider (with_emu.sh)
# and prints the NIC counters that changed during the run next to the test's
# own, so that every stage is counted: the sender, the NIC, the backend and
# the application's blocks.
# Usage: qualify_raw_udp.sh <test_udp_raw_engine> <yaml> <netdev> [options]
#        The options go to test_udp_raw_engine, e.g.
#        --rate 551628 --seconds 60 --tx-core 8 --rx-core 10 --app-core 12
# Env:   IIOD_EMU             see with_emu.sh
#        DAQIRI_HW_PCI        PCI address of the NIC, written over the one of
#                             a template YAML (0000:ff:1f.7) in a copy
#        DAQIRI_HW_LOCK       file locked (flock) for the whole run, for a NIC
#                             that other jobs use: they must take it as well
#        DAQIRI_HW_LOCK_WAIT  seconds to wait for it (default 900)
# The process needs CAP_NET_RAW (raw queue pairs) and 2 MB hugepages.
# Exits with the status of the test.
set -u

if [ $# -lt 3 ]; then
	echo "usage: $0 <test_udp_raw_engine> <yaml> <netdev> [options]" >&2
	exit 2
fi

if [ -n "${DAQIRI_HW_LOCK:-}" ] && [ -z "${DAQIRI_HW_LOCKED:-}" ]; then
	DAQIRI_HW_LOCKED=1 exec flock -w "${DAQIRI_HW_LOCK_WAIT:-900}" \
		"$DAQIRI_HW_LOCK" "$0" "$@"
fi

here=$(cd "$(dirname "$0")" && pwd)
test=$1
yaml=$2
dev=$3
shift 3

tmp=$(mktemp -d "${TMPDIR:-/tmp}/qualify_raw_udp.XXXXXX") || exit 1
trap 'rm -rf "$tmp"' EXIT

if [ -n "${DAQIRI_HW_PCI:-}" ]; then
	sed "s/0000:ff:1f\.7/$DAQIRI_HW_PCI/" "$yaml" >"$tmp/engine.yaml" || exit 1
	yaml=$tmp/engine.yaml
fi

# name value, one counter per line, without the per-queue ones
counters() {
	ethtool -S "$dev" | sed -n 's/^ *\([^:]*\): *\([0-9][0-9]*\)$/\1 \2/p' |
		grep -Ev '^(rx|tx|ch)[0-9]+_' | sort
}

echo "== $(date -u +%Y-%m-%dT%H:%M:%SZ) $dev: $(ethtool -i "$dev" | sed -n \
	-e 's/^driver: //p' -e 's/^firmware-version: //p' -e 's/^bus-info: //p' |
	tr '\n' ' ')mtu $(cat "/sys/class/net/$dev/mtu")"

counters >"$tmp/before" || exit 1
"$here/with_emu.sh" --emu-args --udp-mock-provider "$tmp/mock.log" -- \
	"$here/../resources/xmls/fmcomms2.xml" "$test" --yaml "$yaml" "$@"
ret=$?
counters >"$tmp/after"

echo "== $dev counters that changed (ethtool -S, per-queue ones left out)"
join "$tmp/before" "$tmp/after" | awk '$2 != $3 { printf "%-40s %+d\n", $1, $3 - $2 }'

exit $ret
