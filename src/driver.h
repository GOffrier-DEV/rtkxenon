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
#define REQ_RESET    0x200              /* as if unplugged and plugged in again */

BOOL usb_init(void);                    /* worker, once */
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
void usb_send(const u8 *frame, u32 len);        /* any thread; copies, drops when full */
typedef struct {                        /* since the last call */
    u32 rx_transfers, rx_ticks, rx_longest, tx_transfers;       /* 50 ticks = 1 us */
} USB_PERF;
void usb_perf(USB_PERF *p);
void usb_counters(u32 *rx, u32 *tx, u32 *errors, u32 *drops);

/* chip.c: worker only */
int  chip_version(void);                /* 3 to 6, or 0 if unsupported or unreadable */
BOOL chip_read_mac(u8 mac[6]);
void chip_start(void);
void chip_set_mac(const u8 mac[6]);
u16  chip_link(void);                   /* PHY status bits, 0 if unreadable */
void chip_enable(void);                 /* on link up */
void chip_disable(void);                /* on link down; also stops packet transfers */

/* nic.c */
void nic_reset(const u8 mac[6]);        /* worker, before registering */
void nic_register(void);                /* USB DPC */
void nic_unregister(void);              /* USB DPC */
BOOL nic_released(void);                /* the kernel holds no reference any more */
void nic_set_link(u16 phy);             /* worker */
BOOL nic_link_up(void);
void nic_announce(void);                /* USB DPC: tell the kernel to re-read the link */
BOOL nic_need_announce(void);           /* worker */
BOOL nic_take_mac(u8 mac[6]);           /* worker: current MAC; TRUE if it was changed */

void nic_receive(const u8 *frame, u32 len);     /* USB DPC */
#endif
