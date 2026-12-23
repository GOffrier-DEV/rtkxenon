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
void  KeSetPriorityClassThread(void *thread, BOOL foreground);
LONG  KeSetBasePriorityThread(void *thread, LONG increment);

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
/* in ms since the plugin was loaded */
#define LOG_MS    5000          /* drives are mounted */
#define TOAST_MS  20000         /* the system's message display is running */
#define RESCAN_MS 16000         /* the event above is always set by now */

/* how long the worker sleeps, in ms, unless usb_wake() ends it */
#define WAIT_IDLE 100
#define WAIT_LINK 20            /* a link is expected soon */
#define WAIT_BOOT 10            /* for the event above */
#define URGENT_MS 15000

static HANDLE g_thread;         /* the worker's kernel object */
static DWORD g_started;         /* when the chip was last started or lost its link */

/* System threads normally have priorities 2 to 9, which the kernel runs only for about 1 ms
 * after each vertical blank: a wait then costs up to 16 ms. So there are two reasons to run
 * at a game's highest priority, like the kernel's own file system threads:
 * - urgent: a link is being set up. Always for a limited time, since other system threads
 *   share this priority and hardware thread.
 * - holding: we are about to take a lock of the system, for files or modules. If we were
 *   suspended with it, everyone else who needs it would wait for us. */
static BOOL g_urgent, g_holding;

static void update_priority(void)
{
    static BOOL now;
    BOOL on = g_urgent || g_holding;
    if (now == on) return;
    now = on;
    if (on) KeSetPriorityClassThread(g_thread, TRUE);       /* 10 to 17 */
    KeSetBasePriorityThread(g_thread, on ? 16 : 0);         /* 16 = the highest of these */
    if (!on) KeSetPriorityClassThread(g_thread, FALSE);
}

static void set_urgent(BOOL on)  { g_urgent = on; update_priority(); }
static void set_holding(BOOL on) { g_holding = on; update_priority(); }

/* TRUE at most once every ms milliseconds, however often the worker wakes up. */
static BOOL due(DWORD *next, DWORD ms)
{
    DWORD t = GetTickCount();
    if ((LONG)(t - *next) < 0) return FALSE;
    *next = t + ms;
    return TRUE;
}

/* Starts the chip from any state. Returns FALSE if a register access failed. */
static BOOL start_chip(BOOL *supported, BOOL keep_link)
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
    chip_start(keep_link);
    if (nic_released()) nic_reset(mac);     /* never while the kernel still holds the device */
    nic_take_mac(mac);
    chip_set_mac(mac);
    if (!usb_regs_ok()) return FALSE;
    log_thread("chip started in %u ms", GetTickCount() - t);
    g_started = GetTickCount();
    usb_request(REQ_REGISTER);
    usb_wake();                 /* the link may be up already */
    return TRUE;
}

static void stop_packets(void)
{
    usb_stop_tx();
    usb_stop_rx();
}

static void link_down(void)
{
    set_urgent(TRUE);
    nic_set_link(0);
    log_thread("link down");
    chip_disable();
    g_started = GetTickCount();
}

static void poll_link(BOOL attached)
{
    static u16 last;
    u16 phy;
    BOOL up;
    /* Not before the kernel has given us its MAC address: with the link up it asks for an
     * IP address at once, and the reply goes to that MAC. */
    if (!attached && GetTickCount() - g_started < 500) return;
    phy = chip_link();
    up = (phy & LINK_STATUS) != 0;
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
        log_thread("link up, %s Mbit/s %s duplex",
                   (phy & _1000bps) ? "1000" : (phy & _100bps) ? "100" : "10",
                   (phy & FULL_DUP) ? "full" : "half");
        notify(L"USB Ethernet connected");
    }
    if (!up) chip_setup_phy();  /* if the first link was kept, this was left to do */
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
#ifdef BENCH
    usb_log_tx(tx - last_tx > 10000);
#endif
    seen = rx + tx + err + drop;
    last_rx = rx;
    last_tx = tx;
}

#define BUSY_FRAMES  300        /* per 100 ms, both ways: above what games send */
#define QUIET_FRAMES 150
#define QUIET_TICKS  10

/* Few packets, as in games: pass each on at once. Many: group them, which costs less
 * processor time. Slow to go back, so that pauses in a transfer do not count. */
static void watch_load(void)
{
    static u32 last;
    static int quiet;
    static BOOL busy;
    u32 rx, tx, err, drop, n;
    usb_counters(&rx, &tx, &err, &drop);
    n = rx + tx - last;
    last = rx + tx;
    quiet = n < QUIET_FRAMES ? quiet + 1 : 0;
    if (busy ? quiet < QUIET_TICKS : n < BUSY_FRAMES) return;
    busy = !busy;
    usb_set_busy(busy);
    chip_set_busy(busy);
}

