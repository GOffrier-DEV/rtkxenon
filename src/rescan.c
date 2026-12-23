/* SPDX-License-Identifier: GPL-2.0-only */
/* The kernel offers a device to drivers only when it is connected. One that was plugged in
 * before our driver registered was turned down by all others and left idle.
 *
 * UsbdTitleDriverResetAllUnrecognizedPorts() would also handle that, but it goes through
 * every device, including storage and controllers. This only touches unclaimed ones. */
#include "xusbd.h"
#include "kdpc.h"
#include "log.h"
#include "rescan.h"

#define CONTROLLERS 4
#define MAX_DEPTH   5

USBD_DEVICE *UsbdGetRootHubDeviceNode(DWORD controller);
USBD_DEVICE *UsbdGetPortDeviceNode(USBD_DEVICE *hub, DWORD port);
DWORD        UsbdGetDeviceTopology(USBD_DEVICE *dev, USBD_DEVICE **parent);     /* returns the port */
void         UsbdResetDevice(USBD_DEVICE *dev);

/* Kernel device node: 04 driver, 08 bits 2-4 port and 5-6 speed, 0B bits 0-2 state */
#define STATE_DEVICE    2       /* offered as a whole */
#define STATE_COMPOSITE 3       /* its children are interfaces, not devices */
#define STATE_INTERFACE 4       /* one interface, shares the device's node */

static KDPC g_dpc;

static void visit(USBD_DEVICE *hub, int depth)
{
    DWORD port;
    for (port = 0; port < 8; port++) {
        USBD_DEVICE *dev = UsbdGetPortDeviceNode(hub, port), *parent = NULL;
        const BYTE *b = (const BYTE *)dev;
        DWORD state;
        if (!dev) continue;
        /* Only trust the layout if it agrees with what the kernel itself reports. */
        if (UsbdGetDeviceTopology(dev, &parent) != port || parent != hub ||
            (DWORD)(b[8] >> 2 & 7) != port || (DWORD)(b[8] >> 5 & 3) != UsbdGetDeviceSpeed(dev)) {
            log_dpc("rescan: unexpected device layout, stopping");
            return;
        }
        state = b[11] & 7;
        if (state != STATE_COMPOSITE && depth < MAX_DEPTH) visit(dev, depth + 1);
        if ((state == STATE_DEVICE || state == STATE_INTERFACE) && *(void *const *)(b + 4) == NULL &&
            UsbdGetDeviceSpeed(dev) == USB_SPEED_HIGH) {
            log_dpc("rescan: reconnecting an unclaimed device (port %u, depth %d)", port, depth);
            UsbdResetDevice(dev);
        }
    }
}

static void rescan(KDPC *d, void *context, void *a, void *b)
{
    DWORD c;
    (void)d; (void)context; (void)a; (void)b;
    for (c = 0; c < CONTROLLERS; c++) {
        USBD_DEVICE *root = UsbdGetRootHubDeviceNode(c);
        if (root) visit(root, 0);
    }
}

void rescan_unclaimed(void)
{
    KeInitializeDpc(&g_dpc, (void *)rescan, NULL);
    g_dpc.target = KDPC_USB_THREAD;
    KeInsertQueueDpc(&g_dpc, NULL, NULL);
}
