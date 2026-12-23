/* SPDX-License-Identifier: GPL-2.0-only */
/* USB side: device arrival and removal, register transfers, packet transfers.
 * The kernel requires all Usbd calls on hardware thread 2 at DISPATCH_LEVEL, so
 * other code asks for work with usb_request(), which runs dpc() there. */
#include "driver.h"
#include "frame.h"
#include "kdpc.h"
#include <string.h>

typedef struct { BYTE type, pad[3]; LONG signaled; LIST_ENTRY waiters; } KEVENT_;
C_ASSERT(sizeof(KEVENT_) == 0x10);

LONG  KeSetEvent(KEVENT_ *e, LONG increment, BOOL wait);
LONG  KeResetEvent(KEVENT_ *e);
LONG  KeWaitForSingleObject(void *obj, DWORD reason, DWORD mode, BOOL alertable, LARGE_INTEGER *t);
void *MmAllocatePhysicalMemoryEx(DWORD type, DWORD size, DWORD protect,
                                 DWORD min, DWORD max, DWORD align);
NTSTATUS UsbdOpenEndpoint(USBD_DEVICE *dev, DWORD type, DWORD address, DWORD max_packet,
                          DWORD interval, void **endpoint);
void  UsbdQueueCloseEndpoint(USBD_DEVICE *dev, USBD_TRANSFER *xfer);
void  UsbdResetEndpoint(USBD_DEVICE *dev, void *endpoint, BOOL reset_toggle);
void  UsbdResetDevice(USBD_DEVICE *dev);

#define NRX         4
#define NTX         16          /* 160 full frames: a few TCP connections' windows. The kernel is
                                 * told a frame is sent once it is copied, so it never waits. */
#define BUF_SIZE    16384       /* page aligned, so one hardware descriptor each */
#ifdef BENCH
#define NBENCH      BENCH_BUFFERS
#else
#define NBENCH      0
#endif
#define CTL_MS      1000
#define TX_STALL_TICKS 10       /* 5 seconds */
/* Transfers in flight before packets are held back to fill one. The kernel can take two
 * interrupts to report the last one as finished, so a low limit makes the later packets of
 * a burst wait. With less than 3 under load the controller can run dry between two. */
#define TX_PARTIAL_BUSY  3
#define TX_PARTIAL_LIGHT 8

typedef struct { USBD_TRANSFER x; u8 *buf; BOOL busy; } RX;
typedef struct { USBD_TRANSFER x; u8 *buf; unsigned used; } TX;

static struct {
    USBD_DEVICE  *dev;
    void         *ep0, *ep_in, *ep_out;
    volatile BOOL present, gone, closed;
    volatile BOOL occupied;     /* from open_device() until adopt() */
    volatile BOOL regs_failed;
    volatile BOOL tx_on, rx_on; /* may submit packet transfers */
    volatile BOOL io_failed;    /* an endpoint halted or stalled */
    BOOL          io_dirty;     /* worker: endpoints need resetting before use */
    u8            in_addr, out_addr;
    USBD_TRANSFER close;
} g;

typedef struct { u8 in, out; u16 in_max, out_max; } ENDPOINTS;
/* A device that arrived while the previous one was still being cleaned up. */
static struct { USBD_DEVICE *dev; ENDPOINTS ep; } g_next;

static volatile LONG g_slow, g_refused;

/* 1 = resets itself when the worker has seen it */
static KEVENT_ g_wake = { 1, { 0 }, 0, { &g_wake.waiters, &g_wake.waiters } };

static USBD_DRIVER   g_driver;
static KDPC          g_dpc;
static volatile LONG g_req;

static struct {
    USBD_TRANSFER x;
    USBD_TIMER    timer;
    KEVENT_       done;
    u8           *buf;
    volatile NTSTATUS status;
} g_ctl;

static RX g_rx[NRX];
static TX g_tx[NTX];
/* Running counts: buffers filled, handed to the controller, finished. */
static u32   g_fill, g_sent, g_done;
static DWORD g_txlock;
static volatile u32 g_partial = TX_PARTIAL_LIGHT;
static u32   g_nrx, g_ntx, g_nerr, g_ndrop;
static USB_PERF g_perf;

