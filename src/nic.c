/* SPDX-License-Identifier: GPL-2.0-only */
/* Network side: presents the adapter to the kernel in the slot made for USB
 * wireless adapters. See docs/kernel-interfaces.md. */
#include "driver.h"
#include "r8152_regs.h"
#include <string.h>

#define NIC_USB         2
#define LINK_UP         0x00001
#define LINK_100        0x00002
#define LINK_10         0x00004
#define LINK_FULL       0x00008
#define LINK_HALF       0x00010
#define LINK_KNOWN      0x10000
#define NOT_SUPPORTED_  ((NTSTATUS)0xC00000BB)
#define OPT_STATUS      11001       /* Wi-Fi connection status */
#define OPT_RESET       11007
#define MAX_MCAST       12

typedef struct {
    DWORD reserved[2];
    void *context;                                                      /* 08 */
    void (*received)(void *ctx, const u8 *frame, DWORD len, DWORD nic, DWORD type);
    void (*sent)(void *ctx, void *packet);                              /* 10 */
    void (*link_changed)(void *ctx);                                    /* 14 */
    DWORD reserved2;
} ATTACH_INFO;
C_ASSERT(sizeof(ATTACH_INFO) == 28);

typedef struct { DWORD reserved[2]; ATTACH_INFO *info; } NIC_USER;

/* Start of the kernel's structure; error counters follow. */
typedef struct {
    ULONGLONG tx_bytes, rx_bytes[5];    /* 00, 08 */
    DWORD tx_frames, rx_frames[5];      /* 30, 34 */
} NIC_STATS;
C_ASSERT(sizeof(NIC_STATS) == 0x48);

struct NIC_DEVICE;
typedef struct {
    void     (*set_mac)(const u8 *mac);
    void     (*attach)(struct NIC_DEVICE *, const ATTACH_INFO *);
    void     (*detach)(struct NIC_DEVICE *);
    void     (*flush)(NIC_USER *);
    void     (*send)(NIC_USER *, DWORD flag, const u8 *frame, DWORD len, void *packet);
    NTSTATUS (*set_multicast)(const u8 *list, DWORD bytes);
    NTSTATUS (*get_option)(NIC_USER *, DWORD id, void *buf, DWORD *size, DWORD *unhandled);
    NTSTATUS (*set_option)(NIC_USER *, DWORD id, void *buf, DWORD size, DWORD *unhandled);
    DWORD    (*get_link)(void);
    void     (*add_stats)(NIC_STATS *);
    DWORD    (*exclusive)(void);
    void     (*unused)(void);
    void     (*prepare_shutdown)(void);
    void     (*finalize)(struct NIC_DEVICE *);
} SERVICES;
C_ASSERT(sizeof(SERVICES) == 14 * 4);

typedef struct NIC_DEVICE {
    LIST_ENTRY link;            /* 00 kernel, must start as zero */
    DWORD rank;                 /* 08 */
    const SERVICES *services;   /* 0C */
} NIC_DEVICE;

NTSTATUS NicRegisterDevice(DWORD nic, NIC_DEVICE *dev);
void     NicUnregisterDevice(DWORD nic, NIC_DEVICE *dev);

static NIC_DEVICE    g_dev;
static DWORD         g_lock;            /* guards everything down to g_mcast */
static ATTACH_INFO   g_info;
static u8            g_mac[6];
static BOOL          g_mac_changed;
static int           g_nmcast;
static u8            g_mcast[MAX_MCAST][6];
static struct {             /* totals, by received frame type */
    ULONGLONG tx_bytes, rx_bytes[5];
    DWORD tx_frames, rx_frames[5];
} g_stats;                  /* guarded by g_lock */
static volatile BOOL g_registered, g_released = TRUE;
static volatile DWORD g_link = LINK_KNOWN;
static const u8 *volatile g_kernel_mac;
static volatile LONG g_announce;        /* ticks left to repeat the link report */

