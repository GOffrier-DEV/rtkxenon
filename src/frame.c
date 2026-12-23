/* SPDX-License-Identifier: GPL-2.0-only */
/* Based on rx_bottom() and r8152_tx_agg_fill() in Linux drivers/net/usb/r8152.c,
 * Copyright (c) 2014 Realtek Semiconductor Corp. All rights reserved.
 * Modified in 2026 for Xbox 360. */
#include <string.h>
#include "frame.h"

int frame_rx_next(const unsigned char *buf, unsigned size, unsigned *pos,
                  const unsigned char **frame, unsigned *len)
{
    unsigned p = *pos, n;
    if (p >= size || size - p <= RX_DESC_SIZE) return 0;
    n = (buf[p] | (unsigned)buf[p + 1] << 8) & 0x7FFF;      /* includes the 4-byte checksum */
    p += RX_DESC_SIZE;
    if (n < FRAME_MIN || n > size - p) return 0;
    *frame = buf + p;
    *len = n - 4;
    *pos = (p + n + 7) & ~7u;
    return 1;
}

int frame_tx_add(unsigned char *buf, unsigned capacity, unsigned *used,
                 const unsigned char *frame, unsigned len)
{
    unsigned p = (*used + 3) & ~3u;
    if (!len || len > FRAME_MAX || p > capacity || capacity - p < TX_DESC_SIZE + len) return 0;
    memset(buf + *used, 0, p - *used);
    buf[p] = (unsigned char)len;
    buf[p + 1] = (unsigned char)(len >> 8);
    buf[p + 2] = 0;
    buf[p + 3] = 0xC0;                                      /* first and last segment */
    memset(buf + p + 4, 0, 4);
    memcpy(buf + p + TX_DESC_SIZE, frame, len);
    *used = p + TX_DESC_SIZE + len;
    return 1;
}