#ifdef BENCH
static struct {
    USBD_TRANSFER x[BENCH_BUFFERS];
    u8           *buf[BENCH_BUFFERS];
    volatile BOOL busy[BENCH_BUFFERS];
    volatile BOOL run;
    volatile LONG flying;
    int           depth;
    u32           len, first, last, done, bytes;
    BOOL          set_park;     /* change the setting at the start, and put it back at the end */
    u32           park, controller;
} g_bench;

/* Written in the DPC. A transfer added while the last one is already being sent is only
 * noticed by the controller after an interrupt, so the rate is also taken without those. */
static struct {
    u32 since, busy, bytes, steady, steady_bytes, left[4];
    BOOL ahead;                 /* two or more were still waiting after the last one finished */
} g_out;

static void out_submitted(void)
{
    if (g_sent - g_done == 1) { g_out.since = (u32)__mftb(); g_out.ahead = FALSE; }
}

static void out_finished(u32 bytes)     /* after g_done++ */
{
    u32 now = (u32)__mftb(), t = now - g_out.since, left = g_sent - g_done;
    g_out.busy += t;
    g_out.bytes += bytes;
    if (g_out.ahead) { g_out.steady += t; g_out.steady_bytes += bytes; }
    g_out.left[left < 3 ? left : 3]++;
    g_out.ahead = left >= 2;
    g_out.since = now;
}
#endif

static u16 le16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }

void usb_request(LONG bits)
{
    InterlockedOr(&g_req, bits);
    KeInsertQueueDpc(&g_dpc, NULL, NULL);
}

void usb_wake(void) { KeSetEvent(&g_wake, 1, FALSE); }

void usb_wait(DWORD ms)
{
    LARGE_INTEGER t;
    t.QuadPart = -10000 * (LONGLONG)ms;     /* relative, in 100 ns */
    KeWaitForSingleObject(&g_wake, 0, 0, FALSE, &t);
}

/* ---- registers ---- */

static void ctl_timeout(USBD_TIMER *t) { UsbdCancelAsyncTransfer((USBD_TRANSFER *)t->context); }

static void ctl_finish(NTSTATUS status)
{
    g_ctl.status = status;
    KeSetEvent(&g_ctl.done, 1, FALSE);
}

static void ctl_complete(USBD_TRANSFER *x, NTSTATUS status)
{
    (void)x;
    UsbdCancelTimer(&g_ctl.timer);
    ctl_finish(status);
}

static void ctl_submit(void)
{
    if (!g.present || g.gone) { ctl_finish(STATUS_UNSUCCESSFUL_); return; }
    UsbdQueueAsyncTransfer(g.dev, &g_ctl.x);
    g_ctl.timer.context = &g_ctl.x;
    g_ctl.timer.routine = ctl_timeout;
    UsbdSetTimer(&g_ctl.timer, CTL_MS);
}

/* data is NULL when len is 0: the kernel rejects a buffer without a length. */
static NTSTATUS control(u8 type, u8 request, u16 value, u16 index, u16 len)
{
    u8 *s = g_ctl.x.setup;
    memset(&g_ctl.x, 0, sizeof g_ctl.x);
    g_ctl.x.complete = ctl_complete;
    g_ctl.x.endpoint = g.ep0;
    g_ctl.x.buffer = len ? g_ctl.buf : NULL;
    g_ctl.x.length = len;
    s[0] = type;
    s[1] = request;
    s[2] = (u8)value; s[3] = (u8)(value >> 8);
    s[4] = (u8)index; s[5] = (u8)(index >> 8);
    s[6] = (u8)len;   s[7] = (u8)(len >> 8);
    KeResetEvent(&g_ctl.done);
    __lwsync();
    usb_request(REQ_CTL);
    /* Always completes: the timer or the removal cancels a stuck transfer. */
    KeWaitForSingleObject(&g_ctl.done, 0, 0, FALSE, NULL);
    return g_ctl.status;
}

