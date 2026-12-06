/*
 * Bare-metal DSI bring-up for kagura (MSM8996 / DSI 6G + 14nm PHY).
 *
 * REWRITTEN 2026-11-19 after auditing the hardware-proven Sony Xperia XZs
 * (keyaki, same MSM8996 / same 14nm DSI PHY / same 1080x1920 command-mode
 * panel) port at https://github.com/lechaukha12/xnu-xzs.
 *
 * THE BUG THIS FIXES
 * ------------------
 * The previous version took its register offsets from mainline
 * drivers/gpu/drm/msm/registers/display/dsi.xml, which is shifted by -4
 * against the real MSM8996 DSI map.  CTRL/STATUS/TRIG/DMA/CLK writes all
 * landed on the register before the intended one, so the controller was
 * never actually programmed: CTRL was written to the read-only HW_VERSION
 * register, and "STATUS0" was really reading CTRL (0x1f5, the value the
 * bootloader had left there).  Verified map (downstream msm-3.18):
 *
 *   HW_VERSION 0x000  CTRL 0x004  STATUS 0x008  FIFO_STATUS 0x00c
 *   CMD_DMA_CTRL 0x03c  DMA_CMD_OFFSET 0x048  DMA_CMD_LEN 0x04c
 *   ACK_ERR_STATUS 0x068  TRIG_CTRL 0x084  SW_TRIGGER 0x090
 *   LANE_STATUS 0x0a8  LANE_CTRL 0x0ac  TIMEOUT_STATUS 0x0c0
 *   PHY_RESET 0x12c  INT_CTRL 0x110  SOFT_RESET 0x118  CLK_CTRL 0x11c
 *   CLK_STATUS 0x120
 *
 * Two transmit paths:
 *   - commands: CPU-loaded Test Pattern Generator DMA FIFO (no memory DMA,
 *     therefore no MDSS SMMU dependency at all);
 *   - pixels:   command-DMA from physical memory (SMMU is bypassed, sCR0
 *     bit 0 clear / bit 1 set = global bypass).
 */
#include <stdint.h>
#include "dsi.h"
#include "plog.h"

#define DSI_BASE	0x00994000UL
#define PHY_CMN		0x00994400UL
#define PHY_PLL		0x00994800UL
#define MMCC_BASE	0x008c0000UL

/* ---- DSI controller registers (downstream msm-3.18 msm8996 map) ---- */
#define DSI_HW_VERSION		0x000
#define DSI_CTRL		0x004
#define DSI_STATUS		0x008
#define DSI_FIFO_STATUS		0x00c
#define DSI_CMD_DMA_CTRL	0x03c
#define DSI_DMA_CMD_OFFSET	0x048
#define DSI_DMA_CMD_LENGTH	0x04c
#define DSI_DMA_FIFO_CTRL	0x050
#define DSI_ACK_ERR_STATUS	0x068
#define DSI_TRIG_CTRL		0x084
#define DSI_CMD_MDP_CTRL	0x040	/* command-mode MDP stream */
#define DSI_CMD_DCS_CTRL	0x044
#define DSI_STREAM0_CTRL	0x058
#define DSI_STREAM0_TOTAL	0x05c
#define DSI_CMD_MDP_CTRL2	0x1b8
#define DSI_SW_TRIGGER		0x090
#define DSI_LANE_STATUS		0x0a8
#define DSI_LANE_CTRL		0x0ac
#define DSI_TIMEOUT_STATUS	0x0c0
#define DSI_PHY_RESET		0x12c
#define DSI_INT_CTRL		0x110
#define DSI_SOFT_RESET		0x118
#define DSI_CLK_CTRL		0x11c
#define DSI_CLK_STATUS		0x120
#define DSI_TPG_CTRL		0x15c
#define DSI_TPG_DMA_INIT	0x17c
#define DSI_TPG_FIFO_RESET	0x1ec

/* CMD_MODE_DMA_CTRL bits */
#define DMA_CTRL_LOW_POWER	(1U << 26)
#define DMA_CTRL_EMBEDDED	(1U << 28)

/* CTRL bits (value the Sony bootloader leaves in place: 0x1f5) */
#define CTRL_GOOD		0x000001f5U	/* en|cmd|lane0-3|clk */
#define CLK_CTRL_GOOD		0x0000023fU	/* all branch clocks requested */

/* INT_CTRL */
#define INT_DMA_DONE		(1U << 0)	/* W1C */
#define INT_DMA_DONE_MASK	(1U << 1)

/* DSI data types */
#define DT_GENERIC_LONG		0x29
#define DT_DCS_LONG		0x39

#define PKT_MAX			40000U
static uint8_t pktbuf[PKT_MAX + 8] __attribute__((aligned(64)));

/* ---- helpers ---- */

