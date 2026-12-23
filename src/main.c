/* SPDX-License-Identifier: GPL-2.0-only */
/* Plugin entry and the worker thread, which owns the chip. */
#include "driver.h"
#include "r8152_regs.h"
#include "rescan.h"
#include <stdio.h>

DWORD ExCreateThread(HANDLE *h, DWORD stack, DWORD *id, void *startup,
                     LPTHREAD_START_ROUTINE fn, void *arg, DWORD flags);
void  XapiThreadStartup(void (*fn)(void *), void *arg);
LONG  XexGetModuleHandle(const char *name, HANDLE *h);
LONG  XexGetProcedureAddress(HANDLE h, DWORD ordinal, void *out);
typedef struct { WORD major, minor, build, qfe; } KRNL_VERSION;
__declspec(dllimport) KRNL_VERSION XboxKrnlVersion;     /* a variable, not a function */

/* A kernel event: type, signalled, wait list. Set once, when the USB devices that were
 * connected at power-on have been set up, at the latest after 15 seconds. */
__declspec(dllimport) volatile DWORD UsbdBootEnumerationDoneEvent[4];

static void show(const WCHAR *text)
{
    typedef void (*QUEUE_UI)(DWORD type, DWORD user, ULONGLONG areas, const WCHAR *text, void *ctx);
    HANDLE xam;
    QUEUE_UI fn = NULL;
    if (XexGetModuleHandle("xam.xex", &xam) >= 0 &&
        XexGetProcedureAddress(xam, 656, &fn) >= 0 && fn)       /* XNotifyQueueUI */
        fn(14, 0xFF, 2, text, NULL);
}

static const WCHAR *g_toast;    /* the newest wins; shown once the system can */
static void notify(const WCHAR *text) { g_toast = text; }

#define MAX_TRIES 3
/* in 100 ms ticks since the plugin was loaded */
#define LOG_TICKS    50         /* drives are mounted */
#define TOAST_TICKS  200        /* the system's message display is running */
#define RESCAN_TICKS 160        /* the event above is always set by now */

static DWORD g_started;         /* when the chip was last started */