int usb_regs(BOOL write, u16 value, u16 index, u16 len, u8 *data)
{
    NTSTATUS s;
    if (!usb_regs_ok()) return -1;
    if (write) memcpy(g_ctl.buf, data, len);
    s = control(write ? 0x40 : 0xC0, 0x05, value, index, len);
    if (!NT_SUCCESS(s) || (!write && g_ctl.x.transferred != len)) {
        g.regs_failed = TRUE;
        if (!g.gone) log_thread("%s %04X/%04X failed: %08X", write ? "write" : "read", value, index, s);
        return -1;
    }
    if (!write) memcpy(data, g_ctl.buf, len);
    return 0;
}

BOOL usb_regs_ok(void)    { return g.present && !g.gone && !g.regs_failed; }
void usb_regs_clear(void) { g.regs_failed = FALSE; }

/* ---- receive ---- */

static void rx_complete(USBD_TRANSFER *x, NTSTATUS status);

static void rx_submit(RX *r)
{
    memset(&r->x, 0, sizeof r->x);
    r->x.complete = rx_complete;
    r->x.endpoint = g.ep_in;
    r->x.buffer = r->buf;
    r->x.length = BUF_SIZE;
    r->busy = TRUE;
    UsbdQueueAsyncTransfer(g.dev, &r->x);
}

static void rx_complete(USBD_TRANSFER *x, NTSTATUS status)
{
    RX *r = (RX *)x;
    unsigned pos = 0, len;
    const u8 *frame;
    u32 t = (u32)__mftb();

    r->busy = FALSE;
    if (g.gone) return;
    if (!NT_SUCCESS(status)) {
        /* The kernel halts the endpoint after an error, so nothing more can be queued
         * until the worker has reset it. */
        if (g.rx_on) { g.rx_on = FALSE; g.io_failed = TRUE; g_nerr++; }
        return;
    }
    while (frame_rx_next(r->buf, x->transferred, &pos, &frame, &len)) {
        g_nrx++;
        nic_receive(frame, len);
    }
    if (g.rx_on) rx_submit(r);
    t = (u32)__mftb() - t;
    g_perf.rx_transfers++;
    g_perf.rx_ticks += t;
    if (t > g_perf.rx_longest) g_perf.rx_longest = t;
}

/* ---- transmit ---- */

void usb_send(const u8 *frame, u32 len)
{
    BOOL ok = FALSE, kick;
    ULONG irql = KfAcquireSpinLock(&g_txlock);
    if (g.present && !g.gone && g.tx_on && g_fill - g_done < NTX) {
        TX *t = &g_tx[g_fill % NTX];
        ok = frame_tx_add(t->buf, BUF_SIZE, &t->used, frame, len);
        if (!ok && t->used && len <= FRAME_MAX) {       /* full: move to the next buffer */
            g_fill++;
            if (g_fill - g_done < NTX) {
                t = &g_tx[g_fill % NTX];
                ok = frame_tx_add(t->buf, BUF_SIZE, &t->used, frame, len);
            }
        }
    }
    if (ok) g_ntx++; else g_ndrop++;
    /* Otherwise the next completion sends it. */
    kick = g_sent != g_fill || g_sent - g_done < g_partial;
    KfReleaseSpinLock(&g_txlock, irql);
    if (kick) usb_request(REQ_TX);
}

static void tx_run(void);

static void tx_complete(USBD_TRANSFER *x, NTSTATUS status)
{
    TX *t = (TX *)x;
    ULONG irql = KfAcquireSpinLock(&g_txlock);
    if (!NT_SUCCESS(status) && g.tx_on) { g.tx_on = FALSE; g.io_failed = TRUE; g_nerr++; }
    t->used = 0;
    g_done++;                   /* one endpoint finishes transfers in order */
#ifdef BENCH
    out_finished(x->length);
#endif
    KfReleaseSpinLock(&g_txlock, irql);
    tx_run();
}

