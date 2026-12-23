/* SPDX-License-Identifier: GPL-2.0-only */
#include <xtl.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "kfile.h"
#include "log.h"

ULONG DbgPrint(const char *fmt, ...);

#define LINES 64    /* power of two */
#define WIDTH 160

#define ARGS  8

/* Lines from the DPC wait here unformatted. The C library's printf functions use
 * per-thread data and may allocate memory, which hangs the console in a DPC. */
static struct { const char *fmt; DWORD time, arg[ARGS]; } g_line[LINES];
static volatile LONG g_head, g_tail, g_lost;
static HANDLE g_file;           /* open only while writing, so the log can be copied any time */
static char g_path[80];
static LARGE_INTEGER g_pos;

#define MAX_FILE (4 * 1024 * 1024)

static char  g_early[4096];     /* lines from before a file could be opened */
static DWORD g_nearly;
static BOOL  g_hold = TRUE;     /* no file access yet: drives are still being mounted */

static BOOL try_open(const char *path, DWORD disposition)
{
    KSTRING name;
    KOBJECT_ATTRIBUTES oa;
    KIO_STATUS io;
    HANDLE h = NULL;
    RtlInitAnsiString(&name, path);
    oa.RootDirectory = NULL;
    oa.ObjectName = &name;
    oa.Attributes = 0x40;                           /* OBJ_CASE_INSENSITIVE */
    /* 0x60: synchronous, non-directory */
    if (NtCreateFile(&h, GENERIC_WRITE | SYNCHRONIZE, &oa, &io, NULL, FILE_ATTRIBUTE_NORMAL,
                     FILE_SHARE_READ | FILE_SHARE_WRITE, disposition, 0x60) < 0)
        return FALSE;
    g_file = h;
    return TRUE;
}

/* Each run gets a new file, so that earlier logs survive and no FTP client or drive
 * mapping can serve a stale copy. */
static void open_file(void)
{
    static const char *const drives[] = {
        "\\Device\\Harddisk0\\Partition1", "\\Device\\Mass0", "\\Device\\Mass1",
    };
    int i, n;
    if (g_path[0]) {
        if (!try_open(g_path, 1)) { g_path[0] = 0; g_pos.QuadPart = 0; }    /* 1 = open existing */
        return;
    }
    for (i = 0; i < 3; i++) {
        for (n = 1; n < 100; n++) {
            _snprintf(g_path, sizeof g_path - 1, "%s\\rtkxenon-%02d.log", drives[i], n);
            if (try_open(g_path, 2)) return;                    /* 2 = create, fails if it exists */
        }
        _snprintf(g_path, sizeof g_path - 1, "%s\\rtkxenon-99.log", drives[i]);
        if (try_open(g_path, 5)) return;                        /* 5 = overwrite */
    }
    g_path[0] = 0;
}

static void close_file(void)
{
    if (g_file) NtClose(g_file);
    g_file = NULL;
    if (log_holding) log_holding(FALSE);
}

static void put(const char *s, DWORD n)
{
    KIO_STATUS io;
    if (g_pos.QuadPart > MAX_FILE) return;
    if (NtWriteFile(g_file, NULL, NULL, NULL, &io, s, n, &g_pos) >= 0) g_pos.QuadPart += n;
}

void (*log_holding)(BOOL on);

static void open_log(void)
{
    if (g_hold) return;
    if (log_holding) log_holding(TRUE);
    open_file();
    if (g_file && g_nearly) { put(g_early, g_nearly); g_nearly = 0; }
}

static void put_line(DWORD time, const char *text)
{
    char s[WIDTH + 16];
    DWORD n;
    _snprintf(s, sizeof s - 1, "%7u.%03u  %s", time / 1000, time % 1000, text);
    s[sizeof s - 1] = 0;
    n = (DWORD)strlen(s);
    DbgPrint("rtkxenon: %s\n", s);
    if (!g_file) {
        if (g_nearly + n + 2 > sizeof g_early) return;
        memcpy(g_early + g_nearly, s, n);
        memcpy(g_early + g_nearly + n, "\r\n", 2);
        g_nearly += n + 2;
        return;
    }
    put(s, n);
    put("\r\n", 2);
}

void log_release(void)
{
    g_hold = FALSE;
    open_log();
    close_file();
}

void log_dpc(const char *fmt, ...)
{
    va_list ap;
    LONG h = g_head;
    int i;
    if (h - g_tail >= LINES) { g_lost++; return; }
    g_line[h & (LINES - 1)].fmt = fmt;
    g_line[h & (LINES - 1)].time = GetTickCount();
    va_start(ap, fmt);
    for (i = 0; i < ARGS; i++) g_line[h & (LINES - 1)].arg[i] = va_arg(ap, DWORD);
    va_end(ap);
    __lwsync();
    g_head = h + 1;
}

void log_thread(const char *fmt, ...)
{
    char s[WIDTH];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf(s, WIDTH - 1, fmt, ap);
    va_end(ap);
    s[WIDTH - 1] = 0;
    open_log();
    put_line(GetTickCount(), s);
    close_file();
}

void log_drain(void)
{
    if (g_tail == g_head) return;
    open_log();
    while (g_tail != g_head) {
        __lwsync();
        {
            const char *fmt = g_line[g_tail & (LINES - 1)].fmt;
            const DWORD *a = g_line[g_tail & (LINES - 1)].arg;
            char text[WIDTH];
            _snprintf(text, WIDTH - 1, fmt, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
            text[WIDTH - 1] = 0;
            put_line(g_line[g_tail & (LINES - 1)].time, text);
        }
        __lwsync();
        g_tail++;
    }
    if (g_lost) { g_lost = 0; put_line(GetTickCount(), "(some lines were lost)"); }
    close_file();
}
