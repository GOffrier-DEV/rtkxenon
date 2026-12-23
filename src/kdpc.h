/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KDPC_H
#define KDPC_H
#include "xusbd.h"

typedef struct {
    SHORT type; BYTE inserted; BYTE target;
    LIST_ENTRY link; void *routine, *context, *arg1, *arg2;
} KDPC;
C_ASSERT(sizeof(KDPC) == 0x1C);

#define KDPC_USB_THREAD 3       /* hardware thread 2, counted from 1 */

void KeInitializeDpc(KDPC *dpc, void *routine, void *context);
BOOL KeInsertQueueDpc(KDPC *dpc, void *a, void *b);
#endif