/* Sends full buffers at once, a part-filled one only when little is in flight. */
static void tx_run(void)
{
    for (;;) {
        TX *t = NULL;
        ULONG irql = KfAcquireSpinLock(&g_txlock);
        if (!g.gone && g.tx_on) {
            if (g_sent == g_fill && g_sent - g_done < g_partial && g_tx[g_fill % NTX].used) g_fill++;
            if (g_sent != g_fill) t = &g_tx[g_sent++ % NTX];
        }
        KfReleaseSpinLock(&g_txlock, irql);
        if (!t) return;
        memset(&t->x, 0, sizeof t->x);
        t->x.complete = tx_complete;
        t->x.endpoint = g.ep_out;
        t->x.buffer = t->buf;
        t->x.length = t->used;
        g_perf.tx_transfers++;
#ifdef BENCH
        out_submitted();
#endif
        UsbdQueueAsyncTransfer(g.dev, &t->x);
    }
}

#ifdef BENCH
/* ---- measuring: sends prepared buffers in turn, next to the normal traffic ---- */

static void bench_complete(USBD_TRANSFER *x, NTSTATUS status);

static void bench_submit(int i)
{
    USBD_TRANSFER *x = &g_bench.x[i];
    memset(x, 0, sizeof *x);
    x->complete = bench_complete;
    x->endpoint = g.ep_out;
    x->buffer = g_bench.buf[i];
    x->length = g_bench.len;
    g_bench.busy[i] = TRUE;
    g_bench.flying++;
    UsbdQueueAsyncTransfer(g.dev, x);
}

static void bench_complete(USBD_TRANSFER *x, NTSTATUS status)
{
    u32 now = (u32)__mftb();
    int i = (int)(x - g_bench.x);
    g_bench.busy[i] = FALSE;
    g_bench.flying--;
    if (!NT_SUCCESS(status)) {
        g_bench.run = FALSE;
        if (g.tx_on && !g.gone) { g.tx_on = FALSE; g.io_failed = TRUE; g_nerr++; }
        return;
    }
    if (!g_bench.run) return;
    if (!g_bench.done++) g_bench.first = now;
    else g_bench.bytes += g_bench.len;
    g_bench.last = now;
    if (g.tx_on && !g.gone) bench_submit(i);
}

static void bench_dpc(void)             /* at the start and the end of a test */
{
    int i;
    if (g_bench.set_park) g_bench.park = bench_park(g_bench.controller, g_bench.park);  /* swaps */
    if (!g_bench.run || !g.present || g.gone || !g.tx_on || g_bench.flying) return;
    for (i = 0; i < g_bench.depth; i++) bench_submit(i);
}

u32  usb_controller(void)       { return ((const u8 *)g.dev)[8] & 3; }
BOOL usb_tx_room(void)          { return g_fill - g_done < NTX - 1; }
BOOL usb_bench_idle(void)       { return !g_bench.flying; }
u8  *usb_bench_buffer(int i)    { return g_bench.buf[i]; }

void usb_bench_start(int depth, u32 len, BOOL set_park, u32 park)
{
    g_bench.depth = depth;
    g_bench.len = len;
    g_bench.done = g_bench.bytes = g_bench.first = g_bench.last = 0;
    g_bench.controller = usb_controller();
    g_bench.set_park = set_park;
    g_bench.park = park;
    g_bench.run = TRUE;
    __lwsync();
    usb_request(REQ_BENCH);
}

void usb_bench_stop(BENCH_RESULT *r)
{
    int i = 0;
    g_bench.run = FALSE;
    usb_request(REQ_BENCH);
    do Sleep(2); while (g_bench.flying && ++i < 500);
    r->bytes = g_bench.bytes;
    r->ticks = g_bench.last - g_bench.first;
    r->transfers = g_bench.done;
}

