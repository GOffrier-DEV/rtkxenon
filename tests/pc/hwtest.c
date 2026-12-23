/* SPDX-License-Identifier: GPL-2.0-only */
/* Runs the driver's real chip.c and frame.c against an adapter on the PC, through WinUSB.
 * The adapter must be bound to the WinUSB driver (for example with Zadig).
 * Usage: hwtest [probe]     probe = only read registers */
#include "../../src/chip.c"
#include "../../src/frame.h"
#include <stdio.h>
#include <stdarg.h>
#include <setupapi.h>
#include <winusb.h>

/* The interface every WinUSB device has. */
static const GUID IFACE = { 0xDEE824EF, 0x729B, 0x4A0E, { 0x9C, 0x14, 0xB7, 0x11, 0x7D, 0x33, 0xA8, 0x17 } };
static HANDLE g_file;
static WINUSB_INTERFACE_HANDLE g_usb;
static BOOL g_failed;
static unsigned g_accesses;
static u8 g_in, g_out;
static int g_problems;

void log_thread(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt); printf("  "); vprintf(fmt, ap); printf("\n"); va_end(ap);
    if (!strncmp(fmt, "warning", 7)) g_problems++;
}
BOOL usb_gone(void)       { return FALSE; }
BOOL usb_regs_ok(void)    { return !g_failed; }
void usb_regs_clear(void) { g_failed = FALSE; }
void usb_stop_tx(void)    { WinUsb_AbortPipe(g_usb, g_out); }
void usb_stop_rx(void)    { WinUsb_AbortPipe(g_usb, g_in); }

int usb_regs(BOOL write, u16 value, u16 index, u16 len, u8 *data)
{
    WINUSB_SETUP_PACKET s;
    ULONG n = 0;
    if (g_failed) return -1;
    g_accesses++;
    s.RequestType = write ? 0x40 : 0xC0; s.Request = 5; s.Value = value; s.Index = index; s.Length = len;
    if (!WinUsb_ControlTransfer(g_usb, s, data, len, &n, NULL) || n != len) {
        printf("  %s %04X/%04X failed: error %lu, %lu bytes\n", write ? "write" : "read", value, index, GetLastError(), n);
        g_failed = TRUE; g_problems++;
        return -1;
    }
    return 0;
}