static void svc_set_mac(const u8 *mac)
{
    ULONG irql;
    if ((mac[0] & 1) || !(mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5])) return;
    irql = KfAcquireSpinLock(&g_lock);
    if (memcmp(g_mac, mac, 6) != 0) {
        memcpy(g_mac, mac, 6);
        g_mac_changed = TRUE;
        usb_wake();
    }
    KfReleaseSpinLock(&g_lock, irql);
}

static void svc_attach(NIC_DEVICE *dev, const ATTACH_INFO *info)
{
    ULONG irql = KfAcquireSpinLock(&g_lock);
    (void)dev;
    g_info = *info;
    KfReleaseSpinLock(&g_lock, irql);
    /* The kernel ignores link reports until this returns, so repeat it later. */
    g_announce = 3;
    usb_wake();
}

static void svc_detach(NIC_DEVICE *dev)
{
    ULONG irql = KfAcquireSpinLock(&g_lock);
    (void)dev;
    memset(&g_info, 0, sizeof g_info);
    KfReleaseSpinLock(&g_lock, irql);
}

static void svc_flush(NIC_USER *user) { (void)user; }   /* packets are copied, none are held */

static void svc_send(NIC_USER *user, DWORD flag, const u8 *frame, DWORD len, void *packet)
{
    ATTACH_INFO info;
    ULONG irql;
    (void)flag;
    usb_send(frame, len);
    irql = KfAcquireSpinLock(&g_lock);
    info = g_info;
    g_stats.tx_frames++;
    g_stats.tx_bytes += len;
    KfReleaseSpinLock(&g_lock, irql);
    user->info->sent(user->info->context, packet);      /* the packet's owner */
    if (info.sent) info.sent(info.context, packet);     /* the kernel's own count */
}

static NTSTATUS svc_set_multicast(const u8 *list, DWORD bytes)
{
    int n = (int)(bytes / 6);
    ULONG irql;
    g_kernel_mac = list - 6;    /* the kernel keeps its MAC address just before this list */
    if (n > MAX_MCAST) n = MAX_MCAST;
    irql = KfAcquireSpinLock(&g_lock);
    memcpy(g_mcast, list, n * 6);
    g_nmcast = n;
    KfReleaseSpinLock(&g_lock, irql);
    return 0;
}

static NTSTATUS svc_get_option(NIC_USER *user, DWORD id, void *buf, DWORD *size, DWORD *unhandled)
{
    (void)user;
    if (id == OPT_STATUS) {     /* same answer as the kernel gives with no Wi-Fi adapter */
        if (*size >= 4) *(DWORD *)buf = 0;
        *size = 4;
        *unhandled = 0;
        return 0;
    }
    *unhandled = 1;             /* the rest are Wi-Fi settings */
    return NOT_SUPPORTED_;
}

static NTSTATUS svc_set_option(NIC_USER *user, DWORD id, void *buf, DWORD size, DWORD *unhandled)
{
    (void)user; (void)buf; (void)size;
    *unhandled = id != OPT_RESET;
    return id == OPT_RESET ? 0 : NOT_SUPPORTED_;
}

static DWORD svc_get_link(void)       { return g_link; }
static void svc_add_stats(NIC_STATS *s)
{
    int i;
    ULONG irql = KfAcquireSpinLock(&g_lock);
    s->tx_bytes += g_stats.tx_bytes;
    s->tx_frames += g_stats.tx_frames;
    for (i = 0; i < 5; i++) {
        s->rx_bytes[i] += g_stats.rx_bytes[i];
        s->rx_frames[i] += g_stats.rx_frames[i];
    }
    KfReleaseSpinLock(&g_lock, irql);
}
static DWORD svc_exclusive(void)      { return 0; }
static void  svc_nop(void)            { }
static void  svc_finalize(NIC_DEVICE *dev) { (void)dev; g_released = TRUE; }

static const SERVICES g_services = {
    svc_set_mac, svc_attach, svc_detach, svc_flush, svc_send, svc_set_multicast,
    svc_get_option, svc_set_option, svc_get_link, svc_add_stats, svc_exclusive,
    svc_nop, svc_nop, svc_finalize
};

