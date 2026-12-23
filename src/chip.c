/* SPDX-License-Identifier: GPL-2.0-only */
/* RTL8153 set-up, ported from Linux v6.12 drivers/net/usb/r8152.c.
 * Copyright (c) 2014 Realtek Semiconductor Corp. All rights reserved.
 * Modified in 2026 for Xbox 360: only chip versions 03 to 06, USB 2.0, no jumbo frames,
 * no wake-on-LAN, no VLAN offload, no energy-efficient Ethernet, and no
 * firmware patches. Function names follow the original. */
#include "driver.h"
#include "r8152_regs.h"
#include <string.h>

#define RX_BUF_SIZE     16384
#define FRAME_SIZE      (1500 + 18 + 4)             /* mtu_to_size(1500) */
#define RX_RESERVED     (FRAME_SIZE + 24 + 8)
#define COALESCE_HIGH   250000U                     /* ns; Linux at high speed */
#define COALESCE_LIGHT  15000U                      /* what Linux uses for the newer chips */

#define MII_BMCR        0
#define MII_BMSR        1
#define MII_ADVERTISE   4
#define MII_LPA         5
#define MII_CTRL1000    9
#define MII_STAT1000    10
#define BMSR_LINK_DONE  0x0024                      /* link up, negotiation finished */
#define LPA_1000FULL    0x0800
#define BMCR_RESET      0x8000
#define BMCR_ANENABLE   0x1000
#define BMCR_PDOWN      0x0800
#define BMCR_ANRESTART  0x0200
#define ADV_10_100_ALL  0x01E0
#define ADV_PAUSE       0x0C00
#define ADV_1000FULL    0x0200
#define ADV_1000HALF    0x0100

static int g_version;
static u16 g_ocp_base;
static BOOL g_phy_done;         /* the PHY has our settings, not those it started with */
static BOOL g_busy;

/* ---- register access ---- */

static void ocp_read(u16 type, u16 index, u16 size, u8 *data)
{
    if (usb_regs(FALSE, index, type, size, data) != 0) memset(data, 0xFF, size);
}

/* generic_ocp_write() */
static void ocp_write(u16 type, u16 index, u16 byteen, u16 size, u8 *data)
{
    u16 start = byteen & BYTE_EN_START_MASK, end = byteen & BYTE_EN_END_MASK;
    u16 byen = (u16)(start | start << 4);
    if (byen != BYTE_EN_DWORD) {
        if (usb_regs(TRUE, index, type | byen, 4, data) != 0) return;
        index += 4; data += 4; size -= 4;
    }
    if (size) {
        byen = (u16)(end | end >> 4);
        if (byen != BYTE_EN_DWORD) size -= 4;
        if (size) {
            if (usb_regs(TRUE, index, type | BYTE_EN_DWORD, size, data) != 0) return;
            index = (u16)(index + size); data += size;
        }
        if (byen != BYTE_EN_DWORD) usb_regs(TRUE, index, type | byen, 4, data);
    }
}

static u32 read32(u16 type, u16 index)
{
    u8 b[4];
    ocp_read(type, index, 4, b);
    return b[0] | (u32)b[1] << 8 | (u32)b[2] << 16 | (u32)b[3] << 24;
}

static void put32(u16 type, u16 index, u16 byteen, u32 v)
{
    u8 b[4];
    b[0] = (u8)v; b[1] = (u8)(v >> 8); b[2] = (u8)(v >> 16); b[3] = (u8)(v >> 24);
    ocp_write(type, index, byteen, 4, b);
}

static void write32(u16 type, u16 index, u32 v) { put32(type, index, BYTE_EN_DWORD, v); }

static u16 read16(u16 type, u16 index)
{
    u16 shift = index & 2;
    return (u16)(read32((u16)(type | BYTE_EN_WORD << shift), index & ~3) >> (shift * 8));
}

static void write16(u16 type, u16 index, u32 v)
{
    u16 shift = index & 2;
    put32(type, index & ~3, (u16)(BYTE_EN_WORD << shift), (v & 0xFFFF) << (shift * 8));
}

