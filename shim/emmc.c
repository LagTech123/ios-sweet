/*
 * kagura eMMC (SDCC1 / Qualcomm SDHCI @ 0x07464900).
 *
 * Read-only.  The sequence and every value come from the Xperia XZs D2
 * reports (same MSM8996, same SDCC1 controller):
 *   D2-M2  host reset, CORE_VENDOR_SPEC = 0x00000A1C
 *   D2-M3  power 0x0A -> 0x0B, clock 0x0001 -> wait stable -> 0x0007,
 *          HOST_CONTROL = 0x00 (1-bit bus, PIO)
 *   D2-M4A CMD0  arg 0x00000000, cmd 0x0000, no response
 *   D2-M4B CMD1  arg 0x40FF8000, cmd 0x0102 (R3), poll OCR
 *   D2-M4D CMD2  arg 0,         cmd 0x0219 (R2, 136-bit)
 *          CMD3  arg 0x00020000 (RCA = 2, not Linux's 1), cmd 0x031A
 *          CMD7  arg 0x00020000, cmd 0x071A
 *   D2-M5  CMD17 arg = LBA, TRANSFER_MODE = 0x0010 (PIO read), cmd 0x113A
 *
 * The ABL leaves the controller powered but the card unselected, so a bare
 * CMD17 just times out (that was int=0x18000 in the earlier logs).  After
 * CMD0 the card is back to the default 1-bit bus, which is why HOST_CONTROL
 * is set to 0x00 here.
 */
#include <stdint.h>
#include "plog.h"
#include "console.h"
#include "emmc.h"

#define HC_BASE			0x07464900UL

/* Qualcomm SDC1 core block (relative to 0x07464000).  These are NOT the
 * SDHCI registers: HC_MODE is the one the bootloader leaves at 1, and
 * VENDOR_SPEC is a different register 0x94 bytes further on.  Writing the
 * 0xA1C value to HC_MODE clears HC_MODE_EN and the controller then never
 * completes a command (int=0, CMD0 "timeout"). */
#define CORE_HC_MODE		0x07464078UL
#define CORE_VENDOR_SPEC	0x07464A0CUL	/* HC base + 0x10C, not core + 0x10C */

/* GCC SDCC1 clocks: 400 kHz initialisation rate derived from P_XO (19.2 MHz),
 * exactly the state D2-M3 measured before the first command. */
#define GCC_SDCC1_BCR		0x00313000UL
#define GCC_SDCC1_APPS_CBCR	0x00313004UL
#define GCC_SDCC1_AHB_CBCR	0x00313008UL
#define GCC_SDCC1_CMD_RCGR	0x00313010UL
#define GCC_SDCC1_CFG_RCGR	0x00313014UL
#define GCC_SDCC1_M		0x00313018UL
#define GCC_SDCC1_N		0x0031301CUL
#define GCC_SDCC1_D		0x00313020UL
/* All four SDC1 pins share one control register at TLMM base + 0x12c000.
 * TLMM base = 0x01010000 (DT pinctrl@01010000), so ctl_reg = 0x0113C000.
 * Bit layout from drivers/pinctrl/qcom/pinctrl-msm8996.c SDC_QDSD_PINGROUP:
 *   SDC1_DATA drv: bits 0-2,  pull: bits 9-10
 *   SDC1_CMD  drv: bits 3-5,  pull: bits 11-12
 *   SDC1_CLK  drv: bits 6-8,  pull: bits 13-14
 *   SDC1_RCLK        pull: bits 15-16
 * Drive encoding: 0=2mA 1=4mA 2=6mA 3=8mA 4=10mA 5=12mA 6=14mA 7=16mA
 * Pull encoding: 0=no pull 1=pd 2=pu 3=keeper
 */