static BOOL open_adapter(void)
{
    HDEVINFO set = SetupDiGetClassDevsA(&IFACE, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    SP_DEVICE_INTERFACE_DATA d; DWORD i;
    union { SP_DEVICE_INTERFACE_DETAIL_DATA_A d; char room[600]; } u;
    d.cbSize = sizeof d;
    for (i = 0; SetupDiEnumDeviceInterfaces(set, NULL, &IFACE, i, &d); i++) {
        u.d.cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);
        if (!SetupDiGetDeviceInterfaceDetailA(set, &d, &u.d, sizeof u, NULL, NULL)) continue;
        if (!strstr(_strlwr(u.d.DevicePath), "vid_0bda&pid_8153")) continue;    /* only this adapter */
        g_file = CreateFileA(u.d.DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        if (g_file != INVALID_HANDLE_VALUE && WinUsb_Initialize(g_file, &g_usb)) return TRUE;
        printf("open failed: error %lu\n", GetLastError());
        return FALSE;
    }
    printf("no adapter with the WinUSB driver found\n");
    return FALSE;
}

static void show(void)
{
    USB_DEVICE_DESCRIPTOR dd; ULONG n; u8 speed = 0; int i;
    WINUSB_PIPE_INFORMATION p;
    WinUsb_GetDescriptor(g_usb, USB_DEVICE_DESCRIPTOR_TYPE, 0, 0, (PUCHAR)&dd, sizeof dd, &n);
    n = 1; WinUsb_QueryDeviceInformation(g_usb, DEVICE_SPEED, &n, &speed);
    printf("device %04X:%04X rev %04X, WinUSB speed code %u (3 = high or faster)\n", dd.idVendor, dd.idProduct, dd.bcdDevice, speed);
    for (i = 0; WinUsb_QueryPipe(g_usb, 0, (UCHAR)i, &p); i++) {
        printf("endpoint %02X type %d max packet %u\n", p.PipeId, p.PipeType, p.MaximumPacketSize);
        if (p.PipeType == UsbdPipeTypeBulk) { if (p.PipeId & 0x80) g_in = p.PipeId; else g_out = p.PipeId; }
    }
}

static void regs(const char *when)
{
    printf("%s: CR %02X  OOB %02X  RCR %08lX  TCR0 %04X  RMS %u  PHY %04X  BMCR %04X  BMSR %04X  USB_CTRL %04X\n", when,
           read8(PLA, PLA_CR), read8(PLA, PLA_OOB_CTRL), read32(PLA, PLA_RCR), read16(PLA, PLA_TCR0), read16(PLA, PLA_RMS),
           read16(PLA, PLA_PHYSTATUS), mdio_read(MII_BMCR), mdio_read(1), read16(USB, USB_USB_CTRL));
}

/* Sends two tagged broadcast frames in one transfer, and counts what comes back in. */
static void packets(const u8 mac[6], int ms, int *echoed, int *other)
{
    static u8 rx[16384], tx[16384];
    u8 f[1514]; unsigned used = 0; ULONG n; DWORD t0, timeout = 300;
    int i;
    *echoed = *other = 0;
    WinUsb_SetPipePolicy(g_usb, g_in, PIPE_TRANSFER_TIMEOUT, sizeof timeout, &timeout);
    WinUsb_SetPipePolicy(g_usb, g_out, PIPE_TRANSFER_TIMEOUT, sizeof timeout, &timeout);
    memset(f, 0xFF, 6); memcpy(f + 6, mac, 6); f[12] = 0x88; f[13] = 0xB5;     /* local experimental type */
    for (i = 14; i < (int)sizeof f; i++) f[i] = (u8)(i * 7);
    frame_tx_add(tx, sizeof tx, &used, f, 60);
    frame_tx_add(tx, sizeof tx, &used, f, 1514);
    for (i = 0; i < 3; i++)
        if (!WinUsb_WritePipe(g_usb, g_out, tx, used, &n, NULL) || n != used) {
            printf("  send failed: error %lu\n", GetLastError()); g_problems++;
        }
    for (t0 = GetTickCount(); GetTickCount() - t0 < (DWORD)ms; ) {
        const u8 *p; unsigned pos = 0, len;
        if (!WinUsb_ReadPipe(g_usb, g_in, rx, sizeof rx, &n, NULL)) {
            if (GetLastError() != ERROR_SEM_TIMEOUT) { printf("  receive failed: error %lu\n", GetLastError()); g_problems++; break; }
            continue;
        }
        while (frame_rx_next(rx, n, &pos, &p, &len)) {
            if (p[12] == 0x88 && p[13] == 0xB5 && (len == 60 || len == 1514) && !memcmp(p, f, len)) (*echoed)++;
            else {
                if ((*other)++ < 5) printf("  frame: %u bytes, type %02X%02X\n", len, p[12], p[13]);
            }
        }
    }
}

int main(int argc, char **argv)
{
    u8 mac[6] = { 0 }; int i, a, b; u16 phy = 0; DWORD t;
    setvbuf(stdout, NULL, _IONBF, 0);
    if (!open_adapter()) return 2;
    show();
    if (!chip_version()) return 1;
    if (!chip_read_mac(mac)) { printf("no valid MAC\n"); g_problems++; }
    printf("MAC %02X:%02X:%02X:xx:xx:xx\n", mac[0], mac[1], mac[2]);
    regs("before");
    if (argc > 1) return g_problems != 0;

    t = GetTickCount(); g_accesses = 0;
    chip_start(FALSE);
    chip_set_mac(mac);
    printf("chip_start: %lu ms, %u register accesses, %s\n", GetTickCount() - t, g_accesses, g_failed ? "FAILED" : "ok");
    if (g_failed) return 1;
    regs("started");
    { u8 back[8]; ocp_read(PLA, PLA_IDR, 8, back); if (memcmp(back, mac, 6)) { printf("MAC readback differs\n"); g_problems++; } }

    for (i = 0; i < 16; i++) { phy = chip_link(); if (phy & LINK_STATUS) break; Sleep(500); }
    if (phy & LINK_STATUS) {
        int round;
        printf("link up: %s, %s duplex\n", phy & _1000bps ? "1000" : phy & _100bps ? "100" : "10", phy & FULL_DUP ? "full" : "half");
        for (round = 0; round < 2; round++) {           /* second round: after a link-down reset */
            chip_enable();
            if (round && (!WinUsb_ResetPipe(g_usb, g_in) || !WinUsb_ResetPipe(g_usb, g_out))) { printf("clear halt failed\n"); g_problems++; }
            packets(mac, 5000, &a, &b);
            printf("round %d: %d frames received from the network\n", round + 1, b);
            chip_disable();
            regs("disabled");
        }
        chip_start(TRUE);                               /* must not drop the link */
        regs("restarted");
        if (g_phy_done || !(mdio_read(MII_BMSR) & 4)) { printf("the link was not kept\n"); g_problems++; }
    } else printf("no link: is a cable plugged in?\n");

    /* PHY loopback at 100 Mbit full duplex: frames we send must come straight back. */
    printf("loopback test\n");
    mdio_write(MII_BMCR, 0x4000 | 0x2000 | 0x0100);
    Sleep(1000);
    chip_enable();
    if (!WinUsb_ResetPipe(g_usb, g_in) || !WinUsb_ResetPipe(g_usb, g_out)) { printf("clear halt failed\n"); g_problems++; }
    regs("loopback");
    packets(mac, 2000, &a, &b);
    printf("loopback: %d of 6 frames came back intact\n", a);
    if (a != 6) g_problems++;
    chip_disable();
    rtl8152_set_speed();                                /* back to normal negotiation */
    regs("end");
    printf("%s, %d problems\n", g_failed || g_problems ? "FINISHED WITH PROBLEMS" : "ALL OK", g_problems);
    return g_failed || g_problems;
}
