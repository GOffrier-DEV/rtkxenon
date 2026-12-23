<img src="assets/icon.svg" width="64" height="64" alt="">

# rtkxenon

An open source driver for Realtek RTL8153 USB Ethernet adapters (`0BDA:8153`) on the
Xbox 360's stock kernel. The dashboard and games should see it as a normal wired connection.

Needs a console that runs unsigned code, on kernel 17489 to 17559, with USB 2.0 ports.

**Status: experimental, but working.** Tested with chip version 5C20 on a Trinity with kernel
17559: Xbox Live works, at about 200 Mbit/s. The built-in port is limited to 100.

## Install

1. Copy `build/rtkxenon.xex` to a USB stick (not NAND, so it is easy to undo).
2. Set it as a plugin in DashLaunch's `launch.ini` and restart.
3. Take the network cable out of the console, put it in the adapter, and plug the adapter in.
   One that is plugged in before the console starts is picked up after about 20 seconds.

The console prefers its built-in port, so the adapter is only used while that port is empty.
It keeps the console's own MAC address. A Microsoft Wi-Fi adapter is not used while this one
is plugged in.

Each run writes a new log, `rtkxenon-01.log`, `rtkxenon-02.log` and so on, to the root of the
hard drive, or of a USB stick if there is no hard drive. If the console does not boot properly, unplug the stick and restart.

`build/rtkxenon-probe.xex` is a read-only test: it only logs the adapter's chip version and
MAC address. Do not load both.

## Build

Needs the Xbox 360 SDK (not included): run `build.bat`. `tests\run.bat` tests the packet
framing on the PC and needs Visual Studio with C++. `tests\hwtest.bat` runs the chip code against
a real adapter on the PC, which must first be switched to the WinUSB driver.

## Layout

- `src/chip.c`: chip setup, ported from the Linux r8152 driver
- `src/usb.c`: device arrival, register access, packet transfers
- `src/rescan.c`: finds an adapter that was plugged in before the plugin loaded
- `src/nic.c`: network device interface to the kernel
- `src/main.c`: plugin entry and worker thread
- [docs/kernel-interfaces.md](docs/kernel-interfaces.md): how the kernel side works

Not supported: other Realtek chips, jumbo frames, checksum offload, wake-on-LAN,
energy-efficient Ethernet, Realtek's optional firmware patches.

## Licence

GPL-2.0-only, see [LICENSE](LICENSE). Contains code from the Linux kernel,
Copyright (c) 2014 Realtek Semiconductor Corp.