static u8 read8(u16 type, u16 index)
{
    return (u8)(read32(type, index & ~3) >> ((index & 3) * 8));
}

static void write8(u16 type, u16 index, u32 v)
{
    u16 shift = index & 3;
    put32(type, index & ~3, (u16)(BYTE_EN_BYTE << shift), (v & 0xFF) << (shift * 8));
}

static void mod32(u16 t, u16 r, u32 clear, u32 set) { write32(t, r, (read32(t, r) & ~clear) | set); }
static void mod16(u16 t, u16 r, u32 clear, u32 set) { write16(t, r, (read16(t, r) & ~clear) | set); }
static void mod8(u16 t, u16 r, u32 clear, u32 set)  { write8(t, r, (read8(t, r) & ~clear) | set); }

#define PLA MCU_TYPE_PLA
#define USB MCU_TYPE_USB

static u16 ocp_window(u16 addr)
{
    u16 base = addr & 0xF000;
    if (base != g_ocp_base) {
        write16(PLA, PLA_OCP_GPHY_BASE, base);
        g_ocp_base = base;
    }
    return (u16)((addr & 0x0FFF) | 0xB000);
}

static u16  phy_read(u16 addr)         { return read16(PLA, ocp_window(addr)); }
static void phy_write(u16 addr, u16 v) { write16(PLA, ocp_window(addr), v); }
static void phy_mod(u16 addr, u32 clear, u32 set)
{
    phy_write(addr, (u16)((phy_read(addr) & ~clear) | set));
}
static u16  mdio_read(int r)           { return phy_read((u16)(OCP_BASE_MII + r * 2)); }
static void mdio_write(int r, u16 v)   { phy_write((u16)(OCP_BASE_MII + r * 2), v); }
static void sram_write(u16 a, u16 v)   { phy_write(OCP_SRAM_ADDR, a); phy_write(OCP_SRAM_DATA, v); }

/* ---- building blocks ---- */

static void r8153_u1u2en(BOOL on)
{
    u8 b[8];
    memset(b, on ? 0xFF : 0, sizeof b);
    ocp_write(USB, USB_TOLERANCE, BYTE_EN_SIX_BYTES, sizeof b, b);
}

static void r8153_u2p3en(BOOL on) { mod16(USB, USB_U2P3_CTRL, U2P3_ENABLE, on ? U2P3_ENABLE : 0); }

static void r8153_aldps_en(BOOL on)
{
    int i;
    phy_mod(OCP_POWER_CFG, EN_ALDPS, on ? EN_ALDPS : 0);
    if (on) return;
    for (i = 0; i < 20 && usb_regs_ok(); i++) {
        Sleep(2);               /* at least 1 ms: Sleep(1) can end at once, on the next tick */
        if (read16(PLA, 0xE000) & 0x0100) break;
    }
}

static void r8153_eee_off(void)
{
    mod16(PLA, PLA_EEE_CR, EEE_RX_EN | EEE_TX_EN, 0);
    phy_mod(OCP_EEE_CFG, EEE10_EN, 0);
    phy_write(OCP_EEE_ADV, 0);
}

static void rtl_reset_bmu(void)
{
    mod8(USB, USB_BMU_RESET, BMU_RESET_EP_IN | BMU_RESET_EP_OUT, 0);
    mod8(USB, USB_BMU_RESET, 0, BMU_RESET_EP_IN | BMU_RESET_EP_OUT);
}

static void rxdy_gated_en(BOOL on) { mod16(PLA, PLA_MISC_1, RXDY_GATED_EN, on ? RXDY_GATED_EN : 0); }

static void rtl8152_nic_reset(void)
{
    int i;
    write8(PLA, PLA_CR, CR_RST);
    for (i = 0; i < 1000 && usb_regs_ok(); i++) {
        if (!(read8(PLA, PLA_CR) & CR_RST)) return;
        Sleep(1);
    }
    if (usb_regs_ok()) log_thread("warning: chip reset did not finish");
}

static void wait_oob_link_list_ready(void)
{
    int i;
    for (i = 0; i < 1000 && usb_regs_ok(); i++) {
        if (read8(PLA, PLA_OOB_CTRL) & LINK_LIST_READY) return;
        Sleep(1);
    }
    if (usb_regs_ok()) log_thread("warning: link list not ready");
}

