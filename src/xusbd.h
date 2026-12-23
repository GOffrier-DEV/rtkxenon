/* SPDX-License-Identifier: GPL-2.0-only */
/* Xbox 360 kernel USB driver interface, as needed by rtkxenon.
 * See docs/kernel-interfaces.md for how it was established.
 * Everything here runs on hardware thread 2 at DISPATCH_LEVEL unless noted. */
#ifndef XUSBD_H
#define XUSBD_H

#include <xtl.h>

#ifndef C_ASSERT
#define C_ASSERT(e) typedef char __C_ASSERT__[(e) ? 1 : -1]
#endif

typedef LONG NTSTATUS;
#define NT_SUCCESS(s)               ((NTSTATUS)(s) >= 0)
#define STATUS_UNSUCCESSFUL_        ((NTSTATUS)0xC0000001)
#define STATUS_NO_RESOURCES_        ((NTSTATUS)0xC000009A)

#define USB_EP_BULK     2
#define USB_EP_INTR     3
#define USB_SPEED_HIGH  2

/* Kernel-owned device node. Only the first word belongs to the driver. */
typedef struct USBD_DEVICE { void *extension; } USBD_DEVICE;

struct USBD_TRANSFER;
typedef void (*USBD_COMPLETE)(struct USBD_TRANSFER *xfer, NTSTATUS status);

typedef struct USBD_TRANSFER {
    DWORD         reserved0;
    USBD_COMPLETE complete;     /* 04 */
    void         *endpoint;     /* 08 */
    DWORD         link;         /* 0C kernel */
    BYTE          flags;        /* 10 */
    BYTE          kernel[3];    /* 11 */
    void         *buffer;       /* 14 */
    DWORD         length;       /* 18 */
    DWORD         transferred;  /* 1C set on completion */
    BYTE          setup[8];     /* 20 control only, USB byte order */
} USBD_TRANSFER;
C_ASSERT(sizeof(USBD_TRANSFER) == 0x28);

struct USBD_TIMER;
typedef void (*USBD_TIMER_ROUTINE)(struct USBD_TIMER *timer);

typedef struct USBD_TIMER {
    void              *context;
    USBD_TIMER_ROUTINE routine;     /* 04 */
    LIST_ENTRY         link;        /* 08 kernel */
    ULONGLONG          due;         /* 10 kernel, 0 = idle */
} USBD_TIMER;
C_ASSERT(sizeof(USBD_TIMER) == 0x18);

/* Descriptors are raw USB data: multi-byte fields are little-endian. */
typedef struct USBD_DRIVER {
    LIST_ENTRY link;                                        /* 00 must be 0 */
    DWORD      flags;                                       /* 08 */
    void     (*add)(USBD_DEVICE *dev);                      /* 0C */
    void     (*remove)(USBD_DEVICE *dev);                   /* 10 */
    BOOL     (*match)(const BYTE *iface, const BYTE *dev);  /* 14 */
    void     (*notify)(USBD_DEVICE *, DWORD, void *);       /* 18 optional */
} USBD_DRIVER;
C_ASSERT(sizeof(USBD_DRIVER) == 0x1C);

/* Register/Unregister may be called from any thread. */
NTSTATUS UsbdRegisterDriverObject(USBD_DRIVER *drv);
void     UsbdAddDeviceComplete(USBD_DEVICE *dev, NTSTATUS status);
void     UsbdRemoveDeviceComplete(USBD_DEVICE *dev);
/* These two are only valid between add() and UsbdAddDeviceComplete(). */
const BYTE *UsbdGetDeviceDescriptor(USBD_DEVICE *dev);
const BYTE *UsbdGetEndpointDescriptor(USBD_DEVICE *dev, DWORD index, DWORD type, BOOL in);
DWORD    UsbdGetDeviceSpeed(USBD_DEVICE *dev);
NTSTATUS UsbdOpenDefaultEndpoint(USBD_DEVICE *dev, void **endpoint);
void     UsbdQueueAsyncTransfer(USBD_DEVICE *dev, USBD_TRANSFER *xfer);
void     UsbdCancelAsyncTransfer(USBD_TRANSFER *xfer);
/* Aborts everything queued on the default endpoint, then completes xfer. */
void     UsbdQueueCloseDefaultEndpoint(USBD_DEVICE *dev, USBD_TRANSFER *xfer);
void     UsbdSetTimer(USBD_TIMER *timer, DWORD ms);
void     UsbdCancelTimer(USBD_TIMER *timer);

#endif
