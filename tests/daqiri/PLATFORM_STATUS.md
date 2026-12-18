# UDP platform status

## Raw engines at an MTU of 9000, host qualification, 2026-12-17

UDP sample mode now goes through the DAQIRI raw engines, with the datagrams
and at the rate of the VCU118 + FMCDAQ3 stream. Qualified on a host, in
loopback: **no board has sent into a raw engine yet**.

The rate, computed first:

```text
payload    2 converters x 1233.44 MSPS x 16 bit            = 39.47 Gb/s
datagrams  39.47e9 / 8 / 8944 bytes of samples             = 551,628 /s
wire       551,628 x (8944 + 16 + 8 + 20 + 14 + 4 + 20) x 8 = 39.83 Gb/s
```

8944 bytes is what a server that sends whole 16-byte beats answers to the
8956 the backend asks for with 9018-byte packet buffers (an MTU of 9000).

### ibverbs engine, ConnectX-5 in hardware loopback: 60 s without a loss

`tests/daqiri/qualify_raw_udp.sh` with
`resources/raw-udp-loopback-ibverbs.yaml` on {host-a}: Xeon W-2295 (18 cores),
2 x 32 GB DDR4-2666, Ubuntu 24.04.5, Linux 7.0.0-42, 2048 2 MB hugepages;
ConnectX-5 (MT27800, firmware 16.32.1010, `mlx5_core`), MTU 9000; DAQIRI
2026.7.0 at `7c1f5d05` with the two patches of `CI/daqiri/patches/daqiri`,
built by `CI/daqiri/build-daqiri.sh <prefix> "dpdk ibverbs"`. The backend is
this branch's `fcc93d53`. The test's sender paces bursts of 32 frames against
the clock on a TX queue, the NIC returns them on the RX queue (the port had no
link: the loop is before the cable), and the consumer checks every sample of
every block against the ramp.

| Stage | Counted by | 60 s at 551,628 /s |
|---|---|---|
| Sender | the test | 33,097,472 datagrams in 60.000 s: 551,628.3 /s, the rate asked for within 0.0001 % |
| NIC | `ethtool -S`: `rx_vport_unicast_packets`, `_bytes` | +33,097,472, +297,943,442,944 (9002 bytes each); no drop or error counter moved |
| DAQIRI RX worker | `cqe_seen`, `err` at its stop | 33,097,472, 0 |
| Backend, datagrams | `daqiri_rx_packets`, `daqiri_rx_bytes` | 33,097,472, 296,023,789,568 (8944 each) |
| Backend, losses | `daqiri_rx_lost_packets`, `_gap_events`, `_dropped_no_block`, `_overrun_events`, `_foreign_packets`, `_malformed`, `_late_packets`, `_duplicate_packets`, `_l2_rejected`, `_zero_filled_bytes`, `daqiri_blocks_failed`, `_with_gaps` | all 0 |
| Blocks | `daqiri_blocks_completed`, the consumer | 129,287 of 129,287 (2,289,664 bytes each), 39.470 Gb/s of samples over 59.999 s, every sample the ramp's |

The 23 checks of the run passed. The same YAML and build, without `--rate`,
passed the 90 checks of the functional cases through the NIC (283 frames): a
clean stream, a gap failing one block, `lossy=1` zero-filling it, duplicate,
late, foreign and malformed datagrams, and a second enable starting a new
stream at sequence 0.

Placement in the 60 s run: DAQIRI's main thread, RX worker and TX worker, the
sender, the receive thread (`cpu=`) and the consumer each on a physical core
of their own, the six least busy ones when the run started. The host was not
reserved: no isolated CPUs, CI runners and other jobs kept 2 to 4 of its 36
CPUs busy. 64 blocks of 256 datagrams were queued; the RX packet pool held
65,536 buffers (119 ms of the stream), the TX pool 1,024. The consumer waited
for a block 46.7 % of its time and checked samples 52.9 % of it.

Margin, 10 s each with the same placement rule: 620,000 /s (44.4 Gb/s of
samples) and 660,000 /s (47.2 Gb/s) passed all 23 checks. At 700,000 /s
(50.1 Gb/s) the receive thread no longer emptied the packet buffers: the NIC
counted every frame, DAQIRI's worker 155,200 fewer, and
`daqiri_rx_lost_packets` reported exactly those.

What it took. The first 60 s runs lost nothing up to the tracker and still
dropped 7.6 % of the datagrams for want of a queued block
(`daqiri_rx_dropped_no_block` 2,503,944 in 9,563 overruns). The consumer was
not slow: a quarter of its time went into `iio_block_enqueue()`, up to 3.7 ms
a call, waiting for the buffer's lock, which the receive thread held through
each burst of 256 frames and took again before a sleeping thread could run.
The receive thread now gives way between two datagrams (`fcc93d53`); an
enqueue takes 2 µs on average. Copying into the blocks with non-temporal
stores was tried and dropped: no gain at 620,000 to 700,000 /s, and the
consumer then spent a tenth to a fifth more time reading its samples.

### DPDK engine, software loopback

`resources/raw-udp-loopback-dpdk.yaml` with 16,384-buffer pools and the same
rate, blocks and placement rule, no NIC: 60 s at 551,628.3 /s, 33,097,472
datagrams sent and received, every loss counter 0, 129,287 blocks bit-exact,
23 checks passed. CI runs the functional cases of this loopback on every
change (`daqiri_udp_raw_engine`, with `DAQIRI_REQUIRE_RAW_ENGINES=1`).
DAQIRI's software loopback ends the process when its worker runs out of burst
metadata, which a busy host provokes: an earlier 60 s run died that way with
17 CPUs busy.

### Reproduce

```sh
CI/daqiri/build-dpdk.sh <dpdk-prefix>
CI/daqiri/build-daqiri.sh <prefix> "dpdk ibverbs" <dpdk-prefix>
# configure and build as below, with -DCMAKE_PREFIX_PATH=<prefix>
DAQIRI_HW_PCI=0000:65:00.0 DAQIRI_HW_LOCK=<the NIC's lock file> \
IIOD_EMU=build-daqiri/iiod-emu/iiod-emu \
tests/daqiri/qualify_raw_udp.sh build-daqiri/tests/daqiri/test_udp_raw_engine \
    tests/daqiri/resources/raw-udp-loopback-ibverbs.yaml enp101s0np0 \
    --rate 551628 --seconds 60 --tx-core <a> --rx-core <b> --app-core <c> --json q.json
```

with `CAP_NET_RAW`, and `master_core` and the queues' `cpu_core` of the YAML
on three more idle cores (`tests/daqiri/README.md`, "Host qualification on a
NIC").

### Still open

- A board sending into a raw engine. The loopback has no PHY, FEC or cable,
  and its sender is the test, not a framer in fabric; the VCU118 + FMCDAQ3
  stream itself was not received. Sender and receiver also share one host
  here, its cores and its memory.
- The DPDK engine on a NIC (the mlx5 PMD on the ConnectX-5). DAQIRI's DPDK
  engine has no NIC loopback, so it needs a sender outside the host's one
  port: a board, or a second port with `vrt49-dpdk-tx`.
- The port had 802.3x pause on (rx and tx), which DAQIRI warns about; it plays
  no part in a loopback and should be off for a board that cannot wait.
- Header-data split on a NIC (unit tested only), control ABI 2, GPU memory.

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
