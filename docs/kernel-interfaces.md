# Kernel interfaces

Read from a 17489 debug kernel. Compared with a retail 17559 kernel, where the functions
used here match. Offsets are in bytes, all fields 32-bit unless noted.

## USB drivers

- `UsbdRegisterDriverObject` adds a driver to a list that is searched before any built-in
  driver, so a registered driver gets first pick of each interface.
- Only devices enumerated after registration are offered. A device that was already plugged
  in has to be replugged, or reconnected in software: `src/rescan.c` calls `UsbdResetDevice` on
  devices without a driver. (`UsbdTitleDriverResetAllUnrecognizedPorts` also exists, but
  goes through every device, including ones in use.)
- Authentication only starts for devices with an Xbox security interface. Others skip it.
- `UsbdBootEnumerationDoneEvent` is set once the devices connected at power-on have been set
  up, at the latest after 15 seconds. The system waits for it, so do not reconnect devices before.
- Do not call printf-style C library functions in callbacks: they use per-thread data and
  may allocate memory.
- Callbacks run on hardware thread 2 at DISPATCH_LEVEL, and most `Usbd*` calls require that.
- The kernel selects the adapter's first configuration.
- `UsbdOpenEndpoint(dev, type, address, max_packet, interval, &handle)`: type 2 is bulk,
  3 interrupt. High-speed bulk transfers go through EHCI.
- Keep a transfer within 20480 bytes from the start of a page. The kernel splits longer ones,
  and in a test receiving stopped for good, without an error, when they could first fill up
  that far. The exact cause was not confirmed.
- Any error on a bulk endpoint halts it until `UsbdResetEndpoint(dev, handle, reset_toggle)`.
- Cancelled transfers complete in the reverse of the order they were cancelled in.
- A transfer without data must have a NULL buffer.
- Structures: see `src/xusbd.h`.

## Threads

- System threads (`ExCreateThread` flag 2) have priorities 2 to 9, normally 5. Games have 10 to
  17, normally 13. Flag 20 or `KeSetPriorityClassThread(thread, 1)` gives a system thread those.
- On hardware threads 2 to 5, priorities 2 to 9 run only in a window of about 1 ms that starts
  at each vertical blank, even if the hardware thread is idle, and 10 to 17 only outside it.
- On hardware threads 0 and 1 there is no such window, so priorities 2 to 9 never run, and
  `KeSetAffinityThread` stops the console when asked to put such a thread there.

## Network devices

`NicRegisterDevice(2, dev)` adds a device to the slot used by USB wireless adapters.
`NicUnregisterDevice(2, dev)` removes it, and `finalize` is called when it can be freed.

The kernel sends through the built-in port whenever that has a link, and through this slot
otherwise. So the adapter is used when nothing is plugged into the built-in port.

`dev` starts with: list entry (00, must be zero), rank id (08), service table (0C).
The rank id must be one the kernel knows. From highest to lowest priority: 2, 40000002, 1,
80000004, 80000003, C0000003. Only the highest-ranked device is used. Microsoft's Wi-Fi
adapters use 1, 80000004, 40000002 and C0000003.

Service table:

| Offset | Function |
|---|---|
| 00 | set unicast address (mac) |
| 04 | attach (dev, attach info) |
| 08 | detach (dev) |
| 0C | flush transmit queue (user) |
| 10 | transmit (user, flag, data, length, context) |
| 14 | set multicast list (addresses, size in bytes) |
| 18 | get option (user, id, buffer, &size, &unhandled) |
| 1C | set option (user, id, buffer, size, &unhandled) |
| 20 | get link state: 10000 = known, 1 = up, 2 = 100 Mbit, 4 = 10 Mbit, 8 = full duplex, 10 = half duplex, 20 = wireless |
| 24 | add statistics: 64-bit sent bytes (00) and received bytes per frame type (08), 32-bit sent frames (30) and received frames per type (34) |
| 28 | exclusive (not called through this table as far as seen) |
| 2C | receive filter changed (user, type mask); a no-op in Microsoft's driver |
| 30 | prepare for shutdown |
| 34 | finalize (dev) |

Attach info (28 bytes) gives the driver its callbacks:

| Offset | Meaning |
|---|---|
| 08 | context, passed first to each callback |
| 0C | received (context, frame, length, nic, type) |
| 10 | transmit done (context, packet context) |
| 14 | link state changed (context) |

The system flushes in a loop until every packet it sent has been reported as sent, possibly
with its own lock held. Reporting must therefore never depend on another thread at that point.

Transmit must call the "transmit done" callback in the attach info **and** the one in the
user object (`user+08` points to the user's own attach info). Received frame types: 1 for our address,
2 for our second address, 3 multicast, 4 broadcast, 0 anything else.
