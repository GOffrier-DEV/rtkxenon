<img src="assets/icon.svg" width="64" height="64" alt="">

# rtkxenon

An open source driver for Realtek RTL8153 USB Ethernet adapters (`0BDA:8153`) on the
Xbox 360's stock kernel. The dashboard and games should see it as a normal wired connection.

Needs a console that runs unsigned code, on kernel 17489 to 17559, with USB 2.0 ports.

**Status: experimental, but working.** Tested with chip version 5C20 on a Trinity with kernel
17559: Xbox Live works, at about 200 Mbit/s down. Over FTP, 180 Mbit/s to the console and
155 from it. The built-in port is limited to 100.

**Possible freeze:** with an earlier version (`bcf792b`) the console froze once while the adapter
was plugged in without a network cable. The likely reasons have been addressed, and three starts
in that setup went well since, but the cause was never confirmed. If it happens to you, please
open an issue with the newest log.

## Install

1. Build it (see below) and copy `build/rtkxenon.xex` to a USB stick (not NAND, so it is easy to undo).
2. Set it as a plugin in DashLaunch's `launch.ini` and restart.
3. Take the network cable out of the console, put it in the adapter, and plug the adapter in.
   It can stay plugged in: the link is then up about 0.4 seconds after the plugin loads, in time
   for the automatic Xbox Live sign-in. As the first plugin in `launch.ini` it loads soonest.

The console prefers its built-in port, so the adapter is only used while that port is empty.
It keeps the console's own MAC address. A Microsoft Wi-Fi adapter is not used while this one
is plugged in.

Each run writes a new log, `rtkxenon-01.log`, `rtkxenon-02.log` and so on, to the root of the
hard drive, or of a USB stick if there is no hard drive. After 99, the last one is overwritten.

If the console does not boot properly, unplug the stick and the adapter and restart.

`build/rtkxenon-probe.xex` is a read-only test: it only logs the adapter's chip version and
MAC address. Do not load both. `build/rtkxenon-dumpkrnl.xex` is a development tool that saves
a copy of the console's kernel for analysis; the driver does not need it.

## Build

Needs the Xbox 360 SDK (not included): run `build.bat`. `tests\run.bat` tests the packet
framing on the PC, `tests/ftpbench.sh` tests transfers with a console that runs an FTP server.
The former needs Visual Studio with C++. `tests\hwtest.bat` runs the chip code against
a real adapter on the PC, which must first be switched to the WinUSB driver.

`build.bat bench` builds `build/rtkxenon-bench.xex`, a development version that sends test
frames for about 16 seconds, a minute after the link is up, and logs how fast that went.

## Layout

- `src/chip.c`: chip setup, ported from the Linux r8152 driver
- `src/usb.c`: device arrival, register access, packet transfers
- `src/rescan.c`: finds an adapter that was plugged in before the plugin loaded
- `src/bench.c`: measures sending, only in the bench build
- `src/nic.c`: network device interface to the kernel
- `src/main.c`: plugin entry and worker thread
- `tools/deploy.ps1`: updates and restarts a console that runs xbdm, and shows the log
- [docs/kernel-interfaces.md](docs/kernel-interfaces.md): how the kernel side works

Not supported: other Realtek chips, jumbo frames, checksum offload, wake-on-LAN,
energy-efficient Ethernet, Realtek's optional firmware patches.

## Known issues

Original Xbox games may freeze the console with the adapter in use. NetUsb360 found and fixed
this in its own driver: the emulator hangs when a packet is reported as sent from inside the
send call, which this driver also does. Not tested here. A first attempt at the same fix made
a console freeze while starting, so it is not included.

## Earlier projects

This was not the first USB Ethernet driver for the Xbox 360, or the first for this chip:

- [CUsbEnet](https://github.com/proferabg/CUsbEnet) by proferabg (August 2026) ports the driver
  Microsoft shipped in early development recoveries, and adds ASIX and Realtek chips. It
  supports more adapters than this project, including the RTL8153B.
- [NetUsb360](https://github.com/marcusisdahl/NetUsb360) by marcusisdahl is a faster fork of it.
  Its ideas of larger receive transfers and delivering packets in batches were tried here too.
  They brought no measurable gain with this chip, which already reaches about 224 Mbit/s, so
  they are not used.
- [AnyLink360](https://github.com/Tupapa2712/AnyLink360) by Tupapa2712 includes USB Ethernet
  support based on them.

rtkxenon was written without knowledge of them and shares no code with them. Load only one of
these drivers at a time.

## How the Xbox side was worked out

Microsoft does not document the kernel's USB driver and network device interfaces. They were
worked out by reverse engineering: reading a 17489 debug kernel with its symbols, then
comparing it with a retail 17559 kernel and `xam.xex`. The function and structure layouts in
`src/` and `docs/` come from that. No Microsoft code is included.

## Licence

GPL-2.0-only, see [LICENSE](LICENSE). Contains code from the Linux kernel,
Copyright (c) 2014 Realtek Semiconductor Corp.