static u16 r8153_phy_status(u16 desired)
{
    u16 v = 0;
    int i;
    for (i = 0; i < 500 && usb_regs_ok(); i++) {
        v = phy_read(OCP_PHY_STATUS) & PHY_STAT_MASK;
        if (desired ? v == desired
                    : (v == PHY_STAT_LAN_ON || v == PHY_STAT_PWRDN || v == PHY_STAT_EXT_INIT))
            return v;
        Sleep(20);
    }
    if (usb_regs_ok()) log_thread("warning: PHY state %u, wanted %u", v, desired);
    return v;
}

static void wake_off(void)      /* rtl_runtime_suspend_enable(false), __rtl_set_wol(0) */
{
    write8(PLA, PLA_CRWECR, CRWECR_CONFIG);
    mod16(PLA, PLA_CONFIG34, LINK_ON_WAKE_EN | LINK_OFF_WAKE_EN, 0);
    mod16(PLA, PLA_CONFIG5, UWF_EN | BWF_EN | MWF_EN, 0);
    write8(PLA, PLA_CRWECR, CRWECR_NORAML);
    mod16(PLA, PLA_CFG_WOL, MAGIC_EN, 0);
}

/* ---- main sequences ---- */

/* TRUE if the PHY already has a link that negotiating again would not improve. That takes
 * about 3 seconds. Energy-efficient Ethernet may be on in such a link; the MAC side is then
 * left as it is too, so both agree, and Linux uses this chip with it on. */
static BOOL link_usable(void)
{
    u16 phy = chip_link(), bmcr, bmsr, adv, lpa, ctrl, stat;
    BOOL ok;
    if (!(phy & LINK_STATUS)) return FALSE;
    bmcr = mdio_read(MII_BMCR);
    bmsr = mdio_read(MII_BMSR);
    adv  = mdio_read(MII_ADVERTISE);
    lpa  = mdio_read(MII_LPA);
    ctrl = mdio_read(MII_CTRL1000);
    stat = mdio_read(MII_STAT1000);
    if (!usb_regs_ok()) return FALSE;
    ok = (bmcr & (BMCR_ANENABLE | BMCR_PDOWN)) == BMCR_ANENABLE &&
         (bmsr & BMSR_LINK_DONE) == BMSR_LINK_DONE &&
         /* We offered everything, so the result is the best both can do... */
         (adv & ADV_10_100_ALL) == ADV_10_100_ALL && (ctrl & ADV_1000FULL) &&
         /* ...unless the PHY fell back to a lower speed... */
         (!(stat & LPA_1000FULL) || (phy & (_1000bps | FULL_DUP)) == (_1000bps | FULL_DUP)) &&
         /* ...or flow control, which gigabit into USB 2.0 needs, was not offered. */
         ((adv & ADV_PAUSE) == ADV_PAUSE || !(lpa & ADV_PAUSE));
    log_thread("link at start: PHY %04X, ours %04X %04X, partner's %04X %04X: %s",
               phy, adv, ctrl, lpa, stat, ok ? "keeping it" : "negotiating again");
    return ok;
}

static void adc_cfg(void)
{
    if (g_version <= 5) phy_write(OCP_ADC_CFG, CKADSEL_L | ADC_EN | EN_EMI_L);
}

