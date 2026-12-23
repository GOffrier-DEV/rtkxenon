/* SPDX-License-Identifier: GPL-2.0-only */
/* rtkxenon probe: finds an RTL8153 through the stock kernel's USB stack and
 * reads its version and MAC address. It only issues register reads. */
#include "xusbd.h"
#include "log.h"
#include <stdio.h>
#include <string.h>

void *ExAllocatePoolTypeWithTag(DWORD size, DWORD tag, DWORD type);
void  ExFreePool(void *p);
DWORD ExCreateThread(HANDLE *h, DWORD stack, DWORD *id, void *startup,
                     LPTHREAD_START_ROUTINE fn, void *arg, DWORD flags);
void  XapiThreadStartup(void (*fn)(void *), void *arg);
LONG  XexGetModuleHandle(const char *name, HANDLE *h);
LONG  XexGetProcedureAddress(HANDLE h, DWORD ordinal, void *out);
typedef struct { WORD major, minor, build, qfe; } KRNL_VERSION;
__declspec(dllimport) KRNL_VERSION XboxKrnlVersion;  /* a variable, not a function */

#define POOL_TAG        'rtkx'
#define REG_READ        0x05        /* vendor request */
#define MCU_PLA         0x0100      /* wIndex: Ethernet-side registers */
#define PLA_BACKUP      0xD000      /* factory MAC address */
#define PLA_TCR0        0xE610      /* chip version in the top half */
#define PLA_PHYSTATUS   0xE908
#define XFER_TIMEOUT_MS 1000

typedef struct {
    USBD_TRANSFER xfer;
    USBD_TRANSFER close;
    USBD_TIMER    timer;
    USBD_DEVICE  *dev;
    void         *ep0;
    int           step;
    BOOL          removing;
    __declspec(align(32)) BYTE buf[32];
} PROBE;

static const struct { WORD reg, len; } g_steps[] = {
    { PLA_TCR0, 4 }, { PLA_BACKUP, 8 }, { PLA_PHYSTATUS, 4 },
};
#define STEPS ((int)(sizeof g_steps / sizeof g_steps[0]))

static PROBE *g_probe;              /* USB DPC only */
static volatile LONG g_found;       /* DPC to worker: 1 = MAC is ready */
static BYTE g_mac[6];
static USBD_DRIVER g_driver;

static WORD le16(const BYTE *p) { return (WORD)(p[0] | p[1] << 8); }

static void start_step(PROBE *p);

static void on_timeout(USBD_TIMER *t)
{
    UsbdCancelAsyncTransfer((USBD_TRANSFER *)t->context);
}

static const char *chip_name(WORD ver)
{
    switch (ver) {
    case 0x5C00: return "RTL8153 (VER_03)";
    case 0x5C10: return "RTL8153 (VER_04)";
    case 0x5C20: return "RTL8153 (VER_05)";
    case 0x5C30: return "RTL8153 (VER_06)";
    case 0x6000: return "RTL8153B (VER_08)";
    case 0x6010: return "RTL8153B (VER_09)";
    }
    return "unknown version";
}

static void on_read(USBD_TRANSFER *x, NTSTATUS status)
{
    PROBE *p = (PROBE *)x;          /* xfer is the first member */
    const BYTE *b = p->buf;
    WORD reg = g_steps[p->step].reg;

    UsbdCancelTimer(&p->timer);
    if (p->removing) return;

    if (!NT_SUCCESS(status) || x->transferred != g_steps[p->step].len) {
        log_dpc("read %04X failed: status %08X, %u bytes", reg, status, x->transferred);
    } else if (reg == PLA_TCR0) {
        WORD ver = (WORD)(le16(b + 2) & 0x7CF0);
        log_dpc("chip version %04X: %s", ver, chip_name(ver));
    } else if (reg == PLA_BACKUP) {
        log_dpc("MAC %02X:%02X:%02X:%02X:%02X:%02X", b[0], b[1], b[2], b[3], b[4], b[5]);
        memcpy(g_mac, b, 6);
        __lwsync();
        g_found = 1;
    } else {
        log_dpc("PHY status %02X (may read 0: the chip is not initialised yet)", b[0]);
    }

    if (++p->step < STEPS) start_step(p);
    else log_dpc("probe finished");
}

static void start_step(PROBE *p)
{
    WORD reg = g_steps[p->step].reg, len = g_steps[p->step].len;
    BYTE *s = p->xfer.setup;

    memset(&p->xfer, 0, sizeof p->xfer);
    p->xfer.complete = on_read;
    p->xfer.endpoint = p->ep0;
    p->xfer.buffer = p->buf;
    p->xfer.length = len;
    s[0] = 0xC0;                    /* vendor, device, IN */
    s[1] = REG_READ;
    s[2] = (BYTE)reg;     s[3] = (BYTE)(reg >> 8);
    s[4] = (BYTE)MCU_PLA; s[5] = (BYTE)(MCU_PLA >> 8);
    s[6] = (BYTE)len;     s[7] = (BYTE)(len >> 8);
    UsbdQueueAsyncTransfer(p->dev, &p->xfer);

    p->timer.context = &p->xfer;
    p->timer.routine = on_timeout;
    UsbdSetTimer(&p->timer, XFER_TIMEOUT_MS);
}