#define TLMM_SDC1_CTL		0x0113C000UL
#define SDC1_DATA_DRV_M		0x7u
#define SDC1_CMD_DRV_M		(0x7u << 3)
#define SDC1_CLK_DRV_M		(0x7u << 6)
#define SDC1_DATA_PULL_M	(0x3u << 9)
#define SDC1_CMD_PULL_M		(0x3u << 11)
#define SDC1_CLK_PULL_M		(0x3u << 13)
#define SDC1_RCLK_PULL_M	(0x3u << 15)
#define SDC_DRV_2MA		0u
#define SDC_DRV_4MA		1u
#define SDC_DRV_6MA		2u
#define SDC_DRV_8MA		3u
#define SDC_DRV_10MA		4u
#define SDC_DRV_12MA		5u
#define SDC_DRV_14MA		6u
#define SDC_DRV_16MA		7u
#define SDC_PULL_NONE		0u
#define SDC_PULL_DOWN		1u
#define SDC_PULL_UP_NO_KEEPER	2u	/* pinctrl-msm.c MSM_PULL_UP_NO_KEEPER */
#define SDC_PULL_UP		3u	/* pinctrl-msm.c MSM_PULL_UP   */
#define CORE_PWRCTL_STATUS	0x07464008UL	/* 0x02 = BUS_ON on a live bus */
#define CORE_PWRCTL_CTL		0x07464014UL
/* Function 4 = SDC1, 16 mA drive, pull-up: the value the XZs kernel measures
 * on a working bus.  After a recovery-session shutdown the pads come back as
 * 0x9F1B (function 3, 2 mA), the clock never reaches the card and every
 * command times out with no response. */
#define SDC1_PAD_CFG		0x00009FE4UL

/* SDHCI registers, relative to HC_BASE */
#define BLK_SIZE	0x04u
#define BLK_COUNT	0x06u
#define ARGUMENT	0x08u
#define XFER_MODE	0x0Cu
#define COMMAND		0x0Eu
#define RESP0		0x10u
#define BUFFER		0x20u
#define PRES_STATE	0x24u
#define HOST_CTRL	0x28u
#define POWER_CTRL	0x29u
#define CLK_CTRL	0x2Cu
#define TIMEOUT_CTL	0x2Eu
#define SW_RESET	0x2Fu
#define INT_STATUS	0x30u
#define INT_ENABLE	0x34u
#define SIGNAL_ENABLE	0x38u
#define CAPABILITIES	0x40u
#define HOST_VERSION	0xFEu

/* command flags: (index << 8) | below */
#define RESP_NONE	0x00u
#define RESP_136	0x01u
#define RESP_48		0x02u
#define CMD_CRC		0x08u
#define CMD_IDX		0x10u
#define CMD_DATA	0x20u
#define R1		(RESP_48 | CMD_CRC | CMD_IDX)		/* 0x1A */
#define MAKE_CMD(i, f)	((uint16_t)(((i) << 8) | (f)))

#define INT_CMD_DONE	0x00000001u
#define INT_XFER_DONE	0x00000002u
#define INT_BUF_RD	0x00000020u
#define INT_ERR		0xffff8000u	/* error interrupt + bits 16..31 */
/* XZs D2-M5 pre-CMD17 INT_ENABLE: CMD_DONE | XFER_DONE | BUF_RD_READY + all
 * error bits.  Bit 5 (BUFFER_READ_READY) is mandatory for PIO reads: while it
 * is masked the status bit is never latched, so a read that enables only
 * 0x800B drains no words and ends in a data timeout. */
#define INT_EN_ALL	0xffff8023u

#define PRES_INHIBIT	0x00000003u	/* CMD + DAT line inhibit */
#define POWER_180	0x0Au
#define POWER_ON	0x0Bu
#define CLK_INT_EN	0x0001u
#define CLK_INT_STABLE	0x0002u
#define CLK_CARD_EN	0x0004u
#define CLK_ON		(CLK_INT_EN | CLK_INT_STABLE | CLK_CARD_EN)

#define XFER_READ	0x0010u		/* PIO read, single block */
/* CMD18 needs multi-block + block-count-enable + auto-CMD12; the XZs D10
 * driver uses exactly 0x36. With only 0x10 the controller reads one block,
 * raises XFER_DONE and stops (pstore: got=1, int=0x3). */
#define XFER_READ_MULTI	0x0036u		/* MULTI | BLK_CNT_EN | AUTO_CMD12 | READ */
#define RCA		0x00020000u	/* ABOOT assigns RCA 2 */

#define SPIN_CMD	5000000u
#define SPIN_DATA	50000000u

static volatile uint8_t *const hc = (volatile uint8_t *)HC_BASE;
static uint8_t sector[512] __attribute__((aligned(8)));
static uint64_t first_lba, nsectors;

