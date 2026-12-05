# UDP platform status

## PL-sender hardware qualification, 2026-12-04

Two boards now send version-1 UDP sample mode from FPGA fabric (the
`iiod_udp_framer` in tfcollins/vrt49, an opt-in `IIOD_UDP_ENABLE=1` image)
into this backend, received with the **socket engine** from the
`libiio-daqiri-ci` image built at this branch's `55cd3384`. Each passed the
five hardware gates of vrt49 `tests/integration/test_hw_iiod_udp.py` with no
skips: setup advertised with the PL source tuple, a 60 s ramp checked by
`iio_daqiri_bench --check ramp` with every `daqiri_*` loss counter at 0, a
live-converter capture through the `daqiri:` URI, three enable/disable cycles,
and one captured datagram checked against this branch's golden parser.

| Board (labgrid place) | Sample set and rate | MTU / payload | vrt49 runs (commit) |
|---|---|---|---|
| ADRV9009-ZU11EG (`tron`), 10G SFP+ | RX0 I/Q, 245.76 MSPS, 7.864 Gbit/s | 1500 / 1456 B | 47319545720 (`fc7563f`), 47409843118 (`9d66cb2`) |
| ADRV9361-Z7035 (`lablp`), 1G SFP | RX1 I/Q, 20 MSPS, 0.640 Gbit/s | 1500 / 1456 B | 47398217063 (`9d66cb2`) |

The vrt49 platform pages (`docs/iiod-udp/platforms/zu11eg.md`, `z7035.md`)
hold the counters, bitstream hashes and earlier failing runs. The Z7035 uses
the static endpoint mode with the ABI-1 stop opt-in; the ZU11EG resolves the
receiver through its Linux interface.

Still not qualified on any board: the raw DPDK and ibverbs engines carrying
sample mode (datax_sdk_sdr#19), MTU 9000, control ABI 2 and its stop fence,
and VCU118/AD9084 (blocked at BSP discovery). The 2026-11-10 checkpoint below
is unchanged and still describes the host-only software evidence.

## Host qualification checkpoint, 2026-11-10

Branch: `feature/daqiri-udp-platforms`, based on UDP implementation
`f7be49923a3565e6beb318193569e476f604ec31`. This branch adds endpoint regression
coverage and bring-up templates; the backend already supports independent
management and data addresses, so it needs no platform-name conditions.

### Software evidence

Built in `build-daqiri` on Ubuntu 24.04.5 LTS, Linux 7.0.0-42-generic, x86_64,
against the existing DAQIRI 2026.7.0 ABI-2 installation with socket and ibverbs
engines. The configured source pin for rebuilding DAQIRI is
`7c1f5d05d01e5de6042791d5b10cabc7dc9b13f0`; the installed version and hashes
were verified, but its exact source-tree/patch provenance was not reconstructed
by this checkpoint. Record that provenance before hardware release.

Installed library SHA256:

```text
67dea37195a8eb98d3900b4fd12f2cb9e33ac066ffac53f1f434d6b5d23a4068  libdaqiri.so.2026.7.0
34d9c7c330a5f13762bec6eed08b2b1af4c0f0ef84bf4e7cd4789ee615cfb288  libdaqiri_ibverbs.so.2026.7.0
```

The unchanged-source baseline passed 8 unit, 6 emulator and 17 loopback tests
with `DAQIRI_REQUIRE_RAW_ENGINES=1`. The raw-flow parser actually ran; it did
not skip. The receive-buffer burst test ran and passed at the existing
`net.core.rmem_max=268435456`; no sysctl or NIC changes were made.

New tests prove TCP management at 127.0.0.1 can stream 64 correctly decoded
sample datagrams from 127.0.0.2, with exact oracle/counter closure. A second
test rejects the management IP when it is incorrectly offered as the data
source. Both reuse the production backend, socket engine and emulator.
Platform template endpoint tests first failed for the missing templates and
then passed with socket and ibverbs endpoint tuples checked in host byte order.

Final software suites: **8/8 unit, 6/6 emulator and 19/19 loopback passed**, with
raw engines required and no skips (loopback 94.71 s). The template's adjusted
9100-byte buffer also passed the raw endpoint parser after this combined run.

### Reproduce

```sh
cmake -S . -B build-daqiri -G Ninja \
  -DWITH_MODULES=ON -DWITH_DAQIRI_BACKEND=ON -DWITH_TESTS=ON \
  -DWITH_EMU_BACKEND=ON -DWITH_EMU_BACKEND_DYNAMIC=OFF -DWITH_IIOD_EMU=ON \
  -DCMAKE_PREFIX_PATH="$HOME/opt/daqiri-raw" \
  -DCUDAToolkit_ROOT=/usr/local/cuda-13.4 \
  -DIIO_MODULES_DIR_OVERRIDE="$PWD/build-daqiri/"
cmake --build build-daqiri -j4
ctest --test-dir build-daqiri -L '^daqiri$' -j1 --output-on-failure
ctest --test-dir build-daqiri -L daqiri-emu -j1 --output-on-failure
DAQIRI_REQUIRE_RAW_ENGINES=1 ctest --test-dir build-daqiri \
  -L daqiri-loopback -j1 --output-on-failure
```

Ports are shared between suites; run them sequentially. These commands do not
initialise the fake PCI device in the parser-tested raw template.

### Platform gates remain open

Neither VCU118/AD9084 nor ADRV9009-ZU11EG is qualified by this result. The raw
test parses flow rules; it does not install them on a NIC or receive packets
through ibverbs. Hardware reception, link/cabling/NIC/CPU selection, exact
source/firmware provenance, sustained rates, measured stop tails and Q0-Q8
still require each board's matched image and available rig. Both example
YAMLs contain documentation addresses and must be adapted after discovery.
VCU118 additionally needs its exact AD9084 card/profile and working Linux/IIO
BSP. Do not substitute FMCDAQ3/VRT49 traffic for version-1 sample reception.