void usb_log_tx(BOOL show)
{
    static u32 last;
    u32 now = (u32)__mftb(), all = now - last;
    if (show && g_out.busy)
        log_thread("  out: busy %u%%, %u Mbit/s while busy, %u with 2 or more waiting; left waiting 0/1/2/3+: %u/%u/%u/%u",
                   g_out.busy / (all / 100 + 1), (u32)((ULONGLONG)g_out.bytes * 400 / g_out.busy),
                   g_out.steady ? (u32)((ULONGLONG)g_out.steady_bytes * 400 / g_out.steady) : 0,
                   g_out.left[0], g_out.left[1], g_out.left[2], g_out.left[3]);
    /* The rest belongs to the DPC. Losing an update now and then is fine. */
    g_out.busy = g_out.bytes = g_out.steady = g_out.steady_bytes = 0;
    memset(g_out.left, 0, sizeof g_out.left);
    last = now;
}
#endif

/* ---- starting and stopping packet transfers ---- */

/* Cancelled transfers finish in the reverse of the order they were cancelled in, and
 * tx_complete() counts on oldest first, so cancel the newest first. */
static void tx_cancel(void)
{
    u32 i, first = g_done;
    g.tx_on = FALSE;
    for (i = g_sent; i != first; ) UsbdCancelAsyncTransfer(&g_tx[--i % NTX].x);
#ifdef BENCH
    for (i = 0; i < BENCH_BUFFERS; i++) if (g_bench.busy[i]) UsbdCancelAsyncTransfer(&g_bench.x[i]);
#endif
}

static void rx_cancel(void)
{
    int i;
    g.rx_on = FALSE;
    for (i = NRX; i-- > 0; ) if (g_rx[i].busy) UsbdCancelAsyncTransfer(&g_rx[i].x);
}

static void io_start(void)
{
    ULONG irql;
    int i;
    if (g.tx_on || g.rx_on) return;
    if (g.io_dirty) {
        UsbdResetEndpoint(g.dev, g.ep_in, TRUE);
        UsbdResetEndpoint(g.dev, g.ep_out, TRUE);
        g.io_dirty = FALSE;
    }
    irql = KfAcquireSpinLock(&g_txlock);
    for (i = 0; i < NTX; i++) g_tx[i].used = 0;
    g_fill = g_sent = g_done = 0;
    g.tx_on = TRUE;
    KfReleaseSpinLock(&g_txlock, irql);
    g.rx_on = TRUE;
    for (i = 0; i < NRX; i++) rx_submit(&g_rx[i]);
}

static BOOL tx_idle(void)
{
#ifdef BENCH
    if (g_bench.flying) return FALSE;
#endif
    return !g.tx_on && g_sent == g_done;
}
static BOOL rx_idle(void)
{
    int i;
    for (i = 0; i < NRX; i++) if (g_rx[i].busy) return FALSE;
    return !g.rx_on;
}

static void stop(LONG request, BOOL (*idle)(void), const char *what)
{
    int i;
    if (!g.present || g.gone) return;
    usb_request(request);
    for (i = 0; i < 1000 && !g.gone; i++) {
        Sleep(1);
        if (idle()) break;
    }
    g.io_dirty = TRUE;
    if (i == 1000) log_thread("warning: %s did not stop", what);
}

void usb_stop_tx(void) { stop(REQ_STOP_TX, tx_idle, "sending"); }
void usb_stop_rx(void) { stop(REQ_STOP_RX, rx_idle, "receiving"); }

void usb_start_io(void)
{
    if (!g.present || g.gone) return;
    if (!tx_idle() || !rx_idle()) { g.io_failed = TRUE; return; }
    if (g.io_dirty) {           /* CLEAR_FEATURE(ENDPOINT_HALT), also resets the data toggle */
        NTSTATUS a = control(0x02, 1, 0, g.in_addr, 0), b = control(0x02, 1, 0, g.out_addr, 0);
        if (!g.gone && (!NT_SUCCESS(a) || !NT_SUCCESS(b))) log_thread("clear halt: %08X %08X", a, b);
    }
    g.io_failed = FALSE;
    __lwsync();
    usb_request(REQ_START);
}

/* Packets held back at this moment go out with the next completion, as always. */
void usb_set_busy(BOOL busy) { g_partial = busy ? TX_PARTIAL_BUSY : TX_PARTIAL_LIGHT; }

BOOL usb_io_failed(void) { return g.io_failed; }