static inline uint8_t rd8(uint32_t o)  { return hc[o]; }
static inline uint16_t rd16(uint32_t o) { return *(volatile uint16_t *)(hc + o); }
static inline uint32_t rd32(uint32_t o) { return *(volatile uint32_t *)(hc + o); }
static inline void wr8(uint32_t o, uint8_t v)   { hc[o] = v; }
static inline void wr16(uint32_t o, uint16_t v) { *(volatile uint16_t *)(hc + o) = v; }
static inline void wr32(uint32_t o, uint32_t v) { *(volatile uint32_t *)(hc + o) = v; }
static inline uint32_t rd32a(uintptr_t a) { return *(volatile uint32_t *)a; }
static inline void wr32a(uintptr_t a, uint32_t v) { *(volatile uint32_t *)a = v; }

/* RCG2 command register bits (from drivers/clk/qcom/clk-rcg2.c) */
#define RCG_CMD_UPDATE		0x00000001u	/* bit 0: latch new config */
#define RCG_CMD_ROOT_OFF	0x80000000u	/* bit 31: stop the root clock */

/* One SDCC1 card-clock rate, expressed as the exact RCG2 register image.
 *
 * 400 kHz is the initialisation rate, entry F(400000, P_XO, 12, 1, 4) of
 * ftbl_sdcc1_apps_clk_src (gcc-msm8996.c), and it is the image the XZs D2-M3
 * report measured on working silicon:
 *   CFG_RCGR = 0x00002017  SRC_SEL=0 (P_XO), SRC_DIV=23 (=> /12, dual edge),
 *                          MODE=2 (dual edge, M/N dividers active)
 *   M = 1, N = 0xFFFFFFFC, D = 0xFFFFFFFB
 * clk_rcg2_recalc_rate(): n = ((~N) & 0xff) + M = 3 + 1 = 4
 *   rate = P_XO * 2/(SRC_DIV+1) * M/n = 19.2 MHz * 2/24 * 1/4 = 400 kHz
 *
 * CFG_RCGR must NOT be 0.  With MODE=0 the M/N dividers are bypassed, so the
 * card sees the raw 19.2 MHz parent: CMD0 still "completes" (no response),
 * but the card cannot answer CMD1 while initialising above 400 kHz and every
 * attempt returns CMD timeout (int=0x18000).
 *
 * 25 MHz is F(25000000, P_GPLL0, 12, 1, 2) from the same table.  The F macro
 * stores pre_div = 2*h - 1 = 23 (same as the 400 kHz entry), so:
 *   CFG_RCGR = 0x00002117  SRC_SEL=1 (P_GPLL0), SRC_DIV=23 (=> /12, dual edge),
 *                          MODE=2 (dual edge, M/N dividers active)
 *   M = 1, N = 0xFFFFFFFE, D = 0xFFFFFFFD
 * clk_rcg2_recalc_rate(): n = ((~N) & 0xff) + M = 1 + 1 = 2
 *   rate = GPLL0 * 2/24 * M/n = 600 MHz * 1/12 * 1/2 = 25 MHz
 * (GPLL0 = gpll0_early/2 = 600 MHz on MSM8996.)  That is the eMMC
 * default-speed ceiling (26 MHz), so no high-speed switch is needed.
 */
struct rcg2_cfg {
	uint32_t cfg, m, n, d;
};

static const struct rcg2_cfg clk_400k = {
	0x00002017u, 0x00000001u, 0xFFFFFFFCu, 0xFFFFFFFBu
};
static const struct rcg2_cfg clk_25m = {
	0x00002117u, 0x00000001u, 0xFFFFFFFEu, 0xFFFFFFFDu
};

static void delay_ms(unsigned ms);
static int send_cmd(unsigned idx, uint32_t arg, uint16_t flags, uint32_t *resp);

static void rcg2_program(const struct rcg2_cfg *c)
{
	uint32_t cmd, i;

	/* Stop the root clock before reprogramming the dividers. */
	cmd = rd32a(GCC_SDCC1_CMD_RCGR);
	wr32a(GCC_SDCC1_CMD_RCGR, cmd | RCG_CMD_ROOT_OFF);
	delay_ms(1);

	wr32a(GCC_SDCC1_M, c->m);
	wr32a(GCC_SDCC1_N, c->n);
	wr32a(GCC_SDCC1_D, c->d);
	wr32a(GCC_SDCC1_CFG_RCGR, c->cfg);

	/* Release ROOT_OFF and latch the new configuration. */
	cmd = rd32a(GCC_SDCC1_CMD_RCGR) & ~RCG_CMD_ROOT_OFF;
	wr32a(GCC_SDCC1_CMD_RCGR, cmd | RCG_CMD_UPDATE);

	/* UPDATE self-clears once the new dividers are live. */
	for (i = 0; i < 10000u; i++) {
		cmd = rd32a(GCC_SDCC1_CMD_RCGR);
		if (!(cmd & RCG_CMD_UPDATE))
			break;
		delay_ms(1);
	}
	plog_hex("EMMC rcg2 cmd", cmd);
	plog_hex("EMMC rcg2 cfg", rd32a(GCC_SDCC1_CFG_RCGR));
	plog_hex("EMMC rcg2 m", rd32a(GCC_SDCC1_M));
	plog_hex("EMMC rcg2 n", rd32a(GCC_SDCC1_N));
	plog_hex("EMMC rcg2 d", rd32a(GCC_SDCC1_D));
	plog_commit();
	delay_ms(1);
}