/* Returns TRUE if the PHY was left alone because its link is good. */
static BOOL r8153_init(BOOL keep_link)
{
    int i;

    r8153_u1u2en(FALSE);
    for (i = 0; i < 500 && usb_regs_ok(); i++) {
        if (read16(PLA, PLA_BOOT_CTRL) & AUTOLOAD_DONE) break;
        Sleep(20);
    }
    r8153_phy_status(0);
    keep_link = keep_link && link_usable();
    if (!keep_link) {
        adc_cfg();
        if (mdio_read(MII_BMCR) & BMCR_PDOWN)
            mdio_write(MII_BMCR, (u16)(mdio_read(MII_BMCR) & ~BMCR_PDOWN));
    }
    r8153_phy_status(PHY_STAT_LAN_ON);
    r8153_u2p3en(FALSE);

    if (g_version == 4) {
        mod16(USB, USB_SSPHYLINK2, pwd_dn_scale_mask, pwd_dn_scale(96));
        mod8(USB, USB_USB2PHY, 0, USB2PHY_L1 | USB2PHY_SUSPEND);
    } else if (g_version >= 5) {
        BOOL burst;
        if (g_version == 5) mod8(PLA, PLA_DMY_REG0, ECM_ALDPS, 0);
        burst = read16(USB, USB_BURST_SIZE) != 0;
        mod8(USB, USB_CSR_DUMMY1, DYNAMIC_BURST, burst ? DYNAMIC_BURST : 0);
        if (g_version == 6) {
            BOOL link;
            mod8(PLA, PLA_INDICATE_FALG, UPCOMING_RUNTIME_D3, 0);   /* r8153_queue_wake(false) */
            mod8(PLA, PLA_SUSPEND_FLAG, LINK_CHG_EVENT, 0);
            mod16(PLA, PLA_EXTRA_STATUS, LINK_CHANGE_FLAG, 0);
            link = (read16(PLA, PLA_PHYSTATUS) & LINK_STATUS) != 0;
            mod16(PLA, PLA_EXTRA_STATUS, CUR_LINK_OK, (link ? CUR_LINK_OK : 0) | POLL_LINK_CHG);
        }
    }

    mod8(USB, USB_CSR_DUMMY2, 0, EP4_FULL_FC);
    mod16(USB, USB_WDT11_CTRL, TIMER11_EN, 0);
    mod16(PLA, PLA_LED_FEATURE, LED_MODE_MASK, 0);
    write8(USB, USB_LPM_CTRL, FIFO_EMPTY_1FB | ROK_EXIT_LPM |
                              (g_version == 4 ? LPM_TIMER_500MS : LPM_TIMER_500US));
    mod16(USB, USB_AFE_CTRL2, SEN_VAL_MASK, SEN_VAL_NORMAL | SEL_RXIDLE);
    write16(USB, USB_CONNECT_TIMER, 0x0001);

    mod16(USB, USB_POWER_CUT, PWR_EN | PHASE2_EN, 0);               /* r8153_power_cut_en(false) */
    mod16(USB, USB_MISC_0, PCUT_STATUS, 0);
    wake_off();
    mod16(PLA, PLA_MAC_PWR_CTRL2, MAC_CLK_SPDWN_EN, 0);
    r8153_u1u2en(TRUE);

    mod8(PLA, PLA_CONFIG6, 0, LANWAKE_CLR_EN);
    mod8(PLA, PLA_LWAKE_CTRL_REG, LANWAKE_PIN, 0);
    mod16(USB, USB_USB_CTRL, RX_AGG_DISABLE | RX_ZERO_EN, 0);
    mod16(PLA, PLA_RSTTALLY, 0, TALLY_RESET);
    return keep_link;
}

static void r8153_hw_phy_cfg(void)
{
    r8153_aldps_en(FALSE);
    r8153_eee_off();
    if (g_version == 3) phy_mod(OCP_EEE_CFG, CTAP_SHORT_EN, 0);
    phy_mod(OCP_POWER_CFG, 0, EEE_CLKDIV_EN);
    phy_mod(OCP_DOWN_SPEED, 0, EN_10M_BGOFF);
    phy_mod(OCP_POWER_CFG, 0, EN_10M_PLLOFF);
    sram_write(SRAM_IMPEDANCE, 0x0b13);
    mod16(PLA, PLA_PHY_PWR, 0, PFM_PWM_SWITCH);
    sram_write(SRAM_LPF_CFG, 0xf70f);       /* LPF corner auto tune */
    sram_write(SRAM_10M_AMP1, 0x00af);      /* 10M amplitude */
    sram_write(SRAM_10M_AMP2, 0x0208);
    r8153_aldps_en(TRUE);
    mdio_write(MII_ADVERTISE, (u16)(mdio_read(MII_ADVERTISE) | ADV_PAUSE));
    if (g_version >= 5) r8153_u2p3en(TRUE);
}