void usb_tick(void)
{
    static u32 last_done;
    static int stalled;
    if (g.tx_on && g_sent != g_done && g_done == last_done) {
        if (++stalled >= TX_STALL_TICKS) {
            log_thread("sending stalled");
            g.io_failed = TRUE;
            stalled = 0;
        }
    } else stalled = 0;
    last_done = g_done;
}

/* ---- arrival and removal ---- */

static BOOL match(const BYTE *iface, const BYTE *dev)
{
    return iface && dev && le16(dev + 8) == 0x0BDA && le16(dev + 10) == 0x8153 && iface[5] == 0xFF;
}

static void open_device(USBD_DEVICE *dev, const ENDPOINTS *e)
{
    memset(&g, 0, sizeof g);
    g.occupied = TRUE;
    g.dev = dev;
    g.in_addr = e->in;
    g.out_addr = e->out;
    if (!NT_SUCCESS(UsbdOpenDefaultEndpoint(dev, &g.ep0)) ||
        !NT_SUCCESS(UsbdOpenEndpoint(dev, USB_EP_BULK, e->in, e->in_max, 0, &g.ep_in)) ||
        !NT_SUCCESS(UsbdOpenEndpoint(dev, USB_EP_BULK, e->out, e->out_max, 0, &g.ep_out))) {
        log_dpc("could not open the adapter's endpoints");
        return;                 /* remove() closes whatever was opened */
    }
    log_dpc("adapter connected (in %02X/%u, out %02X/%u)", e->in, e->in_max, e->out, e->out_max);
    __lwsync();
    g.present = TRUE;
    usb_wake();
}

static void add(USBD_DEVICE *dev)
{
    const u8 *in = UsbdGetEndpointDescriptor(dev, 0, USB_EP_BULK, TRUE);
    const u8 *out = UsbdGetEndpointDescriptor(dev, 0, USB_EP_BULK, FALSE);
    DWORD speed = UsbdGetDeviceSpeed(dev);
    ENDPOINTS e;

    if ((g.occupied && !g.gone) || g_next.dev || !in || !out || speed != USB_SPEED_HIGH) {
        log_dpc("adapter ignored: %s", !in || !out ? "endpoints missing" :
                speed != USB_SPEED_HIGH ? "not connected at high speed" : "another one is in use");
        /* At USB 1.1 speed the kernel needs one descriptor per 64 bytes, and transfers of
         * our size would use up its fixed supply. */
        if (speed != USB_SPEED_HIGH) g_slow = 1;
        else if (in && out) g_refused = 1;
        UsbdAddDeviceComplete(dev, STATUS_UNSUCCESSFUL_);
        return;
    }
    e.in = in[2];   e.in_max = le16(in + 4) & 0x7FF;
    e.out = out[2]; e.out_max = le16(out + 4) & 0x7FF;
    UsbdAddDeviceComplete(dev, 0);
    if (g.occupied) {           /* replugged quickly: wait for adopt() */
        g_next.ep = e;
        g_next.dev = dev;
    } else open_device(dev, &e);
}

/* Forgets the closed device and takes over one that arrived meanwhile. In the DPC, so
 * that it cannot overlap add() or remove(). */
static void adopt(void)
{
    USBD_DEVICE *dev;
    int i;
    if (g.closed) {
        g.present = FALSE;      /* before gone, so the old device never looks usable */
        __lwsync();
        for (i = 0; i < NTX; i++) g_tx[i].used = 0;
        for (i = 0; i < NRX; i++) g_rx[i].busy = FALSE;
        g_fill = g_sent = g_done = 0;
        memset(&g, 0, sizeof g);
    }
    dev = g_next.dev;
    if (!dev || g.occupied) return;
    g_next.dev = NULL;
    open_device(dev, &g_next.ep);
}

