/* SPDX-License-Identifier: GPL-2.0-only */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/frame.h"
static int fails;
#define CHECK(c) do { if (!(c)) { printf("line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static unsigned put_rx(unsigned char *b, unsigned pos, unsigned len, unsigned char fill)
{
    unsigned n = len + 4;
    memset(b + pos, 0, RX_DESC_SIZE);
    b[pos] = (unsigned char)n; b[pos + 1] = (unsigned char)(n >> 8 | 0x80);  /* top bit is not length */
    memset(b + pos + RX_DESC_SIZE, fill, n);
    return pos + RX_DESC_SIZE + n;
}

int main(void)
{
    static unsigned char b[16384], src[2000];
    const unsigned char *f;
    unsigned pos, len, end, used, i, n;

    /* several frames, each starting on 8 bytes */
    end = put_rx(b, 0, 60, 1);
    end = put_rx(b, (end + 7) & ~7u, 1514, 2);
    end = put_rx(b, (end + 7) & ~7u, 61, 3);
    pos = 0;
    CHECK(frame_rx_next(b, end, &pos, &f, &len) && len == 60 && f[0] == 1 && f[59] == 1);
    CHECK(frame_rx_next(b, end, &pos, &f, &len) && len == 1514 && f[0] == 2 && f[1513] == 2);
    CHECK(frame_rx_next(b, end, &pos, &f, &len) && len == 61 && f[0] == 3);
    CHECK(!frame_rx_next(b, end, &pos, &f, &len));
    /* empty, cut short, zero length */
    pos = 0; CHECK(!frame_rx_next(b, 0, &pos, &f, &len));
    pos = 0; CHECK(!frame_rx_next(b, 24, &pos, &f, &len));
    pos = 0; CHECK(!frame_rx_next(b, 24 + 63, &pos, &f, &len));
    memset(b, 0, 200);
    pos = 0; CHECK(!frame_rx_next(b, 200, &pos, &f, &len));
    /* random data must never point outside the transfer */
    srand(1);
    for (i = 0; i < 200000; i++) {
        unsigned size = rand() % 4096;
        for (n = 0; n < 64; n++) b[rand() % 4096] = (unsigned char)rand();
        pos = 0; n = 0;
        while (frame_rx_next(b, size, &pos, &f, &len)) {
            if (f < b || f + len + 4 > b + size || ++n > 200) { CHECK(!"out of bounds"); break; }
        }
    }
    /* sending: descriptor, 4-byte alignment, limits */
    for (i = 0; i < sizeof src; i++) src[i] = (unsigned char)i;
    memset(b, 0xEE, sizeof b);
    used = 0;
    CHECK(frame_tx_add(b, sizeof b, &used, src, 61) && used == 69);
    CHECK(b[0] == 61 && b[1] == 0 && b[2] == 0 && b[3] == 0xC0 && b[7] == 0 && !memcmp(b + 8, src, 61));
    CHECK(frame_tx_add(b, sizeof b, &used, src, 1514) && used == 72 + 8 + 1514);
    CHECK(b[69] == 0 && b[72] == (1514 & 255) && b[73] == 1514 >> 8 && !memcmp(b + 80, src, 1514));
    CHECK(!frame_tx_add(b, sizeof b, &used, src, 1515) && !frame_tx_add(b, sizeof b, &used, src, 0));
    for (n = 0, used = 0; frame_tx_add(b, sizeof b, &used, src, 1514); n++) CHECK(used <= sizeof b);
    CHECK(n == 10);
    /* exact fit, descriptor over old data, runts, large length */
    for (i = 0; i < 9; i++) {
        unsigned char *t = malloc(1522 + i);
        used = 0; memset(t, 0xEE, 1522 + i);
        CHECK(frame_tx_add(t, 1522 + i, &used, src, 1514) && used == 1522);
        CHECK(!t[4] && !t[5] && !t[6] && !t[7]);
        CHECK(!frame_tx_add(t, 1522 + i, &used, src, 60));
        free(t);
        t = malloc(1522); used = 0;
        CHECK(!frame_tx_add(t, 1521 - i, &used, src, 1514) && used == 0);
        free(t);
    }
    used = 69; CHECK(!frame_tx_add(b, 70, &used, src, 60) && used == 69);
    end = put_rx(b, 0, 55, 1); pos = 0; CHECK(!frame_rx_next(b, end, &pos, &f, &len));
    end = put_rx(b, 0, 56, 1); pos = 0; CHECK(frame_rx_next(b, end, &pos, &f, &len) && len == 56);
    memset(b, 0, sizeof b); b[0] = 64; b[1] = 0x48; pos = 0; CHECK(!frame_rx_next(b, 1000, &pos, &f, &len));
    printf(fails ? "%d FAILED\n" : "frame tests passed\n", fails);
    return fails != 0;
}
