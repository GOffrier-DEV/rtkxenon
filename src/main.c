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

static void notify(const WCHAR *text)
{
    typedef void (*QUEUE_UI)(DWORD type, DWORD user, ULONGLONG areas, const WCHAR *text, void *ctx);
    HANDLE xam;
    QUEUE_UI fn = NULL;
    if (XexGetModuleHandle("xam.xex", &xam) >= 0 &&
        XexGetProcedureAddress(xam, 656, &fn) >= 0 && fn)       /* XNotifyQueueUI */
        fn(14, 0xFF, 2, text, NULL);
}

#define MAX_TRIES 3
#define RESCAN_TICKS 150        /* 15 seconds after registering */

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
    usb_request(REQ_REGISTER);
    return TRUE;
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
        nic_set_link(phy);
        log_thread("link up, %s Mbit/s %s duplex", (phy & _1000bps) ? "1000" : (phy & _100bps) ? "100" : "10",
                   (phy & FULL_DUP) ? "full" : "half");
        notify(L"USB Ethernet connected");
    }
    last = phy;
}

static void stop_packets(void)
{
    usb_stop_tx();
    usb_stop_rx();
}

static void give_up(void)
{
    log_thread("giving up. Replug the adapter to try again.");
    notify(L"USB Ethernet: the adapter does not respond");
}

static DWORD WINAPI worker(void *arg)
{
    WORD build = XboxKrnlVersion.build;
    BOOL running = FALSE;
    int tries = 0;
    u32 n = 0, seen = 0;
    (void)arg;

    Sleep(5000);                        /* let the drives mount */
    log_thread("rtkxenon, kernel %u", build);
    if (build < 17489 || build > 17559) { log_thread("untested kernel, doing nothing"); return 0; }
    if (!usb_init()) { log_thread("could not start"); return 0; }
    log_thread("ready");

    for (;; n++) {
        u8 mac[6];
        Sleep(100);
        log_drain();
        /* An adapter that was already plugged in. Late enough for the console to have
         * finished starting its own USB devices. */
        if (n == RESCAN_TICKS && !usb_present() && !usb_gone()) {
            log_thread("looking for an adapter that was already plugged in");
            rescan_unclaimed();
        }
        if (usb_too_slow()) notify(L"USB Ethernet: connected too slowly, please replug it");
        if (usb_gone()) {
            running = FALSE;
            tries = 0;
            if (usb_closed() && nic_released()) usb_accept_next();
            continue;
        }
        if (!usb_present()) continue;
        if (running && !usb_regs_ok() && !usb_gone()) {
            log_thread("lost contact with the chip, restarting it");
            nic_set_link(0);
            stop_packets();
            running = FALSE;
            if (tries >= MAX_TRIES) give_up();
        }
        if (!running) {
            BOOL supported;
            if (tries >= MAX_TRIES) continue;       /* given up until it is replugged */
            tries++;
            stop_packets();
            running = start_chip(&supported);
            if (usb_gone()) continue;
            if (!supported) {
                tries = MAX_TRIES;
                notify(L"USB Ethernet: this chip version is not supported");
            } else if (!running && tries == MAX_TRIES) {
                give_up();
            }
            continue;
        }
        if (usb_io_failed() && nic_link_up()) {
            /* A cut-off transfer can leave half a packet in the chip, so reset that too.
             * poll_link() brings the link back. */
            log_thread("transfer error, restarting the link");
            link_down();
        }
        if (nic_take_mac(mac)) {
            chip_set_mac(mac);
            log_thread("using MAC %02X:%02X:%02X:%02X:%02X:%02X",
                       mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        }
        if (n % 5 == 0) {
            poll_link();
            usb_tick();
            if (nic_need_announce()) usb_request(REQ_LINK);
        }
        if (n % 600 == 0) tries = 0;    /* it has been working for a while */
        if (n % 100 == 0) {             /* every 10 seconds, if anything moved */
            u32 rx, tx, err, drop;
            usb_counters(&rx, &tx, &err, &drop);
            if (rx + tx + err + drop != seen)
                log_thread("frames: %u in, %u out, %u errors, %u dropped", rx, tx, err, drop);
            seen = rx + tx + err + drop;
        }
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
