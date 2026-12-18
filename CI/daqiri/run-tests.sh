#!/bin/sh
# SPDX-License-Identifier: MIT
#
# The software tests of the daqiri: backend, inside the image of
# CI/daqiri/Dockerfile: configure, build, then the unit, emulator and loopback
# labels (tests/daqiri/README.md). Run from the repository root.
# Usage: CI/daqiri/run-tests.sh [<build-dir>]      (default: build)
# Env:   DAQIRI_CI_HUGEPAGES  2 MB hugepages to make sure the host has, for the
#                             DPDK engine's software loopback. This writes
#                             /proc/sys/vm/nr_hugepages (never lowers it) and
#                             needs a privileged container: for CI runners,
#                             not for a host you share.
#        DAQIRI_REQUIRE_RAW_ENGINES=1  a test that would skip for want of a raw
#                             engine or of hugepages fails instead
# A test that ctest reports as skipped fails the run: a skip is not a pass.
set -eu

build=${1:-build}
root=$(pwd)

# The checkout may belong to another user than the container's
if command -v git >/dev/null 2>&1; then
	git config --global --add safe.directory "$root"
fi

cmake -S . -B "$build" \
	-DWITH_MODULES=ON -DWITH_DAQIRI_BACKEND=ON -DWITH_TESTS=ON \
	-DWITH_EMU_BACKEND=ON -DWITH_EMU_BACKEND_DYNAMIC=OFF \
	-DWITH_IIOD_EMU=ON -DWITH_GCOV=OFF \
	-DCUDAToolkit_ROOT=/usr/local/cuda \
	-DIIO_MODULES_DIR_OVERRIDE="$root/$build/"
cmake --build "$build" -j"$(nproc)"

if [ -n "${DAQIRI_CI_HUGEPAGES:-}" ]; then
	if [ "$(cat /proc/sys/vm/nr_hugepages)" -lt "$DAQIRI_CI_HUGEPAGES" ]; then
		echo "$DAQIRI_CI_HUGEPAGES" >/proc/sys/vm/nr_hugepages
	fi
	mkdir -p /dev/hugepages
	mountpoint -q /dev/hugepages || mount -t hugetlbfs nodev /dev/hugepages
	grep -i '^hugepages_' /proc/meminfo
fi

# The emulator tests and the loopback tests share 127.0.0.1:30431 and :25101:
# one test at a time
ctest --test-dir "$build" -L '^daqiri$' --output-on-failure -O "$root/$build/ctest-unit.log"
ctest --test-dir "$build" -L daqiri-emu -j1 --output-on-failure -O "$root/$build/ctest-emu.log"
ctest --test-dir "$build" -L daqiri-loopback -j1 --output-on-failure \
	-O "$root/$build/ctest-loopback.log"

cd "$build"
grep -h 'tests passed' ctest-unit.log ctest-emu.log ctest-loopback.log
if grep -E 'Skipped|Not Run|Disabled' ctest-unit.log ctest-emu.log ctest-loopback.log; then
	echo "$0: a skipped test is not a pass" >&2
	exit 1
fi
