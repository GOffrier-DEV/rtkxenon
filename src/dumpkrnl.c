/* SPDX-License-Identifier: GPL-2.0-only */
/* Development tool: saves the running kernel's image to rtkxenon-kernel.bin, to check the
 * interfaces this driver relies on. Reads memory only, and does not use USB drivers.
 * The file is Microsoft's code: for your own analysis, not for sharing. */
#include "kfile.h"
#include "log.h"
#include <string.h>

BOOL  MmIsAddressValid(const void *p);
DWORD ExCreateThread(HANDLE *h, DWORD stack, DWORD *id, void *startup,
                     LPTHREAD_START_ROUTINE fn, void *arg, DWORD flags);
void  XapiThreadStartup(void (*fn)(void *), void *arg);

#define KERNEL_BASE 0x80040000
#define KERNEL_SIZE 0x00240000
#define PAGE        4096

static BYTE g_page[PAGE];

static HANDLE create(const char *path)
{
    KSTRING name;
    KOBJECT_ATTRIBUTES oa;
    KIO_STATUS io;
    HANDLE h = NULL;
    RtlInitAnsiString(&name, path);
    oa.RootDirectory = NULL;
    oa.ObjectName = &name;
    oa.Attributes = 0x40;
    if (NtCreateFile(&h, GENERIC_WRITE | SYNCHRONIZE, &oa, &io, NULL,
                     FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, 5, 0x60) < 0) return NULL;
    return h;
}

static DWORD WINAPI worker(void *arg)
{
    DWORD off, valid = 0;
    LARGE_INTEGER pos;
    KIO_STATUS io;
    HANDLE f;
    (void)arg;
    Sleep(20000);
    log_release();
    log_thread("kernel dump: starting");
    f = create("\\Device\\Harddisk0\\Partition1\\rtkxenon-kernel.bin");
    if (!f) f = create("\\Device\\Mass0\\rtkxenon-kernel.bin");
    if (!f) f = create("\\Device\\Mass1\\rtkxenon-kernel.bin");
    if (!f) { log_thread("kernel dump: could not create the file"); return 0; }
    for (off = 0; off < KERNEL_SIZE; off += PAGE) {
        const BYTE *p = (const BYTE *)(KERNEL_BASE + off);
        if (MmIsAddressValid(p)) { memcpy(g_page, p, PAGE); valid++; }
        else memset(g_page, 0, PAGE);
        pos.QuadPart = off;
        if (NtWriteFile(f, NULL, NULL, NULL, &io, g_page, PAGE, &pos) < 0) {
            log_thread("kernel dump: write failed at %X", off);
            break;
        }
    }
    NtClose(f);
    log_thread("kernel dump: done, %u of %u pages", valid, KERNEL_SIZE / PAGE);
    return 0;
}

BOOL WINAPI DllMain(HANDLE module, DWORD reason, void *reserved)
{
    (void)module; (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        HANDLE h;
        DWORD id;
        ExCreateThread(&h, 0, &id, (void *)XapiThreadStartup, worker, NULL, 2);
    }
    return TRUE;
}
