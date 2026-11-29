# Standard and 800 MHz SMP shims

The standard shim leaves the inherited CPU clock alone and starts both cores.
On the tested AIR-CAP3702I-E-K9, a cold boot through ROMMON supplies 480 MHz.
The optional shim selects 800 MHz on both cores of the SC1023 revision 1.1
(`SVR=0x80fc0011`). Other revisions skip the clock sequence.

Both variants use the same secondary boot page, HID1/cache setup and
time-base synchronisation. The 800 MHz path runs before L2 enable and before
core 1 is released. It prepares POWMGTCSR1, sets both PMJCR ratios to 5:2,
requests the PLL jog, then restores POWMGTCSR1 and DEVDISR. Restoring DEVDISR
is necessary: the jog leaves core 1 and its time base disabled otherwise.
CCB/FMan stay at 320 MHz and the time base stays at 40 MHz.

## Build and select

The OpenWrt 23.05 repacker builds both shims and selects the requested one.
It also sets both CPU `clock-frequency` properties in its private DTB copy;
the bus and time-base properties are unchanged. `fdtput` from the device-tree
compiler tools must be installed in addition to the repacker's existing SDK
and image prerequisites.

```sh
python3 tools/repack_openwrt_image.py --cpu-mhz 480
cp ~/Downloads/openwrt-3702i.bin ~/Downloads/openwrt-3702i-standard.bin

python3 tools/repack_openwrt_image.py --cpu-mhz 800
cp ~/Downloads/openwrt-3702i.bin ~/Downloads/openwrt-3702i-800mhz.bin
```

With no option, the repacker selects the standard shim. This option is for
the 23.05 repacker; the separate 25.x repacker is unchanged.

To build the two standalone shim binaries for an existing wrapper layout:

```sh
export CROSS_COMPILE=/path/to/toolchain/bin/powerpc-openwrt-linux-musl-
# Example: the 23.05 repacker's stage address and wrapper continuation.
boot/smp/build.sh /tmp/cisco-shims 0x01bb0000 0x01500340
ls /tmp/cisco-shims/shim-standard.bin /tmp/cisco-shims/shim-800mhz.bin
```

Use the addresses of the actual wrapper being packaged. These binaries are
pre-kernel stages, not complete ROMMON images: the image builder must append
the chosen stage beyond the wrapper's BSS, redirect the first branch to it,
and pack the result with the Cisco image header. The repacker does this.
For a different builder, compile `shim.S` with `-DCISCO_CPU_800` only for the
800 MHz variant, and set both CPU DT properties to 800000000 for that image.
Changing the device tree alone does not change the hardware clock.

## Check the running AP

```sh
cat /sys/devices/system/cpu/online       # expected: 0-1
cat /proc/cpuinfo
taskset -c 0 sh -c 'while :; do :; done' & p0=$!
taskset -c 1 sh -c 'while :; do :; done' & p1=$!
perf stat -a -A -C 0,1 -e cycles,task-clock -- sleep 5
kill "$p0" "$p1"
```

Use a matching `perf` build. The measured cycles divided by each CPU's
task-clock should give about 0.480 or 0.800 GHz. `/proc/cpuinfo` alone is
insufficient because its frequency comes from the device tree.

The 800 MHz SMP sequence has booted on this Cisco board, including a warm
restart, with both cores independently measured at 800 MHz. This is an
optional board-specific mode, not a qualification for other models or for
continuous operation across all power and temperature conditions. Test it
with RAM/TFTP boot before changing a persistent boot image. The standard
shim does not downclock a CPU that was already running at 800 MHz; use a
cold power cycle when returning to the ROMMON 480 MHz baseline.

## Current driver comparison, 2026-11-29

The current DPAA module (SHA-256 `2ab468de…`, source `7b4c1b03…`) was tested
at both clocks on the same AIR-CAP3702I-E-K9, Linux 5.15.132. Both cores were
measured independently with PMU cycles/task-clock. Kernel, modules and root
filesystem are byte-identical: before appending the respective shim, only
six bytes in the two CPU DT clock cells differ. The standard image is
byte-identical to the preceding V6 RAM image.

Three runs per case, 20 measured seconds after three omitted warmup seconds,
no sendfile or simultaneous VM build. MTU 1500, 1000/Full Ethernet, USB peer
at 5000 Mb/s. TX means AP to peer; CPU is the whole AP across both cores,
including IRQ/softirq and warmup, rather than iperf process CPU. Column
medians are independent.

| Streams / MSS | Direction | 480 MHz Mbit/s | 800 MHz Mbit/s | Change | AP CPU 480 / 800 |
| --- | --- | ---: | ---: | ---: | --- |
| 1 / default | TX | 662.8 | 795.7 | +20.1% | 62.1% / 62.5% |
| 1 / default | RX | 822.0 | 844.1 | +2.7% | 94.7% / 87.8% |
| 4 / default | TX | 835.3 | 886.5 | +6.1% | 97.8% / 98.5% |
| 4 / default | RX | 766.6 | 825.8 | +7.7% | 96.2% / 95.4% |
| 1 / requested 1318 | TX | 621.3 | 762.9 | +22.8% | 59.0% / 61.1% |
| 1 / requested 1318 | RX | 803.2 | 884.6 | +10.1% | 90.6% / 95.9% |

The complete [36-run results](CPU_CLOCK_BENCHMARK.json) include commands,
retransmits, per-core CPU and PMU measurements. These are sequential 480 MHz
and 800 MHz series, not a randomized crossover. The single-stream RX
samples overlap substantially; the small median change is not a precise
clock-scaling result. In particular, the 800 MHz MSS-1318 RX runs span
748.8–905.2 Mbit/s. Earlier V6 results remain a separate dataset.

Both series ended with fault/TX pending/QMan/BMan errors at zero and empty
FQs. Hardware RX no-buffer discards increased by 935 at 480 MHz and 914 at
800 MHz; neither series establishes lossless line rate. At 800 MHz an
additional encrypted 8 MiB RAM round trip with peer-advertised MSS 1318 was
byte-identical. A second PMU check after the series still measured 800 MHz
on both cores. Protected NOR, boot filesystem, EEPROM and SSH/tunnel
identity hashes were unchanged. No test firmware was flashed. The full
23.05 SDK repack was not repeated; both standalone shim builds were checked
byte-for-byte against the shims in the tested images, and the standard
shim also matched its pre-change build.
