/* SPDX-License-Identifier: GPL-2.0-only */
/* Development build only (build.bat bench): measures the way out without the network stack,
 * the FTP server or the hard drive. Logs the results, once, a minute after the link is up. */
#include "driver.h"
#include "frame.h"
#include <string.h>

#define TEST_MS     2000
#define BUF         16384

/* EHCI registers, at the addresses in the kernel's UsbdDriverEntry(). Little-endian. */
#define EHCI(n)     ((volatile u8 *)((n) ? 0x7FEA5000 : 0x7FEA3000))
#define HCCPARAMS   8
#define HCC_PARK    0x0004      /* several packets per visit to an endpoint are possible */
#define CMD_PARK    0x0B00      /* that switched on, and the most packets: 3 */

static u8 g_mac[6];

static u32 mmio_read(volatile u8 *p) { return __loadwordbytereverse(0, (void *)p); }

/* USB DPC, where the kernel also changes this register. Returns the old setting. */
u32 bench_park(u32 controller, u32 setting)
{
    volatile u8 *base = EHCI(controller), *cmd = base + base[0];
    u32 v = mmio_read(cmd);
    if (controller > 1 || !(mmio_read(base + HCCPARAMS) & HCC_PARK)) return 0;
    __storewordbytereverse((v & ~CMD_PARK) | (setting & CMD_PARK), 0, (void *)cmd);
    __eieio();
    return v & CMD_PARK;
}

/* Addressed to ourselves, so the first switch throws it away. */
static void make_frame(u8 *f)
{
    memset(f, 0x55, FRAME_MAX);
    memcpy(f, g_mac, 6);
    memcpy(f + 6, g_mac, 6);
    f[12] = 0x88; f[13] = 0xB5;         /* reserved for local experiments */
}

static u32 fill(u8 *buf, u32 extra)
{
    static u8 f[FRAME_MAX];
    unsigned used = 0;
    make_frame(f);
    while (frame_tx_add(buf, BUF, &used, f, FRAME_MAX)) ;
    if (extra) frame_tx_add(buf, BUF, &used, f, extra);
    return used;
}

static u32 mbit(u32 bytes, u32 ticks)   /* 50 ticks = 1 us */
{
    return ticks ? (u32)((ULONGLONG)bytes * 400 / ticks) : 0;
}

/* The same filled buffers over and over: only the controller, the cable and the chip. */
static void pipe(const char *name, int depth, u32 extra, BOOL set_park, u32 park)
{
    BENCH_RESULT r;
    u32 len;
    int i;
    if (!nic_link_up() || usb_io_failed() || !usb_bench_idle()) return;
    for (i = 0, len = 0; i < BENCH_BUFFERS; i++) len = fill(usb_bench_buffer(i), extra);
    usb_bench_start(depth, len, set_park, park);
    Sleep(TEST_MS);
    usb_bench_stop(&r);
    log_thread("  %s: %u Mbit/s, %u transfers of %u bytes, %u us each", name,
               mbit(r.bytes, r.ticks), r.transfers, len,
               r.transfers > 1 ? r.ticks / (r.transfers - 1) / 50 : 0);
}

/* Through usb_send(), as the network stack does: adds our copying and locking. */
static void copied(void)
{
    static u8 f[FRAME_MAX];
    u32 start, t, spent = 0, n = 0;
    if (!nic_link_up() || usb_io_failed()) return;
    make_frame(f);
    start = (u32)__mftb();
    while ((t = (u32)__mftb()) - start < TEST_MS * 50000) {
        if (!usb_tx_room()) { Sleep(1); continue; }
        usb_send(f, FRAME_MAX);
        spent += (u32)__mftb() - t;
        n++;
    }
    log_thread("  through usb_send: %u Mbit/s, %u ns per frame in usb_send",
               mbit(n * (FRAME_MAX + TX_DESC_SIZE + 2), t - start), n ? spent / n * 20 : 0);
}

void bench_run(const u8 mac[6])
{
    u32 c = usb_controller(), hcc, cmd;
    volatile u8 *base = EHCI(c);
    memcpy(g_mac, mac, 6);
    if (c > 1 || mmio_read(base) >> 16 != 0x0100) {     /* EHCI 1.0 */
        log_thread("bench: no EHCI controller where it should be");
        return;
    }
    hcc = mmio_read(base + HCCPARAMS);
    cmd = mmio_read(base + base[0]);
    log_thread("bench: EHCI %u, HCCPARAMS %08X, USBCMD %08X: park %s, %s, %u packets", c, hcc, cmd,
               hcc & HCC_PARK ? "possible" : "not possible", cmd & 0x800 ? "on" : "off", cmd >> 8 & 3);
    pipe("8 queued", 8, 0, FALSE, 0);
    pipe("8 queued, multiple of 512", 8, 112, FALSE, 0);        /* 10 * 1524 + 8 + 112 = 30 * 512 */
    pipe("3 queued", 3, 0, FALSE, 0);
    pipe("2 queued", 2, 0, FALSE, 0);
    pipe("1 queued", 1, 0, FALSE, 0);
    if (hcc & HCC_PARK) {
        pipe("8 queued, park off", 8, 0, TRUE, 0);
        pipe("8 queued, park 3", 8, 0, TRUE, CMD_PARK);
    }
    copied();
    log_thread("bench: done");
}