static void rtl8152_set_speed(void)         /* negotiate anything up to 1000 full */
{
    int i;
    mdio_write(MII_ADVERTISE, (u16)(mdio_read(MII_ADVERTISE) | ADV_10_100_ALL));
    mdio_write(MII_CTRL1000, (u16)((mdio_read(MII_CTRL1000) & ~ADV_1000HALF) | ADV_1000FULL));
    mdio_write(MII_BMCR, BMCR_ANENABLE | BMCR_ANRESTART | BMCR_RESET);
    for (i = 0; i < 50 && usb_regs_ok(); i++) {
        Sleep(20);
        if (!(mdio_read(MII_BMCR) & BMCR_RESET)) return;
    }
    if (usb_regs_ok()) log_thread("warning: PHY reset did not finish");
}

static void r8153_first_init(void)
{
    rxdy_gated_en(TRUE);
    mod16(PLA, PLA_TEREDO_CFG, TEREDO_SEL | TEREDO_RS_EVENT_MASK | OOB_TEREDO_EN, 0);
    write16(PLA, PLA_WDT6_CTRL, WDT6_SET_MODE);
    write16(PLA, PLA_REALWOW_TIMER, 0);
    write32(PLA, PLA_TEREDO_TIMER, 0);

    mod32(PLA, PLA_RCR, RCR_ACPT_ALL, 0);
    rtl8152_nic_reset();
    rtl_reset_bmu();
    mod8(PLA, PLA_OOB_CTRL, NOW_IS_OOB, 0);
    mod16(PLA, PLA_SFF_STS_7, MCU_BORW_EN, 0);
    wait_oob_link_list_ready();
    mod16(PLA, PLA_SFF_STS_7, 0, RE_INIT_LL);
    wait_oob_link_list_ready();

    mod16(PLA, PLA_CPCR, CPCR_RX_VLAN, 0);
    write16(PLA, PLA_RMS, FRAME_SIZE);
    write8(PLA, PLA_MTPS, MTPS_JUMBO);
    mod16(PLA, PLA_TCR0, 0, TCR0_AUTO_FIFO);
    rtl8152_nic_reset();

    write32(PLA, PLA_RXFIFO_CTRL0, RXFIFO_THR1_NORMAL);
    write16(PLA, PLA_RXFIFO_CTRL1, RXFIFO_THR2_NORMAL);
    write16(PLA, PLA_RXFIFO_CTRL2, RXFIFO_THR3_NORMAL);
    write32(PLA, PLA_TXFIFO_CTRL, TXFIFO_THR_NORMAL2);
}

static void rtl8153_up(void)
{
    r8153_u1u2en(FALSE);
    r8153_u2p3en(FALSE);
    r8153_aldps_en(FALSE);
    r8153_first_init();
    /* Linux sets the LANWAKE bits here again; r8153_init() has always just done it. */
    mod16(USB, USB_SSPHYLINK1, DELAY_PHY_PWR_CHG, 0);
    r8153_aldps_en(TRUE);
    if (g_version >= 5) r8153_u2p3en(TRUE);
    r8153_u1u2en(TRUE);
}

/* ---- interface ---- */

int chip_version(void)
{
    u32 v;
    g_ocp_base = 0xFFFF;                    /* unknown, forces the first write */
    g_version = 0;
    v = read32(PLA, PLA_TCR0) >> 16 & VERSION_MASK;
    if (!usb_regs_ok()) return 0;
    switch (v) {
    case 0x5C00: g_version = 3; break;
    case 0x5C10: g_version = 4; break;
    case 0x5C20: g_version = 5; break;
    case 0x5C30: g_version = 6; break;
    default:     g_version = 0; break;
    }
    log_thread("chip version %04X: %s", v, g_version ? "RTL8153, supported" : "not supported");
    return g_version;
}

BOOL chip_read_mac(u8 mac[6])
{
    u8 b[8];
    if (usb_regs(FALSE, PLA_BACKUP, PLA, 8, b) != 0) return FALSE;
    memcpy(mac, b, 6);
    return !(b[0] & 1) && (b[0] | b[1] | b[2] | b[3] | b[4] | b[5]);
}

