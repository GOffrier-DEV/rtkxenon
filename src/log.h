/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef LOG_H
#define LOG_H
#include <xtl.h>
/* log_dpc: callable only from the USB DPC (one producer). Never blocks. Takes up to 8
 * integer or string arguments; strings must be constants, they are read later.
 * log_drain: called by the worker thread; writes queued lines to the log file. */
void log_dpc(const char *fmt, ...);
void log_thread(const char *fmt, ...);
void log_drain(void);
/* Called with TRUE before a file is opened, and with FALSE after it is closed. */
extern void (*log_holding)(BOOL on);
void log_release(void);     /* worker: allows file access; lines are kept in memory until then */
#endif
