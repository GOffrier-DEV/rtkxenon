/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef RESCAN_H
#define RESCAN_H
/* Reconnects, in software, high-speed USB devices that no driver has claimed, so that the
 * kernel offers them again. Call once after registering a driver. Any thread; returns at once. */
void rescan_unclaimed(void);
#endif