/* Starts the chip from any state. Returns FALSE if a register access failed. */
static BOOL start_chip(BOOL *supported)
{
    u8 mac[6];
    DWORD t = GetTickCount();

    usb_regs_clear();
    *supported = chip_version() != 0;
    if (!usb_regs_ok()) { *supported = TRUE; return FALSE; }
    if (!*supported) return FALSE;
    if (!chip_read_mac(mac)) {
        if (!usb_regs_ok()) return FALSE;
        mac[0] = 0x02;          /* locally administered; the console's own replaces it */
        mac[1] = 0x81; mac[2] = 0x53;
        mac[3] = (u8)t; mac[4] = (u8)(t >> 8); mac[5] = (u8)(t >> 16);
        log_thread("the adapter has no valid MAC address, making one up");
    }
    log_thread("adapter MAC %02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    chip_start();
    if (nic_released()) nic_reset(mac);     /* never while the kernel still holds the device */
    nic_take_mac(mac);
    chip_set_mac(mac);
    if (!usb_regs_ok()) return FALSE;
    log_thread("chip started in %u ms", GetTickCount() - t);
    g_started = GetTickCount();
    usb_request(REQ_REGISTER);
    return TRUE;
}

static void stop_packets(void)
{
    usb_stop_tx();
    usb_stop_rx();
}

static void link_down(void)
{
    nic_set_link(0);
    log_thread("link down");
    chip_disable();
}

static void poll_link(void)
{
    static u16 last;
    u16 phy = chip_link();
    BOOL up = (phy & LINK_STATUS) != 0;
    if (!usb_regs_ok()) return;
    /* A changed speed means the link dropped between two polls. */
    if (nic_link_up() && (!up || phy != last)) link_down();
    if (up && !nic_link_up() && usb_regs_ok()) {
        chip_enable();
        usb_start_io();
        if (!usb_regs_ok()) return;
        if (usb_io_failed()) {          /* old transfers are still there: the next poll tries again */
            chip_disable();
            return;
        }
        nic_set_link(phy);
        log_thread("link up at %u ms, %s Mbit/s %s duplex", GetTickCount(),
                   (phy & _1000bps) ? "1000" : (phy & _100bps) ? "100" : "10",
                   (phy & FULL_DUP) ? "full" : "half");
        notify(L"USB Ethernet connected");
    }
    /* Until the first negotiation is over the link is "not known yet", as with the
     * built-in port, so the system waits instead of reporting no network. */
    if (!up && GetTickCount() - g_started >= 5000) nic_set_link(0);
    last = phy;
}

/* Restarts packet transfers after an error. A cut-off transfer can leave half a packet in
 * the chip, so that is reset too. The link stays reported as up: a change would make the
 * system drop every connection. */
static void restart_io(void)
{
    log_thread("transfer error, restarting transfers");
    chip_disable();
    if (chip_link() & LINK_STATUS) {
        chip_enable();
        usb_start_io();
    } else if (usb_regs_ok()) {
        nic_set_link(0);
        log_thread("link down");
    }
}

static DWORD quit(const char *why)
{
    log_thread("%s", why);
    Sleep(5000);
    log_release();
    return 0;
}

static void log_counters(void)
{
    static u32 seen, last_rx, last_tx;
    u32 rx, tx, err, drop;
    USB_PERF p;
    usb_counters(&rx, &tx, &err, &drop);
    usb_perf(&p);
    if (rx + tx + err + drop == seen) return;
    log_thread("frames: %u in, %u out, %u errors, %u dropped", rx, tx, err, drop);
    if (rx - last_rx + tx - last_tx > 10000 && p.rx_transfers && p.tx_transfers)
        log_thread("  busy: %u.%u in and %u.%u out per transfer, receiving took %u ms, longest %u us",
                   (rx - last_rx) / p.rx_transfers, (rx - last_rx) * 10 / p.rx_transfers % 10,
                   (tx - last_tx) / p.tx_transfers, (tx - last_tx) * 10 / p.tx_transfers % 10,
                   p.rx_ticks / 50000, p.rx_longest / 50);
    seen = rx + tx + err + drop;
    last_rx = rx;
    last_tx = tx;
}

static DWORD WINAPI worker(void *arg)
{
    WORD build = XboxKrnlVersion.build;
    BOOL running = FALSE, scanned = FALSE;
    int tries = 0, io_tries = 0, resets = 0;
    u32 n = 0;
    (void)arg;

    log_thread("rtkxenon, kernel %u, loaded at %u ms", build, GetTickCount());
    if (build < 17489 || build > 17559) return quit("untested kernel, doing nothing");
    if (!usb_init()) return quit("could not start");

    for (;; n++) {
        u8 mac[6];
        Sleep(100);
        if (n == LOG_TICKS) log_release();
        log_drain();
        if (n >= TOAST_TICKS && g_toast) { show(g_toast); g_toast = NULL; }
        if (usb_too_slow()) notify(L"USB Ethernet: connected too slowly, please replug it");

        /* Adapters that were connected before we registered. Not before the event: the
         * system waits for it, and reconnecting a device would delay it. */
        if (!scanned && !usb_gone() && (UsbdBootEnumerationDoneEvent[1] || n >= RESCAN_TICKS)) {
            scanned = TRUE;
            if (!usb_present()) {
                log_thread("looking for a connected adapter at %u ms", GetTickCount());
                rescan_unclaimed();
            }
        }
        if (usb_gone()) {
            running = FALSE;
            tries = io_tries = 0;
            if (usb_closed() && nic_released()) usb_accept_next();
            continue;
        }
        if (!usb_present()) {
            /* A second adapter was turned down while the first was in use. */
            if (scanned && usb_refused()) { Sleep(500); rescan_unclaimed(); }
            continue;
        }

        if (running && usb_io_failed() && nic_link_up()) {
            if (++io_tries <= MAX_TRIES) restart_io();
            else {
                log_thread("transfers keep failing, restarting the chip");
                io_tries = 0;
                running = FALSE;
            }
        }
        if (running && !usb_regs_ok() && !usb_gone()) {
            log_thread("lost contact with the chip, restarting it");
            running = FALSE;
        }
        if (!running) {
            BOOL supported = TRUE;
            if (tries > MAX_TRIES) continue;                    /* given up until it is replugged */
            nic_set_link(0);
            stop_packets();
            if (++tries <= MAX_TRIES) running = start_chip(&supported);
            if (usb_gone() || running) continue;
            if (!supported) {
                tries = MAX_TRIES + 1;
                notify(L"USB Ethernet: this chip version is not supported");
            } else if (tries > MAX_TRIES && !resets++) {
                log_thread("no luck, reconnecting the adapter");
                usb_request(REQ_RESET);
            } else if (tries > MAX_TRIES) {
                log_thread("giving up. Replug the adapter to try again.");
                notify(L"USB Ethernet: the adapter does not respond");
                resets = 0;
                usb_request(REQ_UNREGISTER);                    /* lets Wi-Fi take over */
            }
            continue;
        }

        if (nic_take_mac(mac)) {
            chip_set_mac(mac);
            log_thread("using MAC %02X:%02X:%02X:%02X:%02X:%02X",
                       mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        }
        if (n % 5 == 0 || !nic_link_up()) poll_link();
        if (n % 5 == 0) {
            usb_tick();
            if (nic_need_announce()) usb_request(REQ_LINK);
        }
        if (n % 600 == 0) tries = io_tries = resets = 0;        /* it has been working for a while */
        if (n % 100 == 0) log_counters();
    }
}

BOOL WINAPI DllMain(HANDLE module, DWORD reason, void *reserved)
{
    (void)module; (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        HANDLE h;
        DWORD id;
        /* 2 = system thread, so it outlives the running title */
        ExCreateThread(&h, 0, &id, (void *)XapiThreadStartup, worker, NULL, 2);
    }
    return TRUE;
}