/* ---- clocks: branch clocks on, RCG2 to the 400 kHz init rate ---- */
static void clk_init(void)
{
	rcg2_program(&clk_400k);
	wr32a(GCC_SDCC1_BCR, 0x00000000u);
	wr32a(GCC_SDCC1_APPS_CBCR, 0x00004221u);
	wr32a(GCC_SDCC1_AHB_CBCR, 0x20008001u);
}

/* Configure SDC1 pins in the shared TLMM control register.
 * Read-modify-write so we only touch the CLK/CMD/DATA bit fields we need.
 * Required by DT pinctrl sdc1_state_on:
 *   CLK: 16 mA drive, no pull
 *   CMD: 10 mA drive, pull-up
 *   DATA: 10 mA drive, pull-up
 *   RCLK: pull-down
 */
/* Program the SDC1 pad group to the exact value the XZs D2-M3 report measured
 * on a live bus: 0x00009FE4 = DATA/CMD drive 10 mA with pull-up (MSM_PULL_UP,
 * i.e. pull-up + keeper), CLK drive 16 mA with no pull, RCLK pull-down.
 * Writing the whole register is deliberate: the RMW form used to produce
 * 0x95E4 (pull-up without keeper) and a boot where ABOOT left 0x9F1B (lower
 * drive strength) is exactly the case that must be corrected here.
 */
static void sdc1_pad_config(void)
{
	plog_hex("EMMC sdc1 ctl pre", rd32a(TLMM_SDC1_CTL));
	wr32a(TLMM_SDC1_CTL, SDC1_PAD_CFG);
	plog_hex("EMMC sdc1 ctl post", rd32a(TLMM_SDC1_CTL));
	plog_commit();
}

static void spin(unsigned n) { while (n--) __asm__ volatile(""); }