void chip_setup_phy(void)
{
    if (g_phy_done) return;
    adc_cfg();
    r8153_hw_phy_cfg();
    rtl8152_set_speed();
    g_phy_done = usb_regs_ok();
}

/* Nothing in r8153_init() or rtl8153_up() makes the PHY drop its link, only
 * chip_setup_phy() does. */
void chip_start(BOOL keep_link)
{
    g_phy_done = FALSE;
    if (!r8153_init(keep_link)) chip_setup_phy();
    rtl8153_up();
}

void chip_set_mac(const u8 mac[6])
{
    u8 b[8];
    memset(b, 0, sizeof b);
    memcpy(b, mac, 6);
    write8(PLA, PLA_CRWECR, CRWECR_CONFIG);
    ocp_write(PLA, PLA_IDR, BYTE_EN_SIX_BYTES, 8, b);
    write8(PLA, PLA_CRWECR, CRWECR_NORAML);
}

u16 chip_link(void)
{
    u16 v = read16(PLA, PLA_PHYSTATUS);
    return v == 0xFFFF ? 0 : v;             /* a failed read */
}

/* How long the chip collects received packets before it hands them over. Linux stops the chip
 * to change this, but its first version wrote it while running, as here. If the timer is
 * already past a new, shorter limit, it should at worst run full once: 16 bits, 0.5 ms. */
static void set_rx_delay(void)
{
    write16(USB, USB_RX_EARLY_TIMEOUT, (g_busy ? COALESCE_HIGH : COALESCE_LIGHT) / 8);
}

void chip_set_busy(BOOL busy)
{
    g_busy = busy;
    set_rx_delay();
}

void chip_enable(void)                      /* rtl8153_enable(), rtl_enable(), set_rx_mode */
{
    u16 link = chip_link();
    BOOL half = (link & (_10bps | _100bps)) && !(link & FULL_DUP);
    u8 all[8];

    mod16(PLA, PLA_EEEP_CR, EEEP_CR_EEEP_TX, (link & _10bps) ? EEEP_CR_EEEP_TX : 0);
    set_rx_delay();
    write16(USB, USB_RX_EARLY_SIZE, (RX_BUF_SIZE - RX_RESERVED) / 4);
    mod16(PLA, PLA_TCR1, IFG_MASK, half ? IFG_144NS : IFG_96NS);
    mod16(PLA, PLA_MAC_PWR_CTRL4, TX10MIDLE_EN, half ? 0 : TX10MIDLE_EN);

    mod16(PLA, PLA_FMC, FMC_FCR_MCU_EN, 0);
    mod16(PLA, PLA_FMC, 0, FMC_FCR_MCU_EN);
    mod8(PLA, PLA_CR, 0, CR_RE | CR_TE);
    rxdy_gated_en(FALSE);

    /* All multicast is let through here; nic.c filters it. */
    memset(all, 0xFF, sizeof all);
    ocp_write(PLA, PLA_MAR, BYTE_EN_DWORD, sizeof all, all);
    mod32(PLA, PLA_RCR, RCR_ACPT_ALL, RCR_APM | RCR_AB | RCR_AM);
}

void chip_disable(void)                     /* rtl8153_disable(), rtl_disable() */
{
    int i;
    r8153_aldps_en(FALSE);
    mod32(PLA, PLA_RCR, RCR_ACPT_ALL, 0);
    usb_stop_tx();
    rxdy_gated_en(TRUE);
    /* After a transfer error nobody empties the FIFO, and the reset below will. */
    for (i = 0; i < 1000 && usb_regs_ok() && !usb_io_failed(); i++) {
        if ((read8(PLA, PLA_OOB_CTRL) & FIFO_EMPTY) == FIFO_EMPTY) break;
        Sleep(1);
    }
    for (i = 0; i < 1000 && usb_regs_ok(); i++) {
        if (read16(PLA, PLA_TCR0) & TCR0_TX_EMPTY) break;
        Sleep(1);
    }
    usb_stop_rx();
    rtl8152_nic_reset();
    rtl_reset_bmu();
    r8153_aldps_en(TRUE);
}
