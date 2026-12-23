/* SPDX-License-Identifier: GPL-2.0-only */
/* Kernel file access: works without drive letters, from a system thread. */
#ifndef KFILE_H
#define KFILE_H
#include <xtl.h>

typedef struct { USHORT Length, MaximumLength; char *Buffer; } KSTRING;
typedef struct { HANDLE RootDirectory; KSTRING *ObjectName; ULONG Attributes; } KOBJECT_ATTRIBUTES;
typedef struct { LONG Status; ULONG Information; } KIO_STATUS;

LONG  NtCreateFile(HANDLE *file, DWORD access, KOBJECT_ATTRIBUTES *oa, KIO_STATUS *io,
                   LARGE_INTEGER *alloc, DWORD attrs, DWORD share, DWORD disposition, DWORD options);
LONG  NtWriteFile(HANDLE file, HANDLE event, void *apc, void *ctx, KIO_STATUS *io,
                  const void *buf, DWORD len, LARGE_INTEGER *offset);
LONG  NtClose(HANDLE file);
void  RtlInitAnsiString(KSTRING *s, const char *z);

#endif