/* ~1 ms per 200000 iterations; only used for the eMMC power-up delays. */
static void delay_ms(unsigned ms)
{
	while (ms--)
		spin(200000);
}

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
	    (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t le64(const uint8_t *p)
{
	return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32;
}

/* ---- host controller setup (D2-M2 / D2-M3) ---- */
static void host_init(void)
{
	uint32_t i;

	clk_init();
	/* HC_MODE_EN (bit 0) | FF_CLK_SW_RST_DIS (bit 13), the value the XZs
	 * reference writes before every reset; without bit 13 the controller's
	 * FF clock-switch reset can hold the card clock domain down. */
	wr32a(CORE_HC_MODE, 0x00002001u);
	wr32a(CORE_VENDOR_SPEC, 0x00000A1Cu);

	wr8(SW_RESET, 0x01);			/* reset whole host */
	for (i = 0; i < SPIN_CMD && (rd8(SW_RESET) & 0x01); i++)
		;
	/* The reset clears the interrupt enables, so they must be written
	 * afterwards - otherwise INT_STATUS never latches and every command
	 * looks like a timeout with int=0. */
	wr32(INT_ENABLE, INT_EN_ALL);
	wr32(SIGNAL_ENABLE, 0);			/* no GIC signalling */
	wr8(TIMEOUT_CTL, 0x0F);

	wr8(POWER_CTRL, POWER_180);		/* 1.8 V, then bus power */
	spin(2000);
	wr8(POWER_CTRL, POWER_ON);
	spin(2000);
	plog_hex("EMMC pwrctl", rd32a(CORE_PWRCTL_STATUS));	/* 0x02 = BUS_ON */

	wr16(CLK_CTRL, CLK_INT_EN);		/* 400 kHz from XO, inherited */
	for (i = 0; i < SPIN_CMD && !(rd16(CLK_CTRL) & CLK_INT_STABLE); i++)
		;
	wr16(CLK_CTRL, CLK_ON);
	wr8(HOST_CTRL, 0x00);			/* 1-bit bus, PIO */
	/* eMMC 5.1 needs >= 74 clocks (185 us at 400 kHz) before the first
	 * command; the XZs sequence waits 1 ms here. */
	delay_ms(2);

	plog_hex("EMMC power", rd8(POWER_CTRL));
	plog_hex("EMMC clk", rd16(CLK_CTRL));
	plog_hex("EMMC hostctl", rd8(HOST_CTRL));
	plog_hex("EMMC swreset", rd8(SW_RESET));
	plog_hex("EMMC inten", rd32(INT_ENABLE));
	plog_commit();
}

/* Abort whatever is stuck on the command line; the reset also drops the
 * interrupt enables, so they have to be restored. */
static void reset_cmd_line(void)
{
	uint32_t i;

	wr8(SW_RESET, 0x02);
	for (i = 0; i < SPIN_CMD && (rd8(SW_RESET) & 0x02); i++)
		;
	wr32(INT_ENABLE, INT_EN_ALL);
	wr32(INT_STATUS, 0xffffffffu);
}

/* Move the card clock to a new RCG2 image.  SDHCI requires the card clock to
 * be off while the source changes, then INTERNAL_CLOCK_STABLE before the
 * output is re-enabled. */
static void card_clock_apply(const struct rcg2_cfg *c)
{
	uint32_t i;

	wr16(CLK_CTRL, CLK_INT_EN);		/* card clock off, internal on */
	rcg2_program(c);
	for (i = 0; i < SPIN_CMD && !(rd16(CLK_CTRL) & CLK_INT_STABLE); i++)
		;
	wr16(CLK_CTRL, CLK_ON);
	delay_ms(1);
	plog_hex("EMMC clk", rd16(CLK_CTRL));
	plog_commit();
}

/* Raise the card clock once the card is selected: 400 kHz cannot move the
 * 16.6 MB XNU payload in a useful time (about 340 s in 1-bit PIO).  25 MHz is
 * the eMMC default-speed ceiling, so no high-speed switch is required.  If the
 * GPLL0 source is not running, or the card stops answering, fall back to the
 * proven 400 kHz image. */
static int clock_boost(void)
{
	uint32_t resp = 0;

	plog_str("EMMC clock boost\n");
	card_clock_apply(&clk_25m);
	if (!send_cmd(13, RCA, R1, &resp)) {
		plog_hex("EMMC boost ok status", resp);
		plog_commit();
		return 1;
	}
	plog_str("EMMC boost failed, back to 400k\n");
	card_clock_apply(&clk_400k);
	send_cmd(13, RCA, R1, &resp);
	plog_commit();
	return 0;
}

static int wait_idle(void)
{
	uint32_t i;

	for (i = 0; i < SPIN_CMD; i++)
		if (!(rd32(PRES_STATE) & PRES_INHIBIT))
			return 0;
	reset_cmd_line();
	for (i = 0; i < SPIN_CMD; i++)
		if (!(rd32(PRES_STATE) & PRES_INHIBIT))
			return 0;
	plog_hex("EMMC busy", rd32(PRES_STATE));
	return 7;
}

/* One command, polled, no data stage.  Returns 0 or an errno-like code. */
static unsigned cmds_logged;

static int send_cmd(unsigned idx, uint32_t arg, uint16_t flags, uint32_t *resp)
{
	uint32_t st = 0, i;
	int trace = cmds_logged < 6;

	/* CMD_INHIBIT latches after a completed command on this controller, so
	 * every command starts from a CMD-line reset instead of trusting it. */
	reset_cmd_line();
	if (wait_idle())
		return 7;
	wr32(INT_STATUS, 0xffffffffu);
	wr32(ARGUMENT, arg);
	wr16(XFER_MODE, 0x0000u);		/* no data stage */
	if (trace) {
		plog_hex("EMMC pre idx", idx);
		plog_hex("EMMC pre pres", rd32(PRES_STATE));
	}
	wr16(COMMAND, MAKE_CMD(idx, flags));
	if (trace) {
		plog_hex("EMMC cmd rb", rd16(COMMAND));
		plog_hex("EMMC post pres", rd32(PRES_STATE));
		plog_commit();
		cmds_logged++;
	}

	for (i = 0; i < SPIN_CMD; i++) {
		st = rd32(INT_STATUS);
		if (st & INT_ERR)
			break;
		if (st & INT_CMD_DONE) {
			if (resp)
				*resp = rd32(RESP0);
			wr32(INT_STATUS, INT_CMD_DONE);
			return 0;
		}
	}
	plog_hex("EMMC cmd", (uint64_t)idx << 32 | st);
	plog_hex("EMMC cmd resp", rd32(RESP0));
	plog_hex("EMMC cmd pres", rd32(PRES_STATE));
	plog_commit();
	return (i < SPIN_CMD) ? 5 : 6;
}

static int read_block(uint32_t lba)
{
	uint32_t st = 0, i, words = 0;

	reset_cmd_line();
	if (wait_idle())
		return 7;
	wr32(INT_STATUS, 0xffffffffu);
	wr16(BLK_SIZE, 512);
	wr16(BLK_COUNT, 1);
	wr32(ARGUMENT, lba);
	wr16(XFER_MODE, XFER_READ);
	wr16(COMMAND, MAKE_CMD(17, RESP_48 | CMD_CRC | CMD_IDX | CMD_DATA));

	for (i = 0; i < SPIN_DATA; i++) {
		st = rd32(INT_STATUS);
		if (st & INT_ERR) {
			plog_hex("EMMC rd int", st);
			plog_hex("EMMC rd pres", rd32(PRES_STATE));
			plog_hex("EMMC rd resp0", rd32(RESP0));
			plog_hex("EMMC rd lba", lba);
			plog_commit();
			return 5;
		}
		if ((st & INT_BUF_RD) && !words) {
			uint32_t *out = (uint32_t *)sector;
			unsigned j;
			for (j = 0; j < 128; j++)
				out[j] = rd32(BUFFER);
			words = 128;
			wr32(INT_STATUS, INT_BUF_RD);
		}
		if (words && (st & INT_XFER_DONE))
			return 0;
	}
	plog_hex("EMMC rd timeout int", st);
	plog_hex("EMMC rd timeout words", words);
	plog_hex("EMMC rd timeout pres", rd32(PRES_STATE));
	plog_commit();
	return 6;
}

/* CMD18: read `count` consecutive 512-byte blocks into dst, PIO.  One
 * command plus a continuous data stream, which is what makes a 16.6 MB
 * payload transfer practical. */
static int read_blocks(uint64_t lba, uint32_t count, void *dst)
{
	uint32_t st = 0, i, got = 0;
	uint32_t *out = (uint32_t *)dst;

	reset_cmd_line();
	if (wait_idle())
		return 7;
	wr32(INT_STATUS, 0xffffffffu);
	wr16(BLK_SIZE, 512);
	wr16(BLK_COUNT, count);
	wr32(ARGUMENT, (uint32_t)lba);
	wr16(XFER_MODE, XFER_READ_MULTI);
	plog_hex("EMMC mrd count", count);
	plog_hex("EMMC mrd xfer", XFER_READ_MULTI);
	plog_commit();
	wr16(COMMAND, MAKE_CMD(18, RESP_48 | CMD_CRC | CMD_IDX | CMD_DATA));

	/* CMD18 has an R1 response.  Consume it before the data stream, like
	 * xzs_emmc_read_multiblock_pio(), so RESP0 cannot be left pending. */
	for (i = 0; i < SPIN_CMD; i++) {
		st = rd32(INT_STATUS);
		if (st & INT_ERR) {
			plog_hex("EMMC mrd cmd int", st);
			plog_commit();
			return 5;
		}
		if (st & INT_CMD_DONE) {
			plog_hex("EMMC mrd resp0", rd32(RESP0));
			wr32(INT_STATUS, INT_CMD_DONE);
			break;
		}
	}
	if (i == SPIN_CMD) {
		plog_hex("EMMC mrd no cmd done", st);
		plog_commit();
		return 6;
	}

	while (got < count) {
		for (i = 0; i < SPIN_DATA; i++) {
			st = rd32(INT_STATUS);
			if (st & INT_ERR) {
				plog_hex("EMMC mrd int", st);
				plog_hex("EMMC mrd got", got);
				plog_hex("EMMC mrd resp0", rd32(RESP0));
				plog_commit();
				return 5;
			}
			if (st & INT_BUF_RD) {
				uint32_t j;
				/* Match the proven XZs xzs_emmc_read_multiblock_pio():
				 * clear BUF_READ_READY before draining the FIFO, with
				 * a barrier, so the next block cannot be lost to a
				 * stale/re-set interrupt. */
				wr32(INT_STATUS, INT_BUF_RD);
				__asm__ volatile ("dsb sy" ::: "memory");
				for (j = 0; j < 128; j++)
					out[got * 128 + j] = rd32(BUFFER);
				if (got == 0) {
					plog_hex("EMMC mrd b0w0", out[0]);
					plog_hex("EMMC mrd b0w1", out[1]);
					plog_hex("EMMC mrd b0w2", out[2]);
					plog_hex("EMMC mrd b0w3", out[3]);
					plog_commit();
				}
				got++;
				break;
			}
		}
		if (i == SPIN_DATA) {
			plog_hex("EMMC mrd timeout int", st);
			plog_hex("EMMC mrd got", got);
			plog_commit();
			return 6;
		}
	}

	for (i = 0; i < SPIN_DATA; i++) {
		st = rd32(INT_STATUS);
		if (st & INT_ERR) {
			plog_hex("EMMC mrd done int", st);
			plog_commit();
			return 5;
		}
		if (st & INT_XFER_DONE) {
			wr32(INT_STATUS, INT_XFER_DONE);
			return 0;
		}
	}
	plog_hex("EMMC mrd no xfer done", st);
	plog_hex("EMMC mrd got", got);
	plog_commit();
	return 6;
}

static int name_eq(const uint8_t *p, const char *want)
{
	unsigned k;
	for (k = 0; want[k]; k++)
		if (p[56 + k * 2] != (uint8_t)want[k] || p[57 + k * 2] != 0)
			return 0;
	return 1;
}

/* GPT lookup: only reads, never writes. */
static int find_userdata(void)
{
	uint64_t entries;
	uint32_t nent, esz, s, j;
	int error = read_block(1);

	if (error)
		return error;

	plog_hex("EMMC gpt sig0", le64(sector));
	plog_hex("EMMC gpt sig1", le64(sector + 8));
	if (sector[0] != 'E' || sector[1] != 'F' || sector[2] != 'I' ||
	    sector[3] != ' ' || sector[4] != 'P' || sector[5] != 'A' ||
	    sector[6] != 'R' || sector[7] != 'T')
		return 6;

	entries = le64(sector + 72);
	nent = le32(sector + 80);
	esz = le32(sector + 84);
	plog_hex("EMMC gpt entries", (entries << 32) | nent);
	if (entries > 32 || !nent || nent > 128 || esz != 128)
		return 6;

	for (s = 0; s < (nent + 3) / 4; s++) {
		error = read_block((uint32_t)entries + s);
		if (error)
			return error;
		for (j = 0; j < 4; j++) {
			const uint8_t *e = sector + j * 128;
			if (name_eq(e, "userdata")) {
				first_lba = le64(e + 32);
				nsectors = le64(e + 40) - first_lba + 1;
				return 0;
			}
		}
	}
	return 6;
}

/* Card-side initialisation: CMD0/CMD1/CMD2/CMD3/CMD7/CMD13. */
static int card_init(uint32_t *ocr)
{
	uint32_t resp = 0;
	int error, tries;

	error = send_cmd(0, 0, RESP_NONE, 0);			/* GO_IDLE_STATE */
	plog_hex("EMMC cmd0", (uint64_t)(unsigned)error);
	if (error)
		return error;

	/* eMMC 5.1: >= 74 clocks (185 us at 400 kHz) must pass before the card
	 * is ready to answer.  Wait far longer than the minimum and repeat the
	 * GO_IDLE_STATE once, in case ABL left the card asleep. */
	delay_ms(10);
	plog_hex("EMMC pwrctl post0", rd32a(CORE_PWRCTL_STATUS));
	error = send_cmd(0, 0, RESP_NONE, 0);
	plog_hex("EMMC cmd0b", (uint64_t)(unsigned)error);
	delay_ms(10);
	if (error)
		return error;

	/* SEND_OP_COND: the card may time out or stay busy for a while after
	 * GO_IDLE_STATE, so retry instead of giving up on the first error. */
	for (tries = 0; tries < 20; tries++) {
		error = send_cmd(1, 0x40FF8000u, RESP_48, ocr);
		if (!error && (*ocr & 0x80000000u))
			break;
		if (tries == 0)
			plog_hex("EMMC cmd1 try0", (uint64_t)(unsigned)error << 32 | *ocr);
		delay_ms(1);
	}
	plog_hex("EMMC cmd1", (uint64_t)(unsigned)error);
	plog_hex("EMMC cmd1 tries", (uint64_t)tries);
	plog_hex("EMMC ocr", *ocr);
	if (!(*ocr & 0x80000000u))
		return 6;

	error = send_cmd(2, 0, RESP_136 | CMD_CRC, &resp);	/* ALL_SEND_CID */
	plog_hex("EMMC cmd2", (uint64_t)(unsigned)error);
	if (error)
		return error;

	error = send_cmd(3, RCA, R1, &resp);			/* SET_RCA */
	plog_hex("EMMC cmd3", (uint64_t)(unsigned)error);
	plog_hex("EMMC r1", resp);
	if (error)
		return error;

	error = send_cmd(7, RCA, R1, &resp);			/* SELECT_CARD */
	plog_hex("EMMC cmd7", (uint64_t)(unsigned)error);
	plog_hex("EMMC r1b", resp);
	if (error)
		return error;

	error = send_cmd(13, RCA, R1, &resp);			/* SEND_STATUS */
	plog_hex("EMMC cmd13", (uint64_t)(unsigned)error);
	plog_hex("EMMC status", resp);
	if (!error)
		plog_hex("EMMC card state", (resp >> 9) & 0xFu);
	plog_commit();
	return error;
}

/* State published to the loader. */
static int emmc_ok;
static uint64_t payload_lba;

int emmc_ready(void)
{
	return emmc_ok;
}

/* Load the XNU payload from the start of the userdata partition into a fixed
 * buffer and return its address, or 0 on failure.
 *
 * 0x80100000 is free low DRAM: above the shim image (loaded at 0x80080000,
 * ~0x50 KB including stacks) and below the DTB (0x82000000) and the splash
 * framebuffer (0x83401000). It also avoids the DT's no-map
 * removed_regions@85800000 carve-out (0x85800000..0x887fffff), which the
 * earlier 0x86000000 buffer landed inside. The 16.6 MB payload ends at
 * ~0x810d2d90, still below the DTB. */
#define PAYLOAD_BASE	0x80100000UL

/* Kernel-only bring-up keeps the payload at p54 LBA 0.  For the final iOS
 * root layout the journaled HFS+ image occupies LBA 0..(16 GB) of p54, so
 * the payload is stored near the end of the partition instead.  Compile the
 * root-layout shim with -DPAYLOAD_LBA_OFFSET=46563648ULL (sector 46,563,648 =
 * 23,840,587,776 B, leaving 41 sectors of margin before the p54 end). */
#ifndef PAYLOAD_LBA_OFFSET
#define PAYLOAD_LBA_OFFSET	0ULL
#endif

uintptr_t emmc_load_payload(uint32_t bytes)
{
	uint32_t blocks = (bytes + 511) / 512;

	if (!emmc_ok || !bytes || bytes > 0x2000000u)
		return 0;
	if (read_blocks(payload_lba + PAYLOAD_LBA_OFFSET, blocks, (void *)PAYLOAD_BASE))
		return 0;
#if PAYLOAD_LBA_OFFSET != 0
	plog_hex("EMMC payload lba", payload_lba + PAYLOAD_LBA_OFFSET);
#endif
	plog_hex("EMMC payload rd", bytes);
	plog_commit();
	return PAYLOAD_BASE;
}

void emmc_probe(void)
{
	uint32_t ocr = 0;
	int error;

	plog_str("EMMC probe\n");
	plog_hex("EMMC rcg2 pre", rd32a(GCC_SDCC1_CMD_RCGR));
	plog_hex("EMMC pwrctl pre", rd32a(CORE_PWRCTL_STATUS));
	plog_hex("EMMC pwrctl ctl", rd32a(CORE_PWRCTL_CTL));
	plog_hex("EMMC hcmode pre", rd32a(CORE_HC_MODE));
	plog_commit();

	sdc1_pad_config();
	host_init();

	error = card_init(&ocr);
	if (!error)
		clock_boost();

	if (!error)
		error = find_userdata();
	if (!error) {
		emmc_ok = 1;
		payload_lba = first_lba;
		plog_str("EMMC userdata OK\n");
		plog_hex("EMMC first", first_lba);
		plog_hex("EMMC sectors", nsectors);
		con_hex2("EMMC", "first=", (uint32_t)first_lba,
		    "sectors=", (uint32_t)nsectors);
		plog_commit();
		return;
	}
	emmc_ok = 0;
	plog_str("EMMC userdata FAIL\n");
	plog_hex("EMMC error", (uint64_t)(unsigned)error);
	con_hex("EMMC", (uint64_t)(unsigned)error);
	plog_commit();
}