static inline void wr8(uintptr_t a, uint8_t v)  { *(volatile uint8_t *)a = v; }
static inline uint8_t rd8(uintptr_t a)          { return *(volatile uint8_t *)a; }
static inline void wr32(uintptr_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
static inline uint32_t rd32(uintptr_t a)        { return *(volatile uint32_t *)a; }
static inline void dsb(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static inline void isb(void) { __asm__ volatile("isb" ::: "memory"); }

static uint64_t ticks(void)
{
	uint64_t v;
	__asm__ volatile("mrs %0, cntpct_el0" : "=r"(v));
	return v;
}

static uint64_t tick_hz(void)
{
	uint64_t v;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
	return v;
}

static void udelay(unsigned us)
{
	uint64_t end = ticks() + tick_hz() / 1000000U * us;
	while (ticks() < end)
		;
}

static void mdelay(unsigned ms) { udelay(ms * 1000U); }

static void stage(const char *s)
{
	plog_str("DSI ");
	plog_str(s);
	plog_str("\n");
	plog_commit();
}

/* ---- PHY + PLL + clock write table --------------------------------------
 *
 * 68 writes, byte-for-byte the sequence verified on physical MSM8996
 * silicon by the XZs port (xzs_d8m3_data.h).  Same SoC family, same 14nm
 * DSI PHY, same panel timing (bitrate 715609344, dec_start 0x5d,
 * div_frac 0x710cb - all confirmed equal to our own computed values).
 */
struct dsi_wr {
	uint32_t addr;
	uint32_t val;
};

static const struct dsi_wr phy_table[] = {
	{ 0x00994564u, 0x0000001du },	/* data lane 0 LDO bias */
	{ 0x009945e4u, 0x0000001du },	/* data lane 1 LDO bias */
	{ 0x00994664u, 0x0000001du },	/* data lane 2 LDO bias */
	{ 0x009946e4u, 0x0000001du },	/* data lane 3 LDO bias */
	{ 0x00994764u, 0x0000001du },	/* clock lane LDO bias */
	{ 0x0099412cu, 0x00000001u },	/* assert PHY soft reset */
	{ 0x0099412cu, 0x00000000u },	/* deassert PHY soft reset */
	{ 0x0099444cu, 0x0000001cu },	/* PHY CMN LDO control */
	{ 0x00994448u, 0x00000000u },	/* clear ext clk override */
	{ 0x00994800u, 0x00000004u },	/* sysclk enable & reset */
	{ 0x00994804u, 0x00000004u },	/* enable Tx clock channels */
	{ 0x00994810u, 0x00000007u },	/* reset SM control 3 */
	{ 0x00994828u, 0x00000000u },	/* reset SM counter initial */
	{ 0x0099482cu, 0x00000030u },	/* PLL backup control */
	{ 0x00994830u, 0x00000020u },	/* kvco divider ref 1 */
	{ 0x0099483cu, 0x00000005u },	/* lock cmp low / kvco ref 2 */
	{ 0x00994840u, 0x0000005fu },	/* lock cmp high / kvco div ref 1 */
	{ 0x00994844u, 0x00000000u },	/* lock cmp upper / kvco div ref 2 */
	{ 0x00994848u, 0x0000003cu },	/* kvco count 1 */
	{ 0x0099484cu, 0x00000000u },	/* kvco count 2 */
	{ 0x0099486cu, 0x0000005fu },	/* VCO divider ref 1 */
	{ 0x00994870u, 0x00000000u },	/* VCO divider ref 2 */
	{ 0x00994874u, 0x00000081u },	/* VCO count 1 (0x381) */
	{ 0x00994878u, 0x00000003u },	/* VCO count 2 */
	{ 0x0099487cu, 0x00000058u },	/* lock cmp byte 0 (0x958) */
	{ 0x00994880u, 0x00000009u },	/* lock cmp byte 1 */
	{ 0x00994884u, 0x00000000u },	/* lock cmp byte 2 */
	{ 0x00994888u, 0x00000002u },	/* PLL lock cmp config */
	{ 0x00994890u, 0x0000005du },	/* integer decimation start (93) */
	{ 0x00994894u, 0x00000000u },	/* SSC disable */
	{ 0x00994898u, 0x00000000u },	/* SSC adj period 1 */
	{ 0x0099489cu, 0x00000000u },	/* SSC adj period 2 */
	{ 0x009948a0u, 0x00000000u },	/* SSC period 1 */
	{ 0x009948a4u, 0x00000000u },	/* SSC period 2 */
	{ 0x009948a8u, 0x00000000u },	/* SSC step size 1 */
	{ 0x009948acu, 0x00000000u },	/* SSC step size 2 */
	{ 0x009948b4u, 0x000000cbu },	/* frac start byte 0 (0x710cb) */
	{ 0x009948b8u, 0x00000010u },	/* frac start byte 1 */
	{ 0x009948bcu, 0x00000007u },	/* frac start byte 2 */
	{ 0x009948c0u, 0x00000001u },	/* calibration config 4 */
	{ 0x009948c4u, 0x00000012u },	/* calibration config 5 */
	{ 0x009948e8u, 0x00000010u },	/* calibration config 6 */
	{ 0x009948f0u, 0x00000009u },	/* calibration config 7 */
	{ 0x009948f4u, 0x00000000u },	/* calibration config 8 */
	{ 0x009948f8u, 0x00000000u },	/* calibration config 9 */
	{ 0x009948fcu, 0x00000024u },	/* calibration config 10 */
	{ 0x00994900u, 0x0000001bu },	/* calibration config 11 */
	{ 0x00994904u, 0x00000003u },	/* efuse config 1 */
	{ 0x00994410u, 0x00000032u },	/* CMN_CLK_CFG0 n2div=3 n1div=2 */
	{ 0x00994414u, 0x00000001u },	/* PHY common control 1 */
	{ 0x0099441cu, 0x000000ffu },	/* PHY common control 2 */
	{ 0x00994420u, 0x00000000u },	/* PHY common control 3 */
	{ 0x0099485cu, 0x00000010u },	/* common PLL output buffer enable */
	{ 0x00994448u, 0x00000001u },	/* PLL clock generation kick */
	{ 0x008c2124u, 0x00000100u },	/* byte0 RCG <- DSI0 PLL byte */
	{ 0x008c2120u, 0x00000001u },	/* byte0 RCG update */
	{ 0x008c233cu, 0x00000001u },	/* enable mdss_byte0_clk */
	{ 0x008c2004u, 0x00000100u },	/* pclk0 RCG <- DSI0 PLL pixel */
	{ 0x008c2000u, 0x00000001u },	/* pclk0 RCG update */
	{ 0x008c2314u, 0x00000001u },	/* enable mdss_pclk0_clk */
	{ 0x008c2164u, 0x00000000u },	/* esc0 RCG <- XO */
	{ 0x008c2160u, 0x00000001u },	/* esc0 RCG update */
	{ 0x008c2344u, 0x00000001u },	/* enable mdss_esc0_clk */
	{ 0x00994440u, 0x000006ffu },	/* data lane 0 drive strength */
	{ 0x009944c0u, 0x000006ffu },	/* data lane 1 drive strength */
	{ 0x00994540u, 0x000006ffu },	/* data lane 2 drive strength */
	{ 0x009945c0u, 0x000006ffu },	/* data lane 3 drive strength */
	{ 0x00994640u, 0x000000ffu },	/* clock lane drive strength */
};

/* Program an MMCC root-generator: CFG then CMD update, poll for completion. */
static int rcg_update(uint32_t cmd_addr, uint32_t cfg_addr, uint32_t cfg)
{
	uint64_t end;

	wr32(cfg_addr, cfg);
	dsb();
	wr32(cmd_addr, 1);
	dsb();
	end = ticks() + tick_hz() / 100U;	/* 10 ms */
	while (rd32(cmd_addr) & 1U) {
		if (ticks() > end)
			return -1;
	}
	return 0;
}

/* byte0 <- DSI0 PLL byte, pclk0 <- DSI0 PLL pixel, esc0 <- XO.
 * Must run even when the link looks alive: the bootloader gates these off
 * when it hands over, and without the byte/DSI clock the DMA can never
 * drain (STATUS stays DMA_BUSY, CLK_STATUS loses bit 4/5). */
static void clk_enable(void)
{
	int err = 0;

	err |= rcg_update(0x008c2120u, 0x008c2124u, 0x00000100u);
	wr32(0x008c233cu, 1);
	dsb();
	err |= rcg_update(0x008c2000u, 0x008c2004u, 0x00000100u);
	wr32(0x008c2314u, 1);
	dsb();
	err |= rcg_update(0x008c2160u, 0x008c2164u, 0x00000000u);
	wr32(0x008c2344u, 1);
	dsb();
	udelay(200);
	plog_hex("clk rcg err", (uint64_t)(unsigned)err);
	plog_hex("byte0 cbcr", rd32(0x008c233cu));
	plog_hex("pclk0 cbcr", rd32(0x008c2314u));
	plog_hex("esc0 cbcr", rd32(0x008c2344u));
	plog_hex("CLK_STATUS post clk", rd32(DSI_BASE + DSI_CLK_STATUS));
	plog_commit();
}

static int apply_phy_table(void)
{
	for (unsigned i = 0; i < sizeof(phy_table) / sizeof(phy_table[0]); i++)
		wr32(phy_table[i].addr, phy_table[i].val);
	dsb();
	return 0;
}

/* ---- packet encoding ----------------------------------------------------
 * MSM CMD-DMA descriptor: [0..1] word count, [2] data type,
 * [3] bit7 last | bit6 long, [4..] payload, padded to 4 bytes with 0xff.
 */
static unsigned make_packet(uint8_t dt, const uint8_t *p, unsigned len)
{
	unsigned total, pad, i;

	if (len > PKT_MAX - 4)
		len = PKT_MAX - 4;
	pktbuf[0] = len & 0xffU;
	pktbuf[1] = (len >> 8) & 0xffU;
	pktbuf[2] = dt & 0x3fU;
	pktbuf[3] = 0xc0U;	/* last | long */
	if (p != pktbuf + 4)
		for (i = 0; i < len; i++)
			pktbuf[4 + i] = p[i];
	total = 4 + len;
	pad = (-total) & 3U;
	for (i = 0; i < pad; i++)
		pktbuf[total + i] = 0xffU;
	return total + pad;
}

/* ---- command transmit via the TPG DMA FIFO (no memory DMA) ---- */
/* Load an encoded packet into the TPG FIFO and let the DSI engine shift it
 * out.  This is the path hardware-proven on this SoC: no memory DMA, no
 * DMA_CMD_OFFSET, no SMMU involvement. */
static int tpg_submit(unsigned n)
{
	unsigned i;
	uint32_t v;

	wr32(DSI_BASE + DSI_TRIG_CTRL, rd32(DSI_BASE + DSI_TRIG_CTRL) | 4U);
	v = rd32(DSI_BASE + DSI_CLK_CTRL);
	wr32(DSI_BASE + DSI_CLK_CTRL,
	     v | (1U << 8) | (1U << 9) | (1U << 11) | (1U << 21));

	wr32(DSI_BASE + DSI_TPG_CTRL, 0);
	wr32(DSI_BASE + DSI_TPG_FIFO_RESET, 1);
	udelay(5);
	wr32(DSI_BASE + DSI_TPG_FIFO_RESET, 0);
	wr32(DSI_BASE + DSI_TPG_CTRL, (1U << 1) | (1U << 2) | (0x3U << 16));
	for (i = 0; i < n; i += 4) {
		uint32_t w = (uint32_t)pktbuf[i] |
			     ((uint32_t)pktbuf[i + 1] << 8) |
			     ((uint32_t)pktbuf[i + 2] << 16) |
			     ((uint32_t)pktbuf[i + 3] << 24);
		wr32(DSI_BASE + DSI_TPG_DMA_INIT, w);
	}
	if (((n / 4) & 1) != 0)
		wr32(DSI_BASE + DSI_TPG_DMA_INIT, 0);

	wr32(DSI_BASE + DSI_CMD_DMA_CTRL,
	     DMA_CTRL_EMBEDDED | DMA_CTRL_LOW_POWER);
	wr32(DSI_BASE + DSI_DMA_CMD_LENGTH, n & 0x00ffffffU);
	v = rd32(DSI_BASE + DSI_INT_CTRL);
	wr32(DSI_BASE + DSI_INT_CTRL, v | INT_DMA_DONE_MASK | INT_DMA_DONE);
	dsb();
	isb();
	wr32(DSI_BASE + DSI_SW_TRIGGER, 1);

	{
		uint64_t end = ticks() + tick_hz() / 5U;	/* 200 ms */
		while (!(rd32(DSI_BASE + DSI_INT_CTRL) & INT_DMA_DONE)) {
			if (ticks() > end) {
				plog_hex("dma timeout int", rd32(DSI_BASE + DSI_INT_CTRL));
				plog_hex("dma timeout status", rd32(DSI_BASE + DSI_STATUS));
				plog_hex("dma timeout clkst", rd32(DSI_BASE + DSI_CLK_STATUS));
				wr32(DSI_BASE + DSI_ACK_ERR_STATUS, 0xffffffffU);
				wr32(DSI_BASE + DSI_TIMEOUT_STATUS, 0xffffffffU);
				return -1;
			}
		}
	}
	wr32(DSI_BASE + DSI_INT_CTRL, INT_DMA_DONE);	/* W1C */
	return 0;
}

static int send_cmd(uint8_t dtype, const uint8_t *payload, unsigned len,
		    unsigned wait_ms)
{
	unsigned n = make_packet(dtype, payload, len);

	if (tpg_submit(n))
		return -1;
	if (wait_ms)
		mdelay(wait_ms);
	return 0;
}

/* Sony kagura / keyaki panel on-command stream from the stock DTB.
 * dtype, last, vc, ack, post-wait ms, big-endian payload length, payload. */
static const uint8_t panel_on[] = {
	0x29,0x01,0,0,0,0,0x02, 0xb0,0x00,
	0x29,0x01,0,0,0,0,0x02, 0xd6,0x01,
	0x29,0x01,0,0,0,0,0x03, 0xc4,0x70,0x22,
	0x29,0x01,0,0,0,0,0x15, 0xc6,0x53,0x2e,0x2e,0x05,0x45,0x00,0x00,0x00,0x00,0x00,0x00,0x42,0x0f,0x00,0x00,0x00,0x00,0x04,0x10,0x06,
	0x29,0x01,0,0,0,0,0x0e, 0xec,0x64,0xdc,0xec,0x3b,0x52,0x00,0x0b,0x0b,0x13,0x15,0x68,0x0b,0xb5,
	0x29,0x01,0,0,0,0,0x02, 0xb0,0x03,
	0x39,0x01,0,0,0,0,0x02, 0x35,0x00,
	0x39,0x01,0,0,0,0,0x02, 0x36,0x00,
	0x39,0x01,0,0,0,0,0x02, 0x3a,0x77,
	0x39,0x01,0,0,0,0,0x05, 0x2a,0x00,0x00,0x04,0x37,
	0x39,0x01,0,0,0,0,0x05, 0x2b,0x00,0x00,0x07,0x7f,
	0x39,0x01,0,0,0,0,0x03, 0x44,0x00,0x00,
	0x39,0x01,0,0,0x78,0x00,0x01, 0x11,
};

/* TLMM GPIO 8 = panel reset (active low), Sony somc,pw-on-rst-seq. */
#define TLMM_BASE	0x01010000UL
#define GPIO8_CTL	(TLMM_BASE + 8U * 0x1000U)
#define GPIO8_IO	(GPIO8_CTL + 4U)

static void panel_reset(void)
{
	uint32_t v = rd32(GPIO8_CTL);

	stage("panel reset");
	v |= 1U << 9;
	v &= ~(7U << 2);
	wr32(GPIO8_CTL, v); dsb();
	wr32(GPIO8_IO, 0); dsb(); mdelay(10);
	wr32(GPIO8_IO, 2); dsb(); mdelay(10);
	wr32(GPIO8_IO, 0); dsb(); mdelay(1);
	wr32(GPIO8_IO, 2); dsb(); mdelay(10);
	plog_hex("GPIO8 ctl", rd32(GPIO8_CTL));
}

static int panel_init(void)
{
	const uint8_t *p = panel_on;
	unsigned left = sizeof(panel_on);
	unsigned ncmd = 0;

	while (left >= 7) {
		unsigned dtype = p[0];
		unsigned wait = p[4];
		unsigned dlen = ((unsigned)p[5] << 8) | p[6];

		if (dlen == 0 || dlen > left - 7)
			break;
		plog_hex("cmd meta", ((uint64_t)dtype << 48) |
			 ((uint64_t)wait << 32) | dlen);
		if (send_cmd((uint8_t)dtype, p + 7, dlen, wait)) {
			plog_hex("cmd failed at", ncmd);
			return -1;
		}
		ncmd++;
		p += 7 + dlen;
		left -= 7 + dlen;
	}
	plog_hex("panel cmds sent", ncmd);
	plog_hex("panel bytes left", left);
	{
		static const uint8_t display_on[] = { 0x29 };
		if (send_cmd(DT_DCS_LONG, display_on, 1, 20))
			return -1;
	}
	stage("panel init done");
	return 0;
}

/* ---- splash source ------------------------------------------------------ */
#define FB_BASE		0x83401000UL	/* shim framebuffer, stride-correct rows */
#define FB_STRIDE	4352U		/* 1080 px * 4 + 32 bytes padding */

/* ---- MDSS / MDP5 -------------------------------------------------------
 * The Xperia XZ and the Xperia XZs are the same MSM8996 with the same
 * command-mode panel, so every address and value below is copied verbatim
 * from the hardware-proven XZs port (xnu-xzs, D8-M8).  They are not
 * derived - do not "correct" one.
 */
#define MDP_BASE		0x00900000UL
#define MDP_DISP_INTF_SEL	(MDP_BASE + 0x1004U)
#define MDP_INTR_STATUS		(MDP_BASE + 0x1014U)
#define MDP_INTR_CLEAR		(MDP_BASE + 0x1018U)
#define CTL0_LAYER_0		(MDP_BASE + 0x2000U)
#define CTL0_TOP		(MDP_BASE + 0x2014U)
#define CTL0_FLUSH		(MDP_BASE + 0x2018U)
#define CTL0_START		(MDP_BASE + 0x201cU)
#define INTF1_PANEL_FMT		(MDP_BASE + 0x6b890U)

#define RGB0_BASE		(MDP_BASE + 0x15000U)	/* SSPP, not the DMA pipe */
#define RGB0_SRC_SIZE		(RGB0_BASE + 0x000U)
#define RGB0_SRC_IMG_SIZE	(RGB0_BASE + 0x004U)
#define RGB0_SRC_XY		(RGB0_BASE + 0x008U)
#define RGB0_OUT_SIZE		(RGB0_BASE + 0x00cU)
#define RGB0_OUT_XY		(RGB0_BASE + 0x010U)
#define RGB0_SRC0_ADDR		(RGB0_BASE + 0x014U)
#define RGB0_SRC_YSTRIDE0	(RGB0_BASE + 0x024U)
#define RGB0_SRC_FORMAT		(RGB0_BASE + 0x030U)
#define RGB0_SRC_UNPACK		(RGB0_BASE + 0x034U)
#define RGB0_SRC_OP_MODE	(RGB0_BASE + 0x038U)
#define RGB0_FETCH_CONFIG	(RGB0_BASE + 0x048U)
#define RGB0_FIFO_WM0		(RGB0_BASE + 0x050U)
#define RGB0_FIFO_WM1		(RGB0_BASE + 0x054U)
#define RGB0_FIFO_WM2		(RGB0_BASE + 0x058U)
#define RGB0_DANGER_LUT		(RGB0_BASE + 0x060U)
#define RGB0_SAFE_LUT		(RGB0_BASE + 0x064U)
#define RGB0_CREQ_LUT		(RGB0_BASE + 0x068U)
#define RGB0_QOS_CTRL		(RGB0_BASE + 0x06cU)
#define RGB0_DECIMATION		(RGB0_BASE + 0x070U)
#define RGB0_PE_C0_LR		(RGB0_BASE + 0x100U)
#define RGB0_PE_C0_TB		(RGB0_BASE + 0x104U)
#define RGB0_PE_C0_REQ		(RGB0_BASE + 0x108U)
#define RGB0_PE_C1C2_LR		(RGB0_BASE + 0x110U)
#define RGB0_PE_C1C2_TB		(RGB0_BASE + 0x114U)
#define RGB0_PE_C1C2_REQ	(RGB0_BASE + 0x118U)
#define RGB0_PE_C3_LR		(RGB0_BASE + 0x120U)
#define RGB0_PE_C3_TB		(RGB0_BASE + 0x124U)
#define RGB0_PE_C3_REQ		(RGB0_BASE + 0x128U)
#define RGB0_EXT_134		(RGB0_BASE + 0x134U)
#define RGB0_EXT_138		(RGB0_BASE + 0x138U)
#define RGB0_QSEED2_CFG		(RGB0_BASE + 0x204U)
#define RGB0_QSEED2_C03X	(RGB0_BASE + 0x210U)
#define RGB0_QSEED2_C03Y	(RGB0_BASE + 0x214U)
#define RGB0_QSEED2_C12X	(RGB0_BASE + 0x218U)
#define RGB0_QSEED2_C12Y	(RGB0_BASE + 0x21cU)
#define RGB0_CURR_SRC0		(RGB0_BASE + 0x0a4U)	/* readback */

#define LM0_BASE		(MDP_BASE + 0x45000U)
#define LM0_OP_MODE		(LM0_BASE + 0x000U)
#define LM0_OUT_SIZE		(LM0_BASE + 0x004U)
#define LM0_BORDER_COLOR0	(LM0_BASE + 0x008U)
#define LM0_BORDER_COLOR1	(LM0_BASE + 0x00cU)
#define LM0_BLEND0_OP		(LM0_BASE + 0x020U)
#define LM0_BLEND0_ALPHA	(LM0_BASE + 0x024U)
#define LM0_BLEND1_OP		(LM0_BASE + 0x050U)
#define LM0_BLEND1_ALPHA	(LM0_BASE + 0x054U)
#define LM0_BLEND2_OP		(LM0_BASE + 0x080U)
#define LM0_BLEND2_ALPHA	(LM0_BASE + 0x084U)
#define LM0_BLEND3_OP		(LM0_BASE + 0x0b0U)
#define LM0_BLEND3_ALPHA	(LM0_BASE + 0x0b4U)

#define PP0_BASE		(MDP_BASE + 0x71000U)
#define PP0_TEAR_CHECK_EN	(PP0_BASE + 0x000U)
#define PP0_SYNC_CFG_VSYNC	(PP0_BASE + 0x004U)
#define PP0_SYNC_CFG_HGHT	(PP0_BASE + 0x008U)
#define PP0_SYNC_WRCOUNT	(PP0_BASE + 0x00cU)
#define PP0_VSYNC_INIT_VAL	(PP0_BASE + 0x010U)
#define PP0_SYNC_THRESH		(PP0_BASE + 0x018U)
#define PP0_START_POS		(PP0_BASE + 0x01cU)
#define PP0_RD_PTR_IRQ		(PP0_BASE + 0x020U)
#define PP0_WR_PTR_IRQ		(PP0_BASE + 0x024U)
#define PP0_AUTOREFRESH		(PP0_BASE + 0x030U)

/* CTL / interrupt bits */
#define PP0_DONE_INTR		(1U << 8)	/* PP_0_DONE, W1C */
#define CTL_FLUSH_CFG		0x00020048U	/* CTL_TOP | LM0 | RGB0 */
#define CTL_START_GO		0x00000001U
#define PP0_AUTOREFRESH_ON	0x80000001U

/* ---- MDP5 scanout of the splash framebuffer -----------------------------
 *
 * Register values taken from the hardware-proven Xperia XZs port
 * (xnu-xzs: D8-M8 dry-run STEP 01..22 plus the RGB0 / LM0 / PP0 blocks),
 * same MSM8996 MDSS.  Command-mode panel, so the path is
 *   RGB0 (SSPP) -> LM0 -> INTF1 -> DSI0 CMD-MDP -> panel GRAM
 * The panel then refreshes itself from its own GRAM; no DSI DMA of pixels.
 */
struct mdp_reg {
	uintptr_t addr;
	uint32_t val;
};

/* Written in this exact order before the kickoff. */
static const struct mdp_reg mdp_cfg[] = {
	{ MDP_DISP_INTF_SEL, 0x00000100U },	/* route INTF1 */

	/* RGB0 source pipe: 1080x1920, stride 0x1100 = 4352 */
	{ RGB0_SRC_SIZE,            0x07800438U },
	{ RGB0_SRC_IMG_SIZE,        0x07800438U },
	{ RGB0_SRC_XY,              0x00000000U },
	{ RGB0_OUT_SIZE,            0x07800438U },
	{ RGB0_OUT_XY,              0x00000000U },
	{ RGB0_SRC0_ADDR,           FB_BASE },
	{ RGB0_SRC_YSTRIDE0,        0x00001100U },
	{ RGB0_SRC_FORMAT,          0x000236ffU },
	{ RGB0_SRC_UNPACK,          0x03010002U },
	{ RGB0_SRC_OP_MODE,         0x80000000U },
	{ RGB0_FETCH_CONFIG,        0x00080087U },
	{ RGB0_FIFO_WM0,            0x0000ffffU },
	{ RGB0_FIFO_WM1,            0x0000ffffU },
	{ RGB0_FIFO_WM2,            0x0000ffffU },
	{ RGB0_DANGER_LUT,          0x0000ffffU },
	{ RGB0_SAFE_LUT,            0x0000fff0U },
	{ RGB0_CREQ_LUT,            0x00112233U },
	{ RGB0_QOS_CTRL,            0x00000001U },
	{ RGB0_DECIMATION,          0x00000000U },
	{ RGB0_PE_C0_LR,            0x00000000U },
	{ RGB0_PE_C0_TB,            0x00000000U },
	{ RGB0_PE_C0_REQ,           0x07800438U },
	{ RGB0_PE_C1C2_LR,          0x00000000U },
	{ RGB0_PE_C1C2_TB,          0x00000000U },
	{ RGB0_PE_C1C2_REQ,         0x07800438U },
	{ RGB0_PE_C3_LR,            0x00000000U },
	{ RGB0_PE_C3_TB,            0x00000000U },
	{ RGB0_PE_C3_REQ,           0x07800438U },
	{ RGB0_EXT_134,             0x00000009U },
	{ RGB0_EXT_138,             0x80000000U },
	{ RGB0_QSEED2_CFG,          0x00000000U },
	{ RGB0_QSEED2_C03X,         0x00200000U },
	{ RGB0_QSEED2_C03Y,         0x00200000U },
	{ RGB0_QSEED2_C12X,         0x00200000U },
	{ RGB0_QSEED2_C12Y,         0x00200000U },

	/* LM0: single layer, no blending */
	{ LM0_OP_MODE,              0x00000000U },
	{ LM0_OUT_SIZE,             0x07800438U },
	{ LM0_BORDER_COLOR0,        0x00000000U },
	{ LM0_BORDER_COLOR1,        0x00000000U },
	{ LM0_BLEND0_OP,            0x00000100U },
	{ LM0_BLEND0_ALPHA,         0x000000ffU },
	{ LM0_BLEND1_OP,            0x00000100U },
	{ LM0_BLEND1_ALPHA,         0x000000ffU },
	{ LM0_BLEND2_OP,            0x00000100U },
	{ LM0_BLEND2_ALPHA,         0x000000ffU },
	{ LM0_BLEND3_OP,            0x00000100U },
	{ LM0_BLEND3_ALPHA,         0x000000ffU },

	/* PP0: internal vsync timing, so no external TE is needed */
	{ PP0_TEAR_CHECK_EN,        0x00000000U },
	{ PP0_SYNC_CFG_VSYNC,       0x00180093U },
	{ PP0_SYNC_CFG_HGHT,        0x0000fff0U },
	{ PP0_VSYNC_INIT_VAL,       0x00000780U },
	{ PP0_START_POS,            0x00000780U },
	{ PP0_RD_PTR_IRQ,           0x00000781U },
	{ PP0_SYNC_THRESH,          0x00040004U },
	{ PP0_SYNC_WRCOUNT,         0x00000785U },
	{ PP0_WR_PTR_IRQ,           0x00000000U },
	{ PP0_TEAR_CHECK_EN,        0x00000001U },

	/* DSI0: command-mode MDP stream, pixels come from the pipe above */
	{ DSI_BASE + DSI_CMD_MDP_CTRL,  0x00000008U },
	{ DSI_BASE + DSI_CMD_DCS_CTRL,  0x00013c2cU },
	{ DSI_BASE + DSI_CMD_MDP_CTRL2,  0x00010006U },
	{ DSI_BASE + DSI_STREAM0_CTRL,  0x0ca90039U },
	{ DSI_BASE + DSI_STREAM0_TOTAL,  0x07800438U },
	{ DSI_BASE + DSI_TRIG_CTRL,  0x80000004U },

	/* CTL0: layer 0 -> LM0, LM0 -> INTF1 */
	{ INTF1_PANEL_FMT,          0x0000213fU },
	{ CTL0_LAYER_0,             0x00000200U },
	{ CTL0_TOP,                 0x00020020U },
};

static void mdp_write_all(const struct mdp_reg *t, unsigned n)
{
	unsigned i;

	for (i = 0; i < n; i++)
		wr32(t[i].addr, t[i].val);
}

/* ---- MDP5 scanout of the splash framebuffer -----------------------------
 *
 * The panel is command mode: it holds whatever last landed in its own GRAM,
 * so the bootloader logo stays until MDSS pushes a new frame.  Path:
 *   RGB0 (SSPP) -> LM0 -> INTF1 -> DSI0 CMD-MDP -> panel GRAM
 * PP0 then refreshes the panel from the same registers on the internal
 * vsync generator, so the image stays up with no help from the host.
 */
static void mdp_scanout(void)
{
	uint64_t end;

	stage("mdp setup");
	mdp_write_all(mdp_cfg, sizeof(mdp_cfg) / sizeof(mdp_cfg[0]));
	dsb();
	plog_hex("ctl flush pre", rd32(CTL0_FLUSH));
	plog_commit();

	wr32(CTL0_FLUSH, CTL_FLUSH_CFG);
	dsb();
	wr32(CTL0_START, CTL_START_GO);
	dsb();

	plog_hex("mdp intr pre", rd32(MDP_INTR_STATUS));
	plog_commit();
	end = ticks() + tick_hz() / 10U;	/* 100 ms */
	while (!(rd32(MDP_INTR_STATUS) & PP0_DONE_INTR)) {
		if (ticks() > end) {
			plog_hex("mdp intr timeout", rd32(MDP_INTR_STATUS));
			break;
		}
	}
	wr32(MDP_INTR_CLEAR, PP0_DONE_INTR);

	wr32(PP0_AUTOREFRESH, PP0_AUTOREFRESH_ON);
	mdelay(60);

	plog_hex("mdp intr post", rd32(MDP_INTR_STATUS));
	plog_hex("ctl_start", rd32(CTL0_START));
	plog_hex("pp_tearcheck", rd32(PP0_TEAR_CHECK_EN));
	plog_hex("pp_autorefresh", rd32(PP0_AUTOREFRESH));
	plog_hex("rgb0_cur_src", rd32(RGB0_CURR_SRC0));
	plog_hex("dsi_status", rd32(DSI_BASE + DSI_STATUS));
	plog_hex("dsi_cmd_mdp", rd32(DSI_BASE + DSI_CMD_MDP_CTRL));
	plog_commit();
	stage("mdp started");
}

/* ---- main entry ---- */

int dsi_bringup(void)
{
	uint32_t ctrl, clkst, clkctl, pll;
	int inherited;

	/* One clean run: no reset may land in the middle of the scanout. */
	shim_cancel_watchdog();
	plog_str("watchdog cancelled\n");
	plog_commit();

	/* Power on the MDSS domain if the bootloader left it collapsed.
	 * Without this, DSI register reads hang the interconnect. */
	{
		uint32_t gdscr = rd32(MMCC_BASE + 0x2304);
		plog_hex("mdss gdscr pre", gdscr);
		plog_commit();
		if (!(gdscr & 0x80000000U)) {	/* GDSC_PWR_ON */
			plog_str("mdss domain off: powering on\n");
			plog_commit();
			/* Clear software collapse bit (bit 0) to allow power on. */
			wr32(MMCC_BASE + 0x2304, gdscr & ~0x1U);	/* GDSC_COLLAPSE */
			for (int i = 0; i < 1000000; i++) {
				if (rd32(MMCC_BASE + 0x2304) & 0x80000000U) {
					break;
				}
			}
			gdscr = rd32(MMCC_BASE + 0x2304);
			plog_hex("mdss gdscr post", gdscr);
			plog_commit();
		}
	}

	stage("live state");
	plog_hex("HW version", rd32(DSI_BASE + DSI_HW_VERSION));
	plog_commit();
	ctrl = rd32(DSI_BASE + DSI_CTRL);
	plog_hex("CTRL", ctrl);
	plog_commit();
	clkctl = rd32(DSI_BASE + DSI_CLK_CTRL);
	plog_hex("CLK_CTRL", clkctl);
	plog_commit();
	clkst = rd32(DSI_BASE + DSI_CLK_STATUS);
	plog_hex("CLK_STATUS", clkst);
	plog_commit();
	plog_hex("STATUS", rd32(DSI_BASE + DSI_STATUS));
	plog_commit();
	plog_hex("FIFO_STATUS", rd32(DSI_BASE + DSI_FIFO_STATUS));
	plog_commit();
	plog_hex("LANE_STATUS", rd32(DSI_BASE + DSI_LANE_STATUS));
	plog_commit();
	plog_hex("ACK_ERR", rd32(DSI_BASE + DSI_ACK_ERR_STATUS));
	plog_commit();
	plog_hex("TIMEOUT", rd32(DSI_BASE + DSI_TIMEOUT_STATUS));
	plog_commit();
	plog_hex("SMMU sCR0", rd32(0x00d00000UL));
	plog_commit();
	plog_hex("MMCC byte0", rd32(MMCC_BASE + 0x233c));
	plog_commit();
	plog_hex("MMCC pclk0", rd32(MMCC_BASE + 0x2314));
	plog_commit();
	plog_hex("MMCC esc0", rd32(MMCC_BASE + 0x2344));
	plog_commit();

	/* Inherit when the bootloader already left CTRL enabled and CLK_CTRL
	 * with all branch clocks requested.  CLK_STATUS activity bits are not
	 * a reliable test - they drop when the DSI is idle between frames. */
	inherited = ((ctrl & 0x1f5U) == 0x1f5U) &&
		    ((clkctl & CLK_CTRL_GOOD) == CLK_CTRL_GOOD);
	if (inherited) {
		/* Bootloader left the link fully alive (this is the normal
		 * case): do NOT reset the PHY, PLL or the panel, just reuse
		 * it.  A cold reset wipes the DDIC state for no reason. */
		stage("link inherited");
		pll = rd32(PHY_PLL + 0x0cc);
		plog_hex("PLL status", pll);
		plog_commit();
	} else {
		stage("link dead, full phy init");
		apply_phy_table();
		{
			uint64_t end = ticks() + tick_hz();	/* 1 s */
			uint32_t v = 0;
			while (ticks() < end) {
				v = rd32(PHY_PLL + 0x0cc);
				if ((v & 0x21U) == 0x21U)
					break;
				udelay(1000);
			}
			plog_hex("PLL status", v);
			plog_commit();
			if ((v & 0x21U) != 0x21U) {
				stage("pll not ready");
				return -1;
			}
		}
		stage("pll locked");
		clkctl = rd32(DSI_BASE + DSI_CLK_CTRL);
		wr32(DSI_BASE + DSI_CLK_CTRL, clkctl | CLK_CTRL_GOOD);
		wr32(DSI_BASE + DSI_CTRL, CTRL_GOOD);
		wr32(DSI_BASE + DSI_TRIG_CTRL, 4);
		wr32(DSI_BASE + DSI_LANE_CTRL, 0);
		dsb();
		mdelay(10);
		panel_reset();
	}

	plog_hex("CTRL now", rd32(DSI_BASE + DSI_CTRL));
	plog_hex("CLK_STATUS now", rd32(DSI_BASE + DSI_CLK_STATUS));
	plog_hex("TRIG_CTRL", rd32(DSI_BASE + DSI_TRIG_CTRL));
	plog_commit();

	clk_enable();
	plog_hex("CTRL post clk", rd32(DSI_BASE + DSI_CTRL));
	plog_hex("CLK_STATUS final", rd32(DSI_BASE + DSI_CLK_STATUS));
	plog_commit();

	wr32(DSI_BASE + DSI_ACK_ERR_STATUS, 0xffffffffU);
	wr32(DSI_BASE + DSI_TIMEOUT_STATUS, 0xffffffffU);
	dsb();

	if (!inherited) {
		if (panel_init())
			return -1;
	} else {
		/* The bootloader already ran the vendor init and left the DDIC
		 * awake.  Re-sending the list - above all SLPOUT 0x11 - blanks
		 * the display until a DISPON that this panel does not always
		 * latch again; that produces exactly the observed symptom of
		 * GRAM updates landing while the screen stays black.  Only make
		 * sure display-on is asserted, twice (DCS long + generic long). */
		static const uint8_t colmod[] = { 0x3a, 0x77 };	/* 24bpp RGB888 */
		static const uint8_t madctl[] = { 0x36, 0x00 };
		static const uint8_t dcs_on[] = { 0x29 };
		stage("inherited: colmod+madctl+dispon");
		/* Pixel depth must be re-asserted: a 32bpp DDIC consumes 4 bytes
		 * per pixel, so a 3-byte stream only fills 3/4 of each row - which
		 * is exactly the squashed band seen on screen. */
		if (send_cmd(DT_DCS_LONG, colmod, sizeof(colmod), 0))
			return -1;
		if (send_cmd(DT_DCS_LONG, madctl, sizeof(madctl), 0))
			return -1;
		if (send_cmd(DT_DCS_LONG, dcs_on, sizeof(dcs_on), 20))
			return -1;
		if (send_cmd(DT_GENERIC_LONG, dcs_on, sizeof(dcs_on), 20))
			return -1;
		mdelay(20);
	}

	/* First-frame probe: only the top 64 rows.  A failure here cannot burn
	 * the whole frame, and the log names the exact stage and error register. */
	/* Spot-check the framebuffer before handing it to MDP. */
	plog_hex("fb px0", rd32(FB_BASE));
	plog_hex("fb r960 px540",
		 rd32(FB_BASE + (uintptr_t)(960 * FB_STRIDE + 540 * 4)));
	plog_commit();

	/* Pixels are handed to MDP now; the DSI pixel-DMA experiments are kept
	 * compiled out because they cannot be trusted on this DDIC. */
	mdp_scanout();

	plog_hex("ACK_ERR final", rd32(DSI_BASE + DSI_ACK_ERR_STATUS));
	plog_hex("TIMEOUT final", rd32(DSI_BASE + DSI_TIMEOUT_STATUS));
	plog_hex("LANE_STATUS final", rd32(DSI_BASE + DSI_LANE_STATUS));
	plog_commit();
	stage("done");
	return 0;
}