/* Closes one endpoint after another. Closing cancels its transfers first. */
static void close_next(USBD_TRANSFER *x, NTSTATUS status)
{
    USBD_DEVICE *dev = g.dev;
    void **ep = g.ep_in ? &g.ep_in : g.ep_out ? &g.ep_out : NULL;
    (void)x; (void)status;

    if (ep || g.ep0) {
        memset(&g.close, 0, sizeof g.close);
        g.close.complete = close_next;
        g.close.endpoint = ep ? *ep : g.ep0;
        if (ep) { *ep = NULL; UsbdQueueCloseEndpoint(dev, &g.close); }
        else    { g.ep0 = NULL; UsbdQueueCloseDefaultEndpoint(dev, &g.close); }
        return;
    }
    log_dpc("adapter disconnected");
    UsbdRemoveDeviceComplete(dev);
    __lwsync();
    g.closed = TRUE;
    usb_wake();
}

static void remove(USBD_DEVICE *dev)
{
    if (dev == g_next.dev) {    /* never opened */
        g_next.dev = NULL;
        UsbdRemoveDeviceComplete(dev);
        return;
    }
    g.gone = TRUE;
    __lwsync();
    nic_unregister();
    close_next(NULL, 0);
}

BOOL usb_too_slow(void) { return InterlockedExchange(&g_slow, 0) != 0; }
BOOL usb_refused(void)  { return InterlockedExchange(&g_refused, 0) != 0; }
BOOL usb_present(void) { return g.present; }
BOOL usb_gone(void)    { return g.gone; }
BOOL usb_closed(void)  { return g.closed; }

void usb_accept_next(void) { usb_request(REQ_ADOPT); }

void usb_perf(USB_PERF *p)
{
    *p = g_perf;
    memset(&g_perf, 0, sizeof g_perf);          /* losing an update now and then is fine */
}

void usb_counters(u32 *rx, u32 *tx, u32 *errors, u32 *drops)
{
    *rx = g_nrx; *tx = g_ntx; *errors = g_nerr; *drops = g_ndrop;
}

static void dpc(KDPC *d, void *context, void *a, void *b)
{
    LONG req = InterlockedExchange(&g_req, 0);
    __lwsync();     /* see everything written before the request */
    (void)d; (void)context; (void)a; (void)b;
    if (req & REQ_CTL) ctl_submit();            /* must answer even when unplugged */
    if (req & REQ_ADOPT) adopt();
#ifdef BENCH
    if (req & REQ_BENCH) bench_dpc();           /* also unplugged: puts the park setting back */
#endif
    if (!g.present || g.gone) return;
    if (req & REQ_RESET) {      /* leads to remove(), then add() again */
        UsbdResetDevice(g.dev);
        return;
    }
    if (req & REQ_UNREGISTER) nic_unregister();
    if (req & REQ_REGISTER) nic_register();
    if (req & REQ_LINK) nic_announce();
    if (req & REQ_STOP_TX) tx_cancel();
    if (req & REQ_STOP_RX) rx_cancel();
    if (req & REQ_START) io_start();
    if (req & REQ_TX) tx_run();
}

BOOL usb_init(void)
{
    /* 2 = system memory, 4 = PAGE_READWRITE */
    u8 *p = (u8 *)MmAllocatePhysicalMemoryEx(2, (NRX + NTX + NBENCH) * BUF_SIZE + 4096, 4, 0, 0xFFFFFFFF, 4096);
    int i;
    if (!p) return FALSE;
    for (i = 0; i < NRX; i++, p += BUF_SIZE) g_rx[i].buf = p;
    for (i = 0; i < NTX; i++, p += BUF_SIZE) g_tx[i].buf = p;
#ifdef BENCH
    for (i = 0; i < NBENCH; i++, p += BUF_SIZE) g_bench.buf[i] = p;
#endif
    g_ctl.buf = p;
    g_ctl.done.waiters.Flink = g_ctl.done.waiters.Blink = &g_ctl.done.waiters;
    KeInitializeDpc(&g_dpc, (void *)dpc, NULL);
    g_dpc.target = KDPC_USB_THREAD;

    g_driver.flags = 0x20000;                   /* what the kernel's own simple drivers use */
    g_driver.add = add;
    g_driver.remove = remove;
    g_driver.match = match;
    return NT_SUCCESS(UsbdRegisterDriverObject(&g_driver));
}