static DWORD WINAPI worker(void *arg)
{
    WORD build = XboxKrnlVersion.build;
    BOOL running = FALSE, scanned = FALSE;
    BOOL fresh = TRUE;          /* the device has neither been started nor failed yet */
    BOOL log_open = FALSE;
    int tries = 0, io_tries = 0, resets = 0;
    DWORD loaded = GetTickCount(), wait = 0;
    DWORD next_tick = loaded, next_minute = loaded + 60000, next_log = loaded + 60000, next_load = loaded;
    (void)arg;

    set_urgent(TRUE);
    log_holding = set_holding;

    log_thread("rtkxenon, kernel %u", build);
    if (build < 17489 || build > 17559) return quit("untested kernel, doing nothing");
    if (!usb_init()) return quit("could not start");

    for (;;) {
        u8 mac[6];
        DWORD age;
        BOOL tick, attached, expecting, starting;
        usb_wait(wait);
        age = GetTickCount() - loaded;
        if (!log_open && age >= LOG_MS) { log_open = TRUE; log_release(); }
        log_drain();
        if (age >= TOAST_MS && g_toast) {
            set_holding(TRUE);          /* looks up a module */
            show(g_toast);
            set_holding(FALSE);
            g_toast = NULL;
        }
        if (usb_too_slow()) notify(L"USB Ethernet: connected too slowly, please replug it");

        /* Adapters that were connected before we registered. Not before the event: the
         * system waits for it, and reconnecting a device would delay it. */
        if (!scanned && !usb_gone() && (UsbdBootEnumerationDoneEvent[1] || age >= RESCAN_MS)) {
            scanned = TRUE;
            if (!usb_present()) {
                log_thread("looking for a connected adapter");
                rescan_unclaimed();
            }
        }

        /* A link is expected for a while after a start or after losing it. Without a cable
         * it never comes, so after that there is no hurry. */
        expecting = running && !nic_link_up() && GetTickCount() - g_started < URGENT_MS;
        starting = usb_present() && !usb_gone() && !running && tries <= MAX_TRIES;
        /* Restarting transfers is limited too, by MAX_TRIES. */
        set_urgent(!scanned || starting || expecting ||
                   (usb_present() && !usb_gone() && nic_link_up() && usb_io_failed()));
        wait = !scanned ? WAIT_BOOT : expecting ? WAIT_LINK : WAIT_IDLE;

        if (usb_gone()) {
            running = FALSE;
            fresh = !resets;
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
            set_urgent(TRUE);
            nic_set_link(0);
            if (!fresh) stop_packets();
            /* After a failure the PHY is set up again too, link or not. */
            if (++tries <= MAX_TRIES) running = start_chip(&supported, fresh);
            fresh = FALSE;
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

        attached = nic_attached();      /* before taking the MAC, which is set first */
        __lwsync();
        if (nic_take_mac(mac)) {
            chip_set_mac(mac);
            log_thread("using MAC %02X:%02X:%02X:%02X:%02X:%02X",
                       mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        }
        tick = due(&next_tick, 500);
        if (tick || expecting) poll_link(attached);
        if (nic_link_up() && usb_regs_ok() && due(&next_load, 100)) watch_load();
        if (tick) {
            usb_tick();
            if (nic_need_announce()) usb_request(REQ_LINK);
        }
        if (due(&next_minute, 60000)) tries = io_tries = resets = 0;    /* working for a while */
        if (due(&next_log, 60000)) log_counters();
#ifdef BENCH
        {
            static DWORD up_since;      /* a minute with a link, so signing in is over */
            static BOOL done;
            if (!nic_link_up()) up_since = 0;
            else if (!up_since) up_since = GetTickCount();
            else if (!done && GetTickCount() - up_since > 60000) {
                done = TRUE;
                bench_run(mac);
                usb_log_tx(FALSE);
            }
        }
#endif
    }
}

BOOL WINAPI DllMain(HANDLE module, DWORD reason, void *reserved)
{
    (void)module; (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DWORD id;
        /* 2 = system thread, so it outlives the running title. 0x20 = a game's priorities, see
         * set_urgent(). 0x80 = return the object, not a handle. Top byte: hardware thread 2,
         * where the USB work runs anyway; low priorities are not allowed on 0 and 1. */
        ExCreateThread(&g_thread, 0, &id, (void *)XapiThreadStartup, worker, NULL, 0x040000A2);
    }
    return TRUE;
}
