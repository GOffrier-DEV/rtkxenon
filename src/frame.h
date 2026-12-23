/* SPDX-License-Identifier: GPL-2.0-only */
/* Packing of Ethernet frames into USB bulk transfers. Based on rx_bottom() and
 * r8152_tx_agg_fill() in Linux drivers/net/usb/r8152.c,
 * Copyright (c) 2014 Realtek Semiconductor Corp. All rights reserved.
 * Modified in 2026 for Xbox 360. */
#ifndef FRAME_H
#define FRAME_H

#define RX_DESC_SIZE 24u
#define TX_DESC_SIZE 8u
#define FRAME_MIN    60u        /* without checksum */
#define FRAME_MAX    1514u

/* Takes the next frame out of a received transfer. *pos starts at 0.
 * Returns 0 at the end or when the data is malformed. */
int frame_rx_next(const unsigned char *buf, unsigned size, unsigned *pos,
                  const unsigned char **frame, unsigned *len);

/* Appends a frame to an outgoing transfer. Returns 0 if it does not fit. */
int frame_tx_add(unsigned char *buf, unsigned capacity, unsigned *used,
                 const unsigned char *frame, unsigned len);
#endif