void nic_reset(const u8 mac[6])
{
    memset(&g_dev, 0, sizeof g_dev);
    g_dev.rank = 2;             /* highest priority: replaces a Wi-Fi adapter */
    g_dev.services = &g_services;
    memcpy(g_mac, mac, 6);
    g_mac_changed = TRUE;
    g_nmcast = 0;
    g_link = 0;                 /* not known yet */
}

void nic_register(void)
{
    NTSTATUS s;
    if (g_registered) return;
    g_released = FALSE;
    g_registered = TRUE;
    s = NicRegisterDevice(NIC_USB, &g_dev);
    log_dpc("network device registered: %08X", s);
    if (!NT_SUCCESS(s)) { g_registered = FALSE; g_released = TRUE; }
    else nic_announce();
}

void nic_unregister(void)
{
    g_link = LINK_KNOWN;
    if (!g_registered) return;
    g_registered = FALSE;
    nic_announce();
    NicUnregisterDevice(NIC_USB, &g_dev);
}

BOOL nic_released(void) { return g_released; }
BOOL nic_attached(void) { return g_info.received != NULL; }
BOOL nic_link_up(void)  { return (g_link & LINK_UP) != 0; }

void nic_set_link(u16 phy)
{
    DWORD v = LINK_KNOWN;
    if (phy & LINK_STATUS)      /* the kernel has no value for gigabit */
        v |= LINK_UP | ((phy & _10bps) ? LINK_10 : LINK_100) | ((phy & FULL_DUP) ? LINK_FULL : LINK_HALF);
    if (v == g_link) return;
    g_link = v;
    g_announce = 2;
    usb_request(REQ_LINK);
}

void nic_announce(void)
{
    ATTACH_INFO info;
    ULONG irql = KfAcquireSpinLock(&g_lock);
    info = g_info;
    KfReleaseSpinLock(&g_lock, irql);
    if (info.link_changed) info.link_changed(info.context);
    /* A MAC address set while the kernel was attaching us never reached us. */
    if (g_kernel_mac) svc_set_mac(g_kernel_mac);
}

BOOL nic_need_announce(void)
{
    if (g_announce <= 0) return FALSE;
    InterlockedDecrement(&g_announce);
    return TRUE;
}

BOOL nic_take_mac(u8 mac[6])
{
    BOOL changed;
    ULONG irql = KfAcquireSpinLock(&g_lock);
    changed = g_mac_changed;
    g_mac_changed = FALSE;
    memcpy(mac, g_mac, 6);
    KfReleaseSpinLock(&g_lock, irql);
    return changed;
}

void nic_receive(const u8 *f, u32 len)
{
    static const u8 broadcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    static const u8 snap[6] = { 0xAA, 0xAA, 3, 0, 0, 0 };
    ATTACH_INFO info;
    DWORD type = 0;             /* 1 ours, 3 multicast, 4 broadcast */
    ULONG irql;

    /* 802.3 with a SNAP header: turn it into a plain Ethernet frame, as the kernel's
     * own drivers do. */
    if (len >= 22 && (f[12] << 8 | f[13]) <= 1500 && !memcmp(f + 14, snap, 6)) {
        memmove((u8 *)f + 8, f, 12);
        f += 8;
        len -= 8;
    }
    irql = KfAcquireSpinLock(&g_lock);
    info = g_info;
    if (!memcmp(f, broadcast, 6)) type = 4;
    else if (!(f[0] & 1)) type = memcmp(f, g_mac, 6) ? 0 : 1;
    else {
        int i;
        for (i = 0; i < g_nmcast; i++) if (!memcmp(f, g_mcast[i], 6)) { type = 3; break; }
    }
    g_stats.rx_frames[type]++;
    g_stats.rx_bytes[type] += len;
    KfReleaseSpinLock(&g_lock, irql);
    if (type && info.received) info.received(info.context, f, len, NIC_USB, type);
}