static BOOL rtk_match(const BYTE *iface, const BYTE *dev)
{
    if (iface && dev)
        log_dpc("offered %04X:%04X, interface class %02X/%02X/%02X",
                le16(dev + 8), le16(dev + 10), iface[5], iface[6], iface[7]);
    /* The adapter's first configuration is one vendor-specific interface. */
    return iface && dev && le16(dev + 8) == 0x0BDA && le16(dev + 10) == 0x8153 &&
           iface[5] == 0xFF;
}

static void log_endpoint(USBD_DEVICE *dev, const char *name, DWORD type, BOOL in)
{
    const BYTE *e = UsbdGetEndpointDescriptor(dev, 0, type, in);
    if (e) log_dpc("%s endpoint %02X, max packet %u", name, e[2], le16(e + 4));
    else   log_dpc("%s endpoint missing", name);
}

static void rtk_add(USBD_DEVICE *dev)
{
    const BYTE *d = UsbdGetDeviceDescriptor(dev);
    PROBE *p;

    log_dpc("adapter found: %04X:%04X rev %04X, speed %u (%u = high speed)",
            le16(d + 8), le16(d + 10), le16(d + 12), UsbdGetDeviceSpeed(dev), USB_SPEED_HIGH);
    log_endpoint(dev, "bulk in", USB_EP_BULK, TRUE);
    log_endpoint(dev, "bulk out", USB_EP_BULK, FALSE);
    log_endpoint(dev, "interrupt in", USB_EP_INTR, TRUE);

    if (g_probe) {
        log_dpc("ignored: one adapter at a time");
        UsbdAddDeviceComplete(dev, STATUS_UNSUCCESSFUL_);
        return;
    }
    p = (PROBE *)ExAllocatePoolTypeWithTag(sizeof *p, POOL_TAG, 2);
    if (!p) {
        UsbdAddDeviceComplete(dev, STATUS_NO_RESOURCES_);
        return;
    }
    memset(p, 0, sizeof *p);
    p->dev = dev;
    if (!NT_SUCCESS(UsbdOpenDefaultEndpoint(dev, &p->ep0))) {
        ExFreePool(p);
        UsbdAddDeviceComplete(dev, STATUS_UNSUCCESSFUL_);
        return;
    }
    g_probe = p;
    dev->extension = p;
    UsbdAddDeviceComplete(dev, 0);
    start_step(p);
}

static void on_closed(USBD_TRANSFER *x, NTSTATUS status)
{
    PROBE *p = CONTAINING_RECORD(x, PROBE, close);
    USBD_DEVICE *dev = p->dev;
    (void)status;
    g_probe = NULL;
    ExFreePool(p);
    log_dpc("adapter removed");
    UsbdRemoveDeviceComplete(dev);
}

static void rtk_remove(USBD_DEVICE *dev)
{
    PROBE *p = (PROBE *)dev->extension;
    p->removing = TRUE;
    UsbdCancelTimer(&p->timer);
    p->close.complete = on_closed;
    p->close.endpoint = p->ep0;
    UsbdQueueCloseDefaultEndpoint(dev, &p->close);
}

static void notify(const WCHAR *text)
{
    typedef void (*QUEUE_UI)(DWORD type, DWORD user, ULONGLONG areas, const WCHAR *text, void *ctx);
    HANDLE xam;
    QUEUE_UI fn = NULL;
    if (XexGetModuleHandle("xam.xex", &xam) >= 0 &&
        XexGetProcedureAddress(xam, 656, &fn) >= 0 && fn)   /* XNotifyQueueUI */
        fn(14, 0xFF, 2, text, NULL);
}

static DWORD WINAPI worker(void *arg)
{
    WORD build = XboxKrnlVersion.build;
    (void)arg;
    Sleep(5000);                    /* let the drives mount */
    log_release();
    log_thread("rtkxenon probe, kernel %u", build);
    if (build < 17489 || build > 17559) {
        log_thread("untested kernel, doing nothing");
        return 0;
    }
    g_driver.flags = 0x20000;       /* what the kernel's own simple drivers use */
    g_driver.add = rtk_add;
    g_driver.remove = rtk_remove;
    g_driver.match = rtk_match;
    log_thread("register: %08X. Plug the adapter in now (replug it if it was already in).",
               UsbdRegisterDriverObject(&g_driver));
    for (;;) {
        log_drain();
        if (g_found) {
            WCHAR text[64];
            __lwsync();
            _snwprintf(text, 63, L"RTL8153 found: %02X:%02X:%02X:%02X:%02X:%02X",
                       g_mac[0], g_mac[1], g_mac[2], g_mac[3], g_mac[4], g_mac[5]);
            text[63] = 0;
            g_found = 0;
            notify(text);
        }
        Sleep(100);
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
