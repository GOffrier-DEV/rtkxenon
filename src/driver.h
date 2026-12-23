/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef DRIVER_H
#define DRIVER_H
#include "xusbd.h"
#include "log.h"

typedef unsigned char  u8;
typedef unsigned short u16;
typedef unsigned long  u32;

/* Kernel */
ULONG KfAcquireSpinLock(DWORD *lock);
void  KfReleaseSpinLock(DWORD *lock, ULONG irql);

/* usb.c. "worker" functions block and may only be called from the worker thread. */
#define REQ_CTL      0x01
#define REQ_REGISTER 0x02
#define REQ_LINK     0x04
#define REQ_START    0x08
#define REQ_TX       0x10
#define REQ_STOP_TX  0x20
#define REQ_STOP_RX  0x40
#define REQ_ADOPT    0x80
#define REQ_UNREGISTER 0x100
#define REQ_BENCH    0x400
#define REQ_RESET    0x200              /* as if unplugged and plugged in again */

BOOL usb_init(void);                    /* worker, once */
void usb_wait(DWORD ms);                /* worker: until usb_wake() or the time is over */
void usb_wake(void);                    /* any thread or DPC */
BOOL usb_present(void);
BOOL usb_too_slow(void);                /* worker: TRUE once after refusing a USB 1.1 connection */
BOOL usb_refused(void);                 /* worker: TRUE once after refusing a second adapter */
BOOL usb_gone(void);                    /* unplugged, cleaning up */
BOOL usb_closed(void);                  /* unplugged, all transfers finished */
void usb_accept_next(void);             /* worker, once closed and released by the network side */
/* Register access, worker; 0 = ok. After one failure every access is refused until
 * usb_regs_clear(), so a bad read is never modified and written back. */
int  usb_regs(BOOL write, u16 value, u16 index, u16 len, u8 *data);
BOOL usb_regs_ok(void);                 /* FALSE also when unplugged */
void usb_regs_clear(void);
void usb_request(LONG bits);
/* Packet transfers, worker. Both must be stopped before starting again. */
void usb_start_io(void);
void usb_stop_tx(void);
void usb_stop_rx(void);
BOOL usb_io_failed(void);               /* needs stopping and starting again */
void usb_tick(void);                    /* about twice a second */
void usb_set_busy(BOOL busy);            /* TRUE: fill transfers, FALSE: send at once */
void usb_send(const u8 *frame, u32 len);        /* any thread; copies, drops when full */
typedef struct {                        /* since the last call */
    u32 rx_transfers, rx_ticks, rx_longest, tx_transfers;       /* 50 ticks = 1 us */
} USB_PERF;
void usb_perf(USB_PERF *p);
void usb_counters(u32 *rx, u32 *tx, u32 *errors, u32 *drops);

#ifdef BENCH    /* development build only, see bench.c. All worker, except bench_park(). */
#define BENCH_BUFFERS 8
typedef struct { u32 bytes, ticks, transfers; } BENCH_RESULT;   /* bytes and ticks without the first */
void bench_run(const u8 mac[6]);
u32  bench_park(u32 controller, u32 setting);                   /* USB DPC */
u32  usb_controller(void);
BOOL usb_tx_room(void);
BOOL usb_bench_idle(void);
u8  *usb_bench_buffer(int i);
void usb_bench_start(int depth, u32 len, BOOL set_park, u32 park);
void usb_bench_stop(BENCH_RESULT *r);
void usb_log_tx(BOOL show);     /* how busy the way out was since the last call */
#endif

/* chip.c: worker only */
int  chip_version(void);                /* 3 to 6, or 0 if unsupported or unreadable */
BOOL chip_read_mac(u8 mac[6]);
void chip_start(BOOL keep_link);        /* TRUE: do not negotiate again if the link is good */
void chip_setup_phy(void);              /* catches up on that; drops the link, once per start */
void chip_set_mac(const u8 mac[6]);
u16  chip_link(void);                   /* PHY status bits, 0 if unreadable */
void chip_enable(void);                 /* on link up */
void chip_set_busy(BOOL busy);          /* TRUE: group received packets, FALSE: low delay */
void chip_disable(void);                /* on link down; also stops packet transfers */

/* nic.c */
void nic_reset(const u8 mac[6]);        /* worker, before registering */
void nic_register(void);                /* USB DPC */
void nic_unregister(void);              /* USB DPC */
BOOL nic_released(void);                /* the kernel holds no reference any more */
void nic_set_link(u16 phy);             /* worker */
BOOL nic_link_up(void);
BOOL nic_attached(void);                /* the kernel uses us, and has set its MAC address */
void nic_announce(void);                /* USB DPC: tell the kernel to re-read the link */
BOOL nic_need_announce(void);           /* worker */
BOOL nic_take_mac(u8 mac[6]);           /* worker: current MAC; TRUE if it was changed */

void nic_receive(const u8 *frame, u32 len);     /* USB DPC */
#endif
