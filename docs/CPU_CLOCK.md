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
