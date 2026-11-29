# P1023 DPAA Ethernet backend

`p1023_fman_dpaa` uses the P1023 FMan's normal QMan/BMan data path instead
of Independent Mode. It has been RAM-booted and tested on an
AIR-CAP3702I-E-K9. Other models, including the 3602I, have not been verified.
The existing IM backend remains the default for the current SDK/repack tools.

## Current 480 / 800 MHz comparison

The current driver was remeasured at both CPU clocks with the same kernel
and root filesystem. See the [clock comparison table](CPU_CLOCK.md#current-driver-comparison-2026-11-29)
and [all 36 individual runs](CPU_CLOCK_BENCHMARK.json). Older results below
remain separate; the standard shim still leaves the inherited clock alone.

## Reverse halfword copies and clock handling, 2026-11-29

The missing `dst%4=0, src%4=2` copy case now shares the aligned big-endian
shift core with the opposite direction. This avoids generic unaligned
memcpy for alternating TSO payload offsets with an MSS such as 1318.
No guessed 256 MHz clock remains: timer controls are unavailable if the
SoC DT clock cannot be read, while frame thresholds remain usable and
hardware ITPR is left unchanged. The lab board supplies 320 MHz.

A fresh combined RAM build was measured at 480 MHz on both cores. Same
three-run, 20-second plus 3-second warmup method, no sendfile or concurrent
VM build. Local benchmark results:

| Streams | MSS | AP direction | Three runs, Mbit/s | Median | Median AP CPU |
| ---: | --- | --- | --- | ---: | ---: |
| 1 | default | TX | 670.3 / 677.6 / 681.4 | **677.6** | 63.7% |
| 1 | default | RX | 870.4 / 893.7 / 836.3 | **870.4** | 96.0% |
| 4 | default | TX | 842.8 / 820.9 / 767.9 | **820.9** | 96.8% |
| 4 | default | RX | 695.7 / 781.5 / 749.4 | **749.4** | 96.1% |
| 1 | 1318 | TX | 643.1 / 644.0 / 642.1 | **643.1** | 62.3% |
| 1 | 1318 | RX | 831.6 / 815.2 / 839.3 | **831.6** | 96.1% |

[Commands, individual CPU data and rates](P1023_DPAA_V6_BENCHMARK.json).
MSS-1318 TX recovers from the preceding local median 607.4 to 643.1 Mbit/s
(+5.9%). The separate alternating A/B/C series supports the alignment
explanation; the other local rate differences are not isolated gains.
The local image also contains separate userspace tunnel-lifecycle fixes,
which are outside this Ethernet branch. IPv4/IPv6, coalescing range/RTT
and an encrypted, byte-identical 8 MiB RAM round trip with the peer
advertising MSS 1318 passed. The unknown-clock path is compile/inspection
checked, not hardware-tested on this board.

All eight overload stages and NIC link cycles recovered without faults or
pending TX. A separate userspace patch restored upper-tunnel/bridge/VLAN
and WLAN data after those cycles, explicit down/up, direct lower/upper
tunnel deletion and an ordinary configuration reload. It is not part of
this Ethernet branch. No test firmware was flashed.

A separate unfiltered cycle profile at MSS 1318 measured shift-core 5.99%,
aligned-copy 5.48% and memcpy 0.72%. Aggregated module self samples were
17.60% across both CPUs, including idle; called kernel APIs are excluded.
These local TCP samples do not establish a forwarding-path module share.

## TX ordering, timer units and aligned copies, 2026-11-29

The next candidate adds acquire/release handoffs for TX slots and cached
consumers, publishes deferred TSO before stopping the queue, and keeps its
retry worker on an affine portal CPU. Pending-frame snapshots read the
consumer before the producer. Coalescing now reports real microseconds:
100 ITPR ticks are 80 us at the tested 320 MHz bus clock; 3276 us is accepted,
3277 us is rejected without changing either portal. Hardware defaults stay
unchanged. No existing Linux QMan/BMan or kernel-core code is modified.

Contiguous copies start at offset 66, aligning common TCP headers/payload
with NET_IP_ALIGN=2. An aligned word-copy helper replaces the fused-header
copy. This is a separate commit from the ordering/timer fixes.

A fresh local build was RAM-booted at a PMU-measured 480 MHz on both cores.
Same hardware and methodology as the preceding series: three 20-second
runs after 3 seconds warmup, no sendfile, no concurrent VM build.

| Streams | MSS | AP direction | Three runs, Mbit/s | Median | Median AP CPU |
| ---: | --- | --- | --- | ---: | ---: |
| 1 | default | TX | 671.7 / 679.4 / 681.3 | **679.4** | 64.3% |
| 1 | default | RX | 877.9 / 897.8 / 884.7 | **884.7** | 97.8% |
| 4 | default | TX | 779.7 / 834.2 / 783.8 | **783.8** | 96.6% |
| 4 | default | RX | 802.9 / 779.1 / 773.2 | **779.1** | 96.3% |
| 1 | 1318 | TX | 612.6 / 601.8 / 607.4 | **607.4** | 64.2% |
| 1 | 1318 | RX | 834.9 / 802.6 / 815.5 | **815.5** | 94.1% |

[Commands, rates, retransmits and per-core CPU](P1023_DPAA_V5_BENCHMARK.json).
P1 TX/RX is similar to the earlier series; P4 TX and the smaller-MSS TX
median are lower. These separate series do not isolate the copy change
or establish a throughput improvement. Alternating A/B runs are needed
before attributing the differences. After the direct series, all FQs were
empty with no pending TX, driver fault, QMan/BMan or MAC errors; BMI recorded
1215 out-of-buffer discards. This is not a lossless line-rate claim.

IPv6 TCP, IPv4/IPv6 UDP and an 8 MiB byte-identical RAM round trip passed.
Changing RX coalescing from 0 to 1000 us increased average ping RTT from
0.388 to 1.423 ms (20 packets each); defaults were restored. Eight overload
stages recovered without faults or pending TX. Small-packet overload
raised BMI no-buffer discards to 1,469,093. A separate temporary RAM image
forced 500 ms EQCR unavailability before and during TSO, observed the retry
worker and exercised stop/up during the hold. All four BQL inflight values
ended at zero. These are control-flow tests, not natural saturation or
performance measurements; their instrumentation is absent from this driver.

## Optimized contiguous TX, 2026-11-29

The new candidate was independently rebuilt and RAM-booted on the same
3702I at a PMU-measured 480 MHz on both cores. Linux 5.15.132, microcode
160.0.18, MTU 1500, AP iperf3 3.17.1 against a VM running 3.12; USB Ethernet
at 5000 Mb/s with a 1000/Full link. Three runs, 20 seconds after three omitted
warmup seconds, no sendfile and no simultaneous VM build. TX is AP to peer.
CPU is the whole AP across both cores, including IRQ/softirq and warmup.

| Streams | Direction at AP | Three runs, Mbit/s | Median Mbit/s | Median AP CPU |
| ---: | --- | --- | ---: | ---: |
| 1 | TX | 626.7 / 687.9 / 680.5 | **680.5** | 65.3% |
| 1 | RX | 887.9 / 852.5 / 892.4 | **887.9** | 97.7% |
| 4 | TX | 839.8 / 867.8 / 829.3 | **839.8** | 97.7% |
| 4 | RX | 771.6 / 768.1 / 799.5 | **771.6** | 96.6% |

[Commands, individual rates and CPU counters](P1023_DPAA_V4B_BENCHMARK.json).
The final source additionally validates both coalescing periods before
changing either portal. That control-path correction was checked in a
separate rebuilt RAM image: invalid inputs leave both portals unchanged,
valid settings work, and the original settings are restored. The JSON
separates the full performance series from this follow-up image. A settled
single-run follow-up reached 663.0 Mbit/s TX and 886.8 RX; the earlier startup
smoke run is retained separately because it overlapped high user CPU load.
The previous contiguous-TX baseline below measured 442.3/830.3 Mbit/s P1
TX/RX and 472.5/730.7 Mbit/s P4 TX/RX. This is a historical comparison;
the features were integrated together, not isolated in this repetition.

After the direct tests: 10,602 software-ring pressure events, no pending TX
or driver fault, and zero QMan/BMan, MAC CRC/alignment/drop counters. RX BMI
reported 945 no-buffer discards, so these are not lossless line-rate claims.
The normal runs did not exhaust EQCR. A separate temporary RAM-only patch
forced unavailability before and during TSO; both paths recovered, the
fallback worker executed, and interface stop/up during deferral drained
successfully. The injection is absent from this repository's driver.

An end-to-end lab check did uncover a tunnel-recovery issue after repeated
link/MAC cycles: Ethernet remained reachable and WireGuard handshakes worked,
but the VXLAN device was absent while its manager reported it up. Restarting
networking restored it. A later controlled A/B comparison reproduced the same loss with the older
baseline: deleting the lower tunnel device also deletes VXLAN, while its
userspace manager retains stale device state. The userspace recovery fix is
separate from this driver. NIC recovery alone does not establish service recovery.

## Review corrections

The TX producer now lives in this module: it reads the P1023 CI consumer
index and returns busy before overwriting a full seven-slot EQCR. It does
not call `qman_enqueue()`. Both CPU EQCRs must be exclusive to this module;
do not combine it with other enqueue producers. Existing Linux QMan/BMan
sources and patches remain unchanged. Linux still manages FQs, RX and BMan.

SKB gathering and software checksums run outside the IRQ-disabled EQCR
commit. Each of four TX queues uses its own producer/completion ring and
BQL accounting. The netdev does not advertise shared-SKB support. RX command attributes include
SYNC. `ethtool -S` exposes separate hardware discard, depletion, CRC and
alignment counters; zero software drops alone do not establish losslessness.

The pre-optimization baseline passed compilation/modpost against Linux
5.15.167. The optimized candidate is built and tested in a complete Linux
5.15.132 image, not mixed-version modules. Older hardware-SG benchmark
results below describe a previous candidate.
The default CPU clock properties describe the measured 480 MHz on the lab
3702I; the standard shim leaves the PLLs unchanged. Measurement: each core,
under full load, counted about 2.402 billion cycles in five seconds.
An optional [800 MHz SMP shim](CPU_CLOCK.md) is available separately.

## Data path

- RX uses 1024 BMan buffers backed by DMA-mapped page-pool pages. A received
  page becomes an SKB; a replacement goes to BMan before the SKB reaches the
  stack. Pages are recycled only after the stack releases them.
- TX has four queues with 128 contiguous 2-KiB buffers per queue. Unshared,
  uncloned linear SKBs with sufficient headroom are DMA-mapped directly;
  other SKBs are gathered into a preallocated buffer. Software TSO/TSO6
  uses Linux's `net/tso.h` helpers to produce contiguous frames from a
  TCP GSO SKB. The hardware never receives an SG table (P1023 FMAN_A005).
  `NETIF_F_SG` describes accepted SKB layout, not hardware SG use. The source
  SKB remains owned by the driver until confirmation; for software TSO,
  the last segment holds the SKB. BQL counts actual segment bytes.
- Aligned copies avoid unaligned e500v2 word loads in the common fragmented
  TCP layout. The generic copy path remains available for other layouts.
- Portal interrupts schedule NAPI. RX runs on CPU 0 and TX confirmations
  on the last affine portal (CPU 1 on the tested board). BQL and the normal
  netdev stop/wake contract handle queue pressure. A full EQCR before the
  first segment returns BUSY without consuming the SKB. If earlier TSO
  segments are already committed, the remaining prepared descriptors stay
  in the stopped TX queue. TX confirmations drain these descriptors; delayed
  work retries after one tick only while descriptors remain deferred. There
  is no enqueue busy-wait loop or periodic idle TX poll.
- The hardware parser supplies RX checksum status and IPv4/IPv6 TCP/UDP
  TX checksums. VLAN/tunnel TX offloads are not advertised; their checksums remain in
  software. MTU is limited to 1500. TCP software TSO/TSO6 supports up to
  45 segments and 64-KiB GSO SKBs; unsupported layouts use stack segmentation.

`cisco_dpaa_bus` establishes the portal LAW and QMan initiator BAR before
publishing the controllers and portals. It preserves ROMMON's existing
window when suitable. `p1023_dpaa_hw.h` contains the board's FMan, parser
and dTSEC setup. Probe reads SVR, selects R1_0 (160.0.10) or R1_1
(160.0.18), resets FMan with the MDIO bus mutex held and verifies the complete
IRAM upload before enabling it. Unknown revisions are rejected.

Three kernel **driver** patches are required:

1. `991-p1023-qbman-resources.patch`: respect QMan 2.0's 64 congestion
   groups, BMan 2.0's eight pools, and the actual pool-channel mask.
2. `992-p1023-bman-rcr-cache-order.patch`: on e500, an RCR entry spans two
   32-byte cache lines. Flush the second line before publishing VALID in
   the first; otherwise BMan can consume stale buffer addresses.
3. `993-p1023-dpaa-kconfig.patch`: select the external driver's dependencies.
   In Linux 5.15, `PAGE_POOL` is hidden; a fragment alone does not enable it.

These patches touch only Freescale hardware drivers and their Kconfig.

The earlier baseline was also compile-checked against a full upstream Linux
5.15.167 build with the three patches and OpenWrt GCC 12.3.0: both DPAA
modules passed modpost/linking, and the alternative board DT compiled
without warnings. That check does not replace booting a complete rebuilt
OpenWrt image; the hardware results below use Linux 5.15.132.

## Build and image integration

Start with the board's prepared OpenWrt kernel source/build tree. Apply the
patches before configuring it. Example using the repository's SDK layout:

```sh
repo=$PWD
export ARCH=powerpc
export STAGING_DIR="$repo/sdk/staging_dir"
export CROSS_COMPILE="$STAGING_DIR/toolchain-powerpc_8548_gcc-12.3.0_musl/bin/powerpc-openwrt-linux-musl-"
export KDIR="$repo/sdk/build_dir/target-powerpc_8548_musl/linux-mpc85xx_p1020/linux-5.15.167"

for patch in "$repo"/patches/99*-p1023-*.patch; do
    patch --fuzz=0 -p1 -d "$KDIR" < "$patch"
done
cd "$KDIR"
scripts/kconfig/merge_config.sh -m .config "$repo/driver/dpaa.config"
make olddefconfig
make -j"$(nproc)" vmlinux modules
cd "$repo"
make -C driver ETHERNET=dpaa KDIR="$KDIR" CROSS="$CROSS_COMPILE"
dtc -I dts -O dtb -o /tmp/cisco-3702i-dpaa.dtb dts/cisco-3702i-dpaa.dts
```

For a full OpenWrt source build, apply these patches in the target's kernel
patch series and merge the fragment into its kernel configuration instead
of editing a disposable build directory. Use the same board/SMP kernel
configuration and packaging steps as the existing image build.

`PHYS_64BIT` changes the DMA address type, although the CPU/kernel remain
32-bit. **Rebuild the kernel and every module together**, including the radio
modules. The new Ethernet modules cannot be dropped into the existing
prebuilt SDK/ImageBuilder image. The current `repack_openwrt*_image.py` tools
still package the IM backend; they do not perform this kernel rebuild.

Package the rebuilt kernel, all matching modules and the DPAA DTB using the
existing Cisco/SMP image wrapper. Replace the IM module/autoload entry with:

```text
marvell
fsl_pq_mdio
cisco_dpaa_bus
p1023_fman_dpaa
```

Built-in MDIO support needs no module entry. The DPAA board tree inherits
the original board's SMP reservation and flash layout, removes the unused
eTSEC/MDIO nodes and adds the portals and FMan MDIO. Do not load IM and DPAA
together. The generic `FSL_FMAN`/`FSL_DPAA_ETH` drivers remain disabled.

The additional RAM reservations are BMan FBPR at `0x1c000000` (16 MiB),
QMan FQD at `0x1d000000` (4 MiB), and QMan PFDR at `0x1e000000` (32 MiB).
The board must have 512 MiB RAM. They do not change flash partitions.

Power-cycle into ROMMON, then TFTP/RAM-boot the candidate. A warm IOS handoff
with existing QMan/BMan RAM addresses is rejected to avoid DMA into memory
now owned by Linux. An existing IOS-configured DMA state still requires a hardware reset.
The board DT enables GUTS RSTCR for Linux reboot; the SMP shim consumes the
ROMMON RAM-boot marker to prevent replaying a stale RAM entry after reboot. No flash update is needed to test the driver.

The driver preserves a valid ROMMON MAC. If it is absent, Linux assigns a
random address; set the EEPROM MAC from userspace before bringing the
interface up. The driver does not contain a hardcoded device identity.

## Lifetime and diagnostics

The board modules remain loaded until reboot. Unloading/unbinding and CPU
hotplug are not supported. Interface down/up preserves queues and DMA
buffers, stops the ports, and allows outstanding TX confirmations to drain.
A fatal DMA/queue fault disables the MAC, logs the state and schedules a
controlled reboot (not earlier than 60 seconds uptime). Hardware-owned
buffers with uncertain ownership are retained until reset. Hardware-watchdog
board wiring has not been verified.

`ip -s link show eth0` reports traffic/errors. `/proc/p1023_fman_regs` exposes
the port state, FQ occupancy, QMan/BMan error registers, TX pending/ring-full counts and the verified microcode revision
and per-CPU NAPI/RX-checksum counters. `tx_backpressure` separates EQCR
unavailability, software-ring pressure and deferred TSO, and counts zero-copy,
bounce and TSO submissions. `ethtool -c/-C` exposes QMan interrupt coalescing.

## Hardware validation and iperf3

The corrected contiguous-TX driver was tested on 2026-11-28 in a complete
RAM-booted Linux 5.15.132 image, built with OpenWrt GCC 12.3.0, on an
AIR-CAP3702I-E-K9 with two e500v2 cores measured at 480 MHz and 512 MiB RAM.
Probe reported SVR `80fc0011` and verified microcode `160.0.18`.
Management and both radio services were running; there was no WLAN client
traffic during these Ethernet tests. The installed flash image was unchanged.

The peer was iperf3 3.12 in a VM, through a USB Ethernet adapter passed
through at 5000 Mb/s, negotiating 1000 Mb/s full duplex. The AP ran iperf3
3.17.1. MTU 1500, 20 measured seconds after three omitted warmup seconds,
three runs per case, no `-Z`. Rates are receiver-reported decimal Mbit/s.

| Streams | Direction at AP | Run 1 | Run 2 | Run 3 | Median | Median AP CPU busy |
| ---: | --- | ---: | ---: | ---: | ---: | ---: |
| 1 | TX | 442.3 | 440.9 | 442.5 | **442.3** | 60.6% |
| 1 | RX | 855.4 | 803.6 | 830.3 | **830.3** | 93.1% |
| 4 | TX | 460.7 | 472.5 | 479.4 | **472.5** | 74.2% |
| 4 | RX | 750.2 | 730.7 | 727.8 | **730.7** | 96.1% |

[Per-run results, commands, retransmits and CPU counters](P1023_DPAA_REVIEW_BENCHMARK.json).
CPU busy is the whole AP's `/proc/stat` delta over both cores, including
warmup and sampling overhead, excluding idle/iowait. Thus 50% is one full
core; this is not iperf's own CPU usage. RX out-of-buffer discards occurred
under four-stream load. Separate hardware counters expose these even when
netdev software errors/drops remain zero. These results do not establish
a lossless line-rate ceiling.

The full validation session, including separate encapsulation runs, processed
about 27.2 million RX and 16.5 million TX packets. FQs were empty at the end,
with no pending TX, no driver fault and zero QMan/BMan, CRC, alignment and
MAC-drop counters. BMI reported 8852 out-of-buffer discards. A ten-second
idle sample used 2.50% whole-device CPU, with seven RX NAPI polls/seven frames
and seven confirmation polls/eight frames over the entire interval.

Equivalent commands on the AP, with an iperf3 server at `SERVER`:

```sh
iperf3 -c SERVER -J -t 20 -O 3 -P 1
iperf3 -c SERVER -J -t 20 -O 3 -P 1 -R
```

Repeat with `-P 4` for the four-stream cases. The earlier hardware-SG
candidate reached 607.9 Mbit/s TX / 803.6 Mbit/s RX with one stream;
[its historical results](P1023_DPAA_BENCHMARK.json) are retained separately.
That candidate did not avoid the P1023 hardware-SG erratum.

IPv4/IPv6 TCP and UDP, interface down/up and an 8 MiB byte-identical file
round trip passed. Ten valid and ten intentionally invalid UDP checksums
per IP version were distinguished correctly. A temporary lab-only module
invoked `ndo_tx_timeout`: the driver logged the fault and restarted the
board without a power cycle. The lab then supplied this same RAM image
again. This proves the software restart path, not a flash boot of this
candidate or physical hardware-watchdog wiring.

## References

- [Linux 5.15 DPAA driver](https://github.com/gregkh/linux/blob/v5.15.132/drivers/net/ethernet/freescale/dpaa/dpaa_eth.c): SG format, confirmation and IRQ/NAPI contracts.
- [NXP P1023 integration](https://github.com/nxp-qoriq/linux/blob/95448dd0dc9b621ae027cbefedaaa7c3d0d3ad2d/drivers/net/ethernet/freescale/sdk_fman/inc/integrations/P1023/dpaa_integration_ext.h): resource limits and errata.
- [NXP P1023 device tree](https://github.com/nxp-qoriq/linux/blob/95448dd0dc9b621ae027cbefedaaa7c3d0d3ad2d/arch/powerpc/boot/dts/fsl/p1023si-post.dtsi): portal geometry and interrupts.
- [U-Boot portal setup](https://github.com/u-boot/u-boot/blob/v2016.11/arch/powerpc/cpu/mpc85xx/portals.c): QMan initiator BAR.
