// SPDX-License-Identifier: GPL-2.0-only
/*
 * ZTE ZX279131 xPON SerDes, PON CRM, and XG-PON/XGS-PON MAC hardware driver
 */

#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/random.h>
#include <linux/unaligned.h>
#include <linux/zx279131_pon_pp.h>

#include "zx279131-xpon-private.h"

/* Top-level PON wrapper registers (byte offsets from pon_base 0x17000000) */
#define PON_TOP_MODE_REG		0x0018
#define PON_TOP_INT_STATUS		0x0040
#define PON_TOP_INT_MASK		0x0044
#define PON_TOP_INT_LP			BIT(6)
#define PON_TOP_INT_XGMAC		BIT(7)

/* GMAC subwindow (pon_base + 0x40000 + idx * 4) */
#define ZX_GMAC_BASE_OFF		0x40000
#define ZX_GMAC_CFG_1000		0x1000
#define ZX_GMAC_LOS_STATUS		0x1005

/* XMAC register word indices (pon_base + idx * 4) */
#define XMAC_PON_MODE			0x00006
#define XMAC_MAX_PLI			0x00008
#define XMAC_LINK_EN			0x00009
#define XMAC_TOP_IRQ_CFG		0x00011
#define XMAC_GLB_CTRL_1A		0x0001a
#define XMAC_SOFT_RST			0x16000
#define XMAC_GLB_EN			0x16001
#define XMAC_INT_EN			0x16003
#define XMAC_INT_STA			0x16004
#define XMAC_INT_PRI0			0x16005
#define XMAC_INT_PRI1			0x16006

#define XMAC_INT_RG_REQ			BIT(1)
#define XMAC_INT_DPLM			BIT(2)
#define XMAC_INT_SN_REQ			BIT(3)
#define XMAC_INT_LODS			BIT(4)
#define XMAC_INT_PONID			BIT(5)
#define XMAC_INT_FWI			BIT(6)
#define XMAC_INT_BURST_EOP		BIT(7)
#define XMAC_INT_UTXC_ERR		BIT(8)

#define XMAC_DS_CFG			0x16100
#define XMAC_DS_SYNC_STA		0x16105
#define XMAC_DS_PLOAM_CNT		0x16109
#define XMAC_PON_ID_HI			0x1610b
#define XMAC_PON_ID_LO			0x1610c
#define XMAC_DS_WIN_11D			0x1611d
#define XMAC_PLOAM_RX_RDY		0x16147
#define XMAC_PLOAM_RX_DATA0		0x16148

#define XMAC_DGEM_CTRL			0x16200
#define XMAC_DGEM_CMD			0x16205
#define XMAC_DGEM_BUSY			0x16206
#define XMAC_DGEM_DATA			0x16207

#define XMAC_UKEY_DATA0			0x16314
#define XMAC_UKEY_CTRL			0x16318

#define XMAC_RX_GEM_CFG			0x16402
#define XMAC_OMCC_GEM_ID		0x16480

#define XMAC_ONU_STATE_ID		0x16500
#define XMAC_BWMAP_CFG			0x16501
#define XMAC_US_SPEED_PARA		0x16502
#define XMAC_RND_DELAY			0x16503
#define XMAC_EQD			0x16504
#define XMAC_PROFILE_EN			0x1650a
#define XMAC_RNG_TIME_ACK		0x1650b
#define XMAC_TCONT_BASE			0x1650f
#define XMAC_SN_ALLOC0			0x1651f
#define XMAC_SN_ALLOC1			0x16520
#define XMAC_SUPERFRAME_CNT		0x16521

#define XMAC_US_CFG			0x16600
#define XMAC_AUTO_MIC_EN		0x16611
#define XMAC_ACK_MIC0			0x16613
#define XMAC_ACK_MIC1			0x16614
#define XMAC_REG_ID0			0x16615
#define XMAC_REG_MIC0			0x1661e
#define XMAC_REG_MIC1			0x1661f
#define XMAC_PROF_CTRL(i)		(0x16620 + (i) * 5)
#define XMAC_PROF_PREAM0(i)		(0x16621 + (i) * 5)
#define XMAC_PROF_PREAM1(i)		(0x16622 + (i) * 5)
#define XMAC_PROF_DELIM0(i)		(0x16623 + (i) * 5)
#define XMAC_PROF_DELIM1(i)		(0x16624 + (i) * 5)
#define XMAC_TX_BURST_35		0x16635
#define XMAC_SN_HI			0x16636
#define XMAC_SN_LO			0x16637
#define XMAC_SN_TOL0			0x16639
#define XMAC_SN_TOL1			0x1663a
#define XMAC_SN_MSG_OPT			0x1663d
#define XMAC_SN_MIC0			0x1663e
#define XMAC_SN_MIC1			0x1663f
#define XMAC_PLOAM_TX_KICK		0x16642
#define XMAC_LASER_TIMING		0x16644
#define XMAC_PLOAM_TX_DATA0		0x166c2

#define XMAC_UGEM_CMD			0x16805
#define XMAC_UGEM_BUSY			0x16806
#define XMAC_UGEM_DATA			0x16807
#define XMAC_UGEM_KEY_CTRL		0x16810
#define XMAC_UGEM_KEY_D3		0x16828
#define XMAC_UGEM_KEY_D2		0x16829
#define XMAC_UGEM_KEY_D1		0x1682a
#define XMAC_UGEM_KEY_D0		0x1682b
#define XMAC_US_RATE_88E		0x1688e
#define XMAC_US_CTRL_89F		0x1689f

/* Counter registers (read-only / clear-on-read check) */
#define XMAC_LP_CTRL_0A			0x3000a
#define XMAC_LP_INT_STA			0x30027
#define XMAC_LP_INT_MASK		0x30028
#define XMAC_AUX_50040			0x50040
#define XMAC_AUX_500C0			0x500c0

/*
 * ZX279131 10G-EPON (asymmetric 10G DS / 1G US) register block.
 * Offsets derived from vendor 4.1.25 (zte_xemac2/zte_xeaspon/prod) live
 * register dump on F4610U and cross-checked with community
 * 420-net-zx279133-pon.patch (same XMAC IP block, different wrapper).
 */
#define EPON_TOP_MODE_10G_ASYM_INIT	0x00000104U
#define EPON_TOP_MODE_10G_ASYM_RUN	0x00000004U
#define EPON_TOP_MODE_10G_SYM_INIT	0x00000106U
#define EPON_TOP_MODE_10G_SYM_RUN	0x00000006U
#define EPON_TOP_MODE_1G_INIT		0x00000101U
#define EPON_TOP_MODE_1G_RUN		0x00000001U

#define EPON_ASYM_REG(n)		(0x180000U + (n))
#define EPON_SYM_REG(n)			(0x1c0000U + (n))
#define EPON_EMAC_CTRL			0x0000
#define EPON_EMAC_LLID0			0x0004
#define EPON_EMAC_CFG1			0x0008
#define EPON_EMAC_EVT			0x000c
#define EPON_EMAC_ALM			0x0010
#define EPON_EMAC_CFG5			0x0014
#define EPON_EMAC_CFG6			0x0018
#define EPON_EMAC_TO			0x001c
#define EPON_EMAC_TPM			0x0020
#define EPON_EMAC_RDM			0x0024
#define EPON_EMAC_CFG7			0x0028
#define EPON_EMAC_CFG8			0x0030
#define EPON_EMAC_LASER			0x0034
#define EPON_EMAC_MAC_HI		0x0048
#define EPON_EMAC_MAC_LO		0x004c
#define EPON_EMAC_RATE			0x00f0
#define EPON_EMAC_CFG9			0x0100
#define EPON_EMAC_SRESET		0x0368
#define EPON_EMAC_HOLD			0x0370
#define EPON_EMAC_CFG10			0x0374
#define EPON_RX_FEC			(0x200880U)
#define EPON_RX_FEC_CFG1		(0x200888U)
#define EPON_RX_FEC_CFG2		(0x200898U)
#define EPON_RX_FEC_CFG3		(0x20089cU)
#define EPON_RX_FEC_CFG4		(0x2008c0U)
#define EPON_RX_FEC_STA			(0x200200U)
#define EPON_RX_FEC_ALM			(0x200204U)
#define EPON_RX_FEC_CFG5		(0x2001fcU)
#define EPON_UOPC_CFG			(0x24000cU)
#define EPON_CMU_CFG			(0x140100U)

static const u32 zx_serdes_def_regs[24] = {
	0xe009fef5, 0x400019ff, 0x00001df0, 0x00003034,
	0x00000000, 0x118e2000, 0x00850231, 0x01a1e3e4,
	0xc8000002, 0x08570087, 0x00080000, 0x00000000,
	0x01212000, 0x00793f46, 0x00000000, 0x00000000,
	0x003c0000, 0xea00a013, 0x101038ca, 0x0005a088,
	0x33333333, 0x33333333, 0x03e23333, 0x00000000,
};

u32 zx_xmac_read(struct zx_xpon *xpon, u32 idx)
{
	if (!xpon->pon_base)
		return 0;
	return readl(xpon->pon_base + (idx << 2));
}

void zx_xmac_write(struct zx_xpon *xpon, u32 idx, u32 val)
{
	if (!xpon->pon_base)
		return;
	writel(val, xpon->pon_base + (idx << 2));
}

u32 zx_gmac_read(struct zx_xpon *xpon, u32 idx)
{
	if (!xpon->pon_base)
		return 0;
	return readl(xpon->pon_base + ZX_GMAC_BASE_OFF + (idx << 2));
}

void zx_gmac_write(struct zx_xpon *xpon, u32 idx, u32 val)
{
	if (!xpon->pon_base)
		return;
	writel(val, xpon->pon_base + ZX_GMAC_BASE_OFF + (idx << 2));
}

static void zx_serdes_apb_bit_write(struct zx_xpon *xpon, u32 off, u32 val,
				    u32 width, u32 shift)
{
	u32 mask = ((1U << width) - 1U) << shift;
	u32 cur;

	if (!xpon->pon_serdes)
		return;
	cur = readl(xpon->pon_serdes + off);
	cur = (cur & ~mask) | ((val << shift) & mask);
	writel(cur, xpon->pon_serdes + off);
}

bool zx_xpon_hw_serdes_rx_ready(struct zx_xpon *xpon)
{
	if (!xpon->pon_serdes)
		return false;
	return !!(readl(xpon->pon_serdes + 0x68) & BIT(4));
}

bool zx_xpon_hw_mac_los(struct zx_xpon *xpon)
{
	return !(zx_gmac_read(xpon, ZX_GMAC_LOS_STATUS) & BIT(5));
}

bool zx_xpon_hw_xgtc_synced(struct zx_xpon *xpon)
{
	if (!xpon->hw_initialized)
		return false;
	return !(zx_xmac_read(xpon, XMAC_DS_SYNC_STA) & BIT(4));
}

static int zx_pon_ref_clk_set(struct zx_xpon *xpon,
			      enum airoha_xpon_mode mode)
{
	u32 v;
	int ret;

	if (!xpon->top_crm)
		return -ENODEV;

	/*
	 * NGPON2_NSYM (mode 7) / NGPON2_SYM (mode 8) / GPON (mode 6): 0x140
	 * EPON (10G-EPON asymmetric): vendor live value keeps BIT(3) set
	 * (top_crm+0x40 = 0x194c), which selects the EPON ref_clk path.
	 */
	v = readl(xpon->top_crm + 0x40);
	v = (v & 0xfffffe07U) |
	    (zx_xpon_mode_is_epon(mode) ? 0x148U : 0x140U);
	writel(v, xpon->top_crm + 0x40);

	writel(readl(xpon->top_crm + 0x40) | 0x004U, xpon->top_crm + 0x40);
	udelay(1000);
	writel(readl(xpon->top_crm + 0x40) & ~0x400U, xpon->top_crm + 0x40);
	udelay(1000);
	writel(readl(xpon->top_crm + 0x40) | 0x800U, xpon->top_crm + 0x40);
	udelay(1000);
	writel(readl(xpon->top_crm + 0x40) & ~0x800U, xpon->top_crm + 0x40);
	udelay(1000);
	writel(readl(xpon->top_crm + 0x40) | 0x800U, xpon->top_crm + 0x40);

	ret = readl_poll_timeout(xpon->top_crm + 0x40, v, v & BIT(12),
				 10, 20000);
	if (ret)
		dev_warn(xpon->dev, "PON PLL ref_clk lock timeout (0x40=0x%08x)\n",
			 readl(xpon->top_crm + 0x40));
	return 0;
}

static void zx_pon_serdes_mode_set(struct zx_xpon *xpon,
				   enum airoha_xpon_mode mode)
{
	int i;

	if (!xpon->pon_serdes)
		return;

	(void)readl(xpon->pon_serdes + 0x34);
	for (i = 0; i < ARRAY_SIZE(zx_serdes_def_regs); i++)
		writel(zx_serdes_def_regs[i], xpon->pon_serdes + i * 4);

	zx_serdes_apb_bit_write(xpon, 0x30, 0x00, 2, 0);

	if (zx_xpon_mode_is_epon(mode)) {
		/*
		 * 10G-EPON (asym 10G/1G) on F4610U keeps the GH611/28L97
		 * SerDes block at its reset-default profile: live vendor
		 * register dump matches zx_serdes_def_regs[] byte for byte.
		 * Skip the XG-PON/XGS-PON field overrides below.
		 */
		return;
	}

	if (mode == AIROHA_XPON_MODE_XGSPON) {
		/* Mode 8: NGPON2_SYM (10G/10G) */
		zx_serdes_apb_bit_write(xpon, 0x00, 0x08, 8, 16);
		zx_serdes_apb_bit_write(xpon, 0x08, 0xd0, 8, 0);
		zx_serdes_apb_bit_write(xpon, 0x14, 0x8f, 8, 16);
		zx_serdes_apb_bit_write(xpon, 0x18, 0x95, 8, 16);
		zx_serdes_apb_bit_write(xpon, 0x1c, 0x14, 8, 0);
		zx_serdes_apb_bit_write(xpon, 0x1c, 0xe0, 8, 8);
		zx_serdes_apb_bit_write(xpon, 0x20, 0x48, 8, 24);
		zx_serdes_apb_bit_write(xpon, 0x24, 0x08, 8, 24);
		zx_serdes_apb_bit_write(xpon, 0x34, 0x3d, 8, 8);
		zx_serdes_apb_bit_write(xpon, 0x4c, 0xa0, 8, 8);
		zx_serdes_apb_bit_write(xpon, 0x4c, 0x00, 8, 24);
	} else {
		/* Mode 7: NGPON2_NSYM (XG-PON 10G/2.5G, product_vid=188) */
		zx_serdes_apb_bit_write(xpon, 0x00, 0xf3, 8, 0);
		zx_serdes_apb_bit_write(xpon, 0x08, 0xd0, 8, 0);
		zx_serdes_apb_bit_write(xpon, 0x14, 0x8f, 8, 16);
		zx_serdes_apb_bit_write(xpon, 0x18, 0x95, 8, 16);
		zx_serdes_apb_bit_write(xpon, 0x1c, 0x14, 8, 0);
		zx_serdes_apb_bit_write(xpon, 0x1c, 0xe0, 8, 8);
		zx_serdes_apb_bit_write(xpon, 0x20, 0x48, 8, 24);
		zx_serdes_apb_bit_write(xpon, 0x24, 0x09, 8, 24);
		zx_serdes_apb_bit_write(xpon, 0x34, 0x3d, 8, 8);
		zx_serdes_apb_bit_write(xpon, 0x4c, 0xa0, 8, 8);
		zx_serdes_apb_bit_write(xpon, 0x4c, 0x00, 8, 24);
	}
}

static int zx_pon_clk_reset_init(struct zx_xpon *xpon,
				 enum airoha_xpon_mode mode)
{
	u32 v, ef_save, ef_20c = 0;

	zx_pon_ref_clk_set(xpon, mode);

	if (xpon->top_crm) {
		writel(readl(xpon->top_crm + 0x4c) & ~BIT(24),
		       xpon->top_crm + 0x4c);
		writel(readl(xpon->top_crm + 0x4c) & ~BIT(8),
		       xpon->top_crm + 0x4c);
		udelay(1000);
		writel(readl(xpon->top_crm + 0x4c) | BIT(24),
		       xpon->top_crm + 0x4c);
		udelay(1000);
	}

	zx_pon_serdes_mode_set(xpon, mode);

	if (xpon->top_crm) {
		writel(readl(xpon->top_crm + 0x4c) | BIT(8),
		       xpon->top_crm + 0x4c);
		writel(readl(xpon->top_crm + 0xfc) | BIT(0),
		       xpon->top_crm + 0xfc);
	}

	if (xpon->pon_serdes)
		writel(0xb3e23333U, xpon->pon_serdes + 0x58);
	udelay(1000);

	if (xpon->top_crm) {
		v = (readl(xpon->top_crm + 0x38) & 0xff03ffffU) | 0x00280000U;
		writel(v, xpon->top_crm + 0x38);
		udelay(1000);

		v = (readl(xpon->top_crm + 0x38) & 0xfffc003fU) | 0x00001400U;
		writel(v, xpon->top_crm + 0x38);
		udelay(1000);

		writel(readl(xpon->top_crm + 0x38) | BIT(27),
		       xpon->top_crm + 0x38);
		udelay(1000);

		writel(readl(xpon->top_crm + 0x38) | BIT(31),
		       xpon->top_crm + 0x38);
		udelay(1000);

		writel(readl(xpon->top_crm + 0x38) & ~BIT(31),
		       xpon->top_crm + 0x38);
	}

	if (xpon->efuse) {
		ef_save = readl(xpon->efuse + 0x00);
		writel(ef_save | 0x1U, xpon->efuse + 0x00);
		ef_20c = readl(xpon->efuse + 0x20c) & 0xf000U;
		writel(ef_save, xpon->efuse + 0x00);
	}

	if (xpon->sys_ctrl) {
		v = (readl(xpon->sys_ctrl + 0x10) & 0xffffff0fU) |
		    (ef_20c >> 8);
		writel(v, xpon->sys_ctrl + 0x10);
		writel(readl(xpon->sys_ctrl + 0x10) & ~BIT(11),
		       xpon->sys_ctrl + 0x10);

		v = (readl(xpon->sys_ctrl + 0x20) & 0xffffff0fU) | 0x90U;
		writel(v, xpon->sys_ctrl + 0x20);

		v = (readl(xpon->sys_ctrl + 0x18) & 0xffffffe0U) | 0x1aU;
		writel(v, xpon->sys_ctrl + 0x18);
	}

	return 0;
}

static void zx_xmac_pon_mode_set(struct zx_xpon *xpon,
				 enum airoha_xpon_mode mode)
{
	u32 v;

	v = zx_xmac_read(xpon, XMAC_PON_MODE) & ~0x0fU;
	if (mode == AIROHA_XPON_MODE_XGSPON) {
		zx_xmac_write(xpon, XMAC_PON_MODE, v | 0x7U);
		zx_xmac_write(xpon, XMAC_US_RATE_88E, 0x5U);
	} else {
		zx_xmac_write(xpon, XMAC_PON_MODE, v | 0x3U);
		zx_xmac_write(xpon, XMAC_US_RATE_88E, 0x20U);
	}

	v = zx_xmac_read(xpon, XMAC_DS_WIN_11D) | 0x000ffc00U;
	zx_xmac_write(xpon, XMAC_DS_WIN_11D, v);
}

void zx_xpon_hw_set_upstream_enable(struct zx_xpon *xpon, bool enable)
{
	unsigned long flags;
	u32 v;

	spin_lock_irqsave(&xpon->hw_lock, flags);
	v = zx_xmac_read(xpon, XMAC_US_CFG);
	if (enable)
		v = (v | BIT(1)) & ~(BIT(0) | BIT(3));
	else
		v = (v | BIT(0)) & ~(BIT(1) | BIT(3));
	zx_xmac_write(xpon, XMAC_US_CFG, v);
	spin_unlock_irqrestore(&xpon->hw_lock, flags);
}

void zx_xpon_hw_set_downstream_enable(struct zx_xpon *xpon, bool enable)
{
	unsigned long flags;
	u32 v;

	spin_lock_irqsave(&xpon->hw_lock, flags);
	v = zx_xmac_read(xpon, XMAC_DS_CFG);
	if (enable)
		v |= BIT(0);
	else
		v &= ~BIT(0);
	zx_xmac_write(xpon, XMAC_DS_CFG, v);
	spin_unlock_irqrestore(&xpon->hw_lock, flags);
}

void zx_xpon_hw_set_sn(struct zx_xpon *xpon, const u8 sn[8])
{
	if (zx_xpon_mode_is_epon(xpon->active_mode))
		return;
	zx_xmac_write(xpon, XMAC_SN_HI, get_unaligned_be32(sn));
	zx_xmac_write(xpon, XMAC_SN_LO, get_unaligned_be32(sn + 4));
}

void zx_xpon_hw_set_reg_id(struct zx_xpon *xpon, const u8 reg_id[36])
{
	int i;

	if (zx_xpon_mode_is_epon(xpon->active_mode))
		return;
	for (i = 0; i < 9; i++)
		zx_xmac_write(xpon, XMAC_REG_ID0 + i,
			      get_unaligned_be32(reg_id + i * 4));
}

void zx_xpon_hw_set_onu_state(struct zx_xpon *xpon,
			      enum zx_xgpon_onu_state state, u16 onu_id)
{
	unsigned long flags;
	u32 v;

	if (zx_xpon_mode_is_epon(xpon->active_mode))
		return;
	spin_lock_irqsave(&xpon->hw_lock, flags);
	v = zx_xmac_read(xpon, XMAC_ONU_STATE_ID);
	v = (v & ~0x03ff001fU) |
	    (((u32)(onu_id & 0x3ffU)) << 16) |
	    ((u32)state & 0x1fU);
	zx_xmac_write(xpon, XMAC_ONU_STATE_ID, v);

	v = zx_xmac_read(xpon, XMAC_LINK_EN);
	if (state == ZX_XGPON_O5)
		v |= BIT(16);
	else
		v &= ~(BIT(16) | BIT(0));
	zx_xmac_write(xpon, XMAC_LINK_EN, v);
	spin_unlock_irqrestore(&xpon->hw_lock, flags);
}

void zx_xpon_hw_set_sn_alloc_enable(struct zx_xpon *xpon, bool enable)
{
	unsigned long flags;
	u32 v, alloc_bits;

	if (zx_xpon_mode_is_epon(xpon->active_mode))
		return;
	spin_lock_irqsave(&xpon->hw_lock, flags);
	if (xpon->active_mode == AIROHA_XPON_MODE_XGSPON) {
		alloc_bits = 0x3feU | (enable ? BIT(14) : 0);
		v = (zx_xmac_read(xpon, XMAC_SN_ALLOC0) & 0x0000ffffU) |
		    (alloc_bits << 16);
		zx_xmac_write(xpon, XMAC_SN_ALLOC0, v);
		v = (zx_xmac_read(xpon, XMAC_SN_ALLOC1) & 0x0000ffffU) |
		    (alloc_bits << 16);
		zx_xmac_write(xpon, XMAC_SN_ALLOC1, v);
	} else {
		alloc_bits = 0x3ffU | (enable ? BIT(14) : 0);
		v = (zx_xmac_read(xpon, XMAC_SN_ALLOC0) & 0x0000ffffU) |
		    (alloc_bits << 16);
		zx_xmac_write(xpon, XMAC_SN_ALLOC0, v);
	}
	spin_unlock_irqrestore(&xpon->hw_lock, flags);
}

void zx_xpon_hw_set_default_profiles(struct zx_xpon *xpon)
{
	unsigned long flags;
	u32 v;
	int i;

	if (zx_xpon_mode_is_epon(xpon->active_mode))
		return;
	spin_lock_irqsave(&xpon->hw_lock, flags);
	memset(xpon->burst_profiles, 0, sizeof(xpon->burst_profiles));
	v = zx_xmac_read(xpon, XMAC_PROFILE_EN) & ~0x00000fffU;
	zx_xmac_write(xpon, XMAC_PROFILE_EN, v);

	for (i = 0; i < 4; i++) {
		zx_xmac_write(xpon, XMAC_PROF_CTRL(i), 0x00190808U);
		zx_xmac_write(xpon, XMAC_PROF_PREAM0(i), 0xaaaaaaaaU);
		zx_xmac_write(xpon, XMAC_PROF_PREAM1(i), 0xaaaaaaaaU);
		zx_xmac_write(xpon, XMAC_PROF_DELIM0(i), 0x85b3095fU);
		zx_xmac_write(xpon, XMAC_PROF_DELIM1(i), 0xab5983b2U);
	}
	spin_unlock_irqrestore(&xpon->hw_lock, flags);
}

int zx_xpon_hw_set_profile(struct zx_xpon *xpon, const u8 msg[48])
{
	u8 idx = msg[4] & 0x3;
	bool is_10g_us = !!(msg[4] & BIT(2));
	u8 ver = (msg[4] >> 4) & 0xf;
	u8 fec = msg[5] & 0x1;
	u8 delim_len = msg[6] & 0xf;
	u8 pream_len = msg[15] & 0xf;
	u8 pream_rep = xpon->active_mode == AIROHA_XPON_MODE_XGSPON ?
			       msg[16] : (msg[16] & 0x1f);
	u8 pream[8] = {};
	u8 delim[8] = {};
	unsigned long flags;
	u32 v, ctrl, pream0, pream1, delim0, delim1;

	if (xpon->active_mode == AIROHA_XPON_MODE_XGPON && is_10g_us)
		return -EOPNOTSUPP;
	if (xpon->active_mode == AIROHA_XPON_MODE_XGSPON && !is_10g_us)
		return -EOPNOTSUPP;

	if (pream_len == 0 || pream_len > 8 || delim_len > 8)
		return -EINVAL;

	memcpy(pream, msg + 17, pream_len);
	memcpy(delim, msg + 7, delim_len);

	ctrl = ((u32)pream_rep << 16) | ((u32)delim_len << 8) | pream_len;
	pream0 = get_unaligned_be32(pream);
	pream1 = get_unaligned_be32(pream + 4);
	delim0 = get_unaligned_be32(delim);
	delim1 = get_unaligned_be32(delim + 4);

	spin_lock_irqsave(&xpon->hw_lock, flags);
	v = zx_xmac_read(xpon, XMAC_PROFILE_EN);
	if (xpon->burst_profiles[idx].valid &&
	    xpon->burst_profiles[idx].fec == fec &&
	    xpon->burst_profiles[idx].ctrl == ctrl &&
	    xpon->burst_profiles[idx].pream0 == pream0 &&
	    xpon->burst_profiles[idx].pream1 == pream1 &&
	    xpon->burst_profiles[idx].delim0 == delim0 &&
	    xpon->burst_profiles[idx].delim1 == delim1 &&
	    (v & BIT(idx * 2))) {
		if (((v >> 8) & 0xfU) != ver) {
			v = (v & ~0x00000f00U) | ((u32)ver << 8);
			zx_xmac_write(xpon, XMAC_PROFILE_EN, v);
		}
		spin_unlock_irqrestore(&xpon->hw_lock, flags);
		return 0;
	}

	zx_xmac_write(xpon, XMAC_PROF_CTRL(idx), ctrl);
	zx_xmac_write(xpon, XMAC_PROF_PREAM0(idx), pream0);
	zx_xmac_write(xpon, XMAC_PROF_PREAM1(idx), pream1);
	zx_xmac_write(xpon, XMAC_PROF_DELIM0(idx), delim0);
	zx_xmac_write(xpon, XMAC_PROF_DELIM1(idx), delim1);

	v = (v & ~0x00000f00U) | ((u32)ver << 8);
	v |= BIT(idx * 2);
	if (fec)
		v |= BIT(idx * 2 + 1);
	else
		v &= ~BIT(idx * 2 + 1);
	zx_xmac_write(xpon, XMAC_PROFILE_EN, v);

	xpon->burst_profiles[idx].valid = true;
	xpon->burst_profiles[idx].fec = fec;
	xpon->burst_profiles[idx].ctrl = ctrl;
	xpon->burst_profiles[idx].pream0 = pream0;
	xpon->burst_profiles[idx].pream1 = pream1;
	xpon->burst_profiles[idx].delim0 = delim0;
	xpon->burst_profiles[idx].delim1 = delim1;
	spin_unlock_irqrestore(&xpon->hw_lock, flags);

	return 0;
}

void zx_xpon_hw_set_upstream_speed_para(struct zx_xpon *xpon)
{
	unsigned long flags;

	spin_lock_irqsave(&xpon->hw_lock, flags);
	if (xpon->active_mode == AIROHA_XPON_MODE_XGSPON)
		zx_xmac_write(xpon, XMAC_US_SPEED_PARA, 0xaa18U);
	else
		zx_xmac_write(xpon, XMAC_US_SPEED_PARA, 0x2a86U);
	spin_unlock_irqrestore(&xpon->hw_lock, flags);
}

static void zx_xmac_set_max_pli(struct zx_xpon *xpon, u32 max_tconts)
{
	u32 pli = (max_tconts == 32) ? 0x12cU : 0x320U;
	u32 v = (zx_xmac_read(xpon, XMAC_MAX_PLI) & ~0x1fffU) | pli;

	zx_xmac_write(xpon, XMAC_MAX_PLI, v);
}

u32 zx_xpon_hw_set_random_delay(struct zx_xpon *xpon)
{
	u32 sn_lo = zx_xmac_read(xpon, XMAC_SN_LO);
	u32 sf = zx_xmac_read(xpon, XMAC_SUPERFRAME_CNT);
	u32 rnd;

	get_random_bytes(&rnd, sizeof(rnd));
	rnd = (rnd ^ (sn_lo << 8) ^ sf ^ (u32)jiffies) % 0x1d28fU;
	rnd &= 0x1ffffU;
	zx_xmac_write(xpon, XMAC_RND_DELAY, rnd);
	xpon->random_delay = rnd;
	return rnd;
}

void zx_xpon_hw_set_eqd(struct zx_xpon *xpon, u32 eqd_val, u8 eqd_flag)
{
	unsigned long flags;
	u32 frame_bytes = xpon->active_mode == AIROHA_XPON_MODE_XGSPON ?
				  155520U : 38880U;
	u32 old, cur_bits, target_bits, subbits, byte_off, frames, intra;

	spin_lock_irqsave(&xpon->hw_lock, flags);
	old = zx_xmac_read(xpon, XMAC_EQD);
	intra = old & 0x3ffffU;
	frames = (old >> 18) & 0x1fU;
	subbits = (old >> 23) & 0x7U;
	cur_bits = ((frames * frame_bytes + intra) << 3) + subbits;
	if (xpon->active_mode == AIROHA_XPON_MODE_XGSPON)
		cur_bits >>= 2;

	if (eqd_flag & 0x1)
		target_bits = eqd_val;
	else if (eqd_flag & 0x2)
		target_bits = cur_bits > eqd_val ? cur_bits - eqd_val : 0;
	else
		target_bits = cur_bits + eqd_val;

	xpon->eqd = target_bits;
	if (xpon->active_mode == AIROHA_XPON_MODE_XGSPON)
		target_bits <<= 2;

	subbits = target_bits & 0x7U;
	byte_off = target_bits >> 3;
	frames = (byte_off / frame_bytes) & 0x1fU;
	intra = (byte_off % frame_bytes) & 0x3ffffU;

	zx_xmac_write(xpon, XMAC_EQD,
		      (old & 0xfc000000U) | (subbits << 23) |
		      (frames << 18) | intra);
	spin_unlock_irqrestore(&xpon->hw_lock, flags);
}

void zx_xpon_hw_write_sn_mic(struct zx_xpon *xpon, const u8 mic[8])
{
	unsigned long flags;
	u32 v, opt;

	opt = xpon->active_mode == AIROHA_XPON_MODE_XGSPON ? 3U : 0U;
	spin_lock_irqsave(&xpon->hw_lock, flags);
	v = (zx_xmac_read(xpon, XMAC_SN_MSG_OPT) & 0x00ffffffU) | (opt << 24);
	zx_xmac_write(xpon, XMAC_SN_MSG_OPT, v);
	zx_xmac_write(xpon, XMAC_SN_MIC0, get_unaligned_be32(mic));
	zx_xmac_write(xpon, XMAC_SN_MIC1, get_unaligned_be32(mic + 4));
	v = zx_xmac_read(xpon, XMAC_AUTO_MIC_EN) | BIT(0);
	zx_xmac_write(xpon, XMAC_AUTO_MIC_EN, v);
	spin_unlock_irqrestore(&xpon->hw_lock, flags);
}

void zx_xpon_hw_write_reg_mic(struct zx_xpon *xpon, const u8 mic[8])
{
	unsigned long flags;

	spin_lock_irqsave(&xpon->hw_lock, flags);
	zx_xmac_write(xpon, XMAC_REG_MIC0, get_unaligned_be32(mic));
	zx_xmac_write(xpon, XMAC_REG_MIC1, get_unaligned_be32(mic + 4));
	spin_unlock_irqrestore(&xpon->hw_lock, flags);
}

void zx_xpon_hw_write_ack_mic(struct zx_xpon *xpon, const u8 mic[8])
{
	unsigned long flags;
	u32 v;

	spin_lock_irqsave(&xpon->hw_lock, flags);
	zx_xmac_write(xpon, XMAC_ACK_MIC0, get_unaligned_be32(mic));
	zx_xmac_write(xpon, XMAC_ACK_MIC1, get_unaligned_be32(mic + 4));
	v = zx_xmac_read(xpon, XMAC_AUTO_MIC_EN) | BIT(1);
	zx_xmac_write(xpon, XMAC_AUTO_MIC_EN, v);
	spin_unlock_irqrestore(&xpon->hw_lock, flags);
}

void zx_xpon_hw_write_unicast_key(struct zx_xpon *xpon, const u8 key[16],
				  u8 key_idx)
{
	unsigned long flags;
	u32 v;
	int i;

	spin_lock_irqsave(&xpon->hw_lock, flags);
	for (i = 0; i < 100; i++) {
		v = zx_xmac_read(xpon, XMAC_UKEY_CTRL);
		if (!(v & BIT(29)))
			break;
		udelay(1);
	}
	for (i = 0; i < 4; i++)
		zx_xmac_write(xpon, XMAC_UKEY_DATA0 + i,
			      get_unaligned_be32(key + i * 4));
	v = (v & 0x1fffffffU) | (((u32)(key_idx & 0x3U)) << 30) | BIT(29);
	zx_xmac_write(xpon, XMAC_UKEY_CTRL, v);
	for (i = 0; i < 100; i++) {
		if (!(zx_xmac_read(xpon, XMAC_UKEY_CTRL) & BIT(0)))
			break;
		udelay(1);
	}
	spin_unlock_irqrestore(&xpon->hw_lock, flags);
}

void zx_xpon_hw_write_ugemt_key(struct zx_xpon *xpon, const u8 key[16],
				u8 key_idx)
{
	unsigned long flags;
	u32 v;

	spin_lock_irqsave(&xpon->hw_lock, flags);
	v = zx_xmac_read(xpon, XMAC_UGEM_KEY_CTRL) & ~BIT(2);
	zx_xmac_write(xpon, XMAC_UGEM_KEY_CTRL, v);

	zx_xmac_write(xpon, XMAC_UGEM_KEY_D0, get_unaligned_be32(key));
	zx_xmac_write(xpon, XMAC_UGEM_KEY_D1, get_unaligned_be32(key + 4));
	zx_xmac_write(xpon, XMAC_UGEM_KEY_D2, get_unaligned_be32(key + 8));
	zx_xmac_write(xpon, XMAC_UGEM_KEY_D3, get_unaligned_be32(key + 12));

	v = (v & ~0x3U) | (key_idx & 0x3U) | BIT(2);
	zx_xmac_write(xpon, XMAC_UGEM_KEY_CTRL, v);
	spin_unlock_irqrestore(&xpon->hw_lock, flags);
}

void zx_xpon_hw_clear_ugemt_key(struct zx_xpon *xpon)
{
	unsigned long flags;
	u32 v;

	spin_lock_irqsave(&xpon->hw_lock, flags);
	v = zx_xmac_read(xpon, XMAC_UGEM_KEY_CTRL) & ~BIT(2);
	zx_xmac_write(xpon, XMAC_UGEM_KEY_CTRL, v);
	spin_unlock_irqrestore(&xpon->hw_lock, flags);
}

static void zx_xmac_write_tcont_slot_locked(struct zx_xpon *xpon, u8 slot,
					    u16 alloc_id, bool enable)
{
	u32 hw_idx, reg, val, entry;

	if (slot >= ZX_XPON_MAX_TCONTS)
		return;

	/* Hardware slot 0 -> 0x1650f[15:0]; 0x1650f[31:16] is reserved;
	 * data slots 1..31 -> hw_idx 2..32 (0x16510[15:0] .. 0x1651f[15:0]).
	 */
	hw_idx = slot ? ((u32)slot + 1U) : 0U;
	reg = XMAC_TCONT_BASE + (hw_idx >> 1);
	val = zx_xmac_read(xpon, reg);
	entry = (alloc_id & 0x3fffU) | (enable ? BIT(14) : 0);

	if (hw_idx & 1U)
		val = (val & 0x0000ffffU) | (entry << 16);
	else
		val = (val & 0xffff0000U) | entry;
	zx_xmac_write(xpon, reg, val);
}

int zx_xpon_hw_gem_enable_ds(struct zx_xpon *xpon, u16 gem_id, bool multicast)
{
	unsigned long flags;
	u32 data = 0;
	int i;

	spin_lock_irqsave(&xpon->hw_lock, flags);
	if (multicast)
		zx_xmac_write(xpon, XMAC_DGEM_CTRL,
			      zx_xmac_read(xpon, XMAC_DGEM_CTRL) | BIT(0));
	zx_xmac_write(xpon, XMAC_DGEM_CMD, (gem_id & 0xffffU) | BIT(27));
	for (i = 0; i < 4096; i++) {
		if (zx_xmac_read(xpon, XMAC_DGEM_BUSY))
			break;
	}
	data = zx_xmac_read(xpon, XMAC_DGEM_DATA);
	data |= multicast ? BIT(0) : BIT(1);

	zx_xmac_write(xpon, XMAC_DGEM_CMD, gem_id & 0xffffU);
	zx_xmac_write(xpon, XMAC_DGEM_DATA, data);
	for (i = 0; i < 4096; i++) {
		if (zx_xmac_read(xpon, XMAC_DGEM_BUSY))
			break;
	}
	spin_unlock_irqrestore(&xpon->hw_lock, flags);
	return 0;
}

int zx_xpon_hw_gem_disable_ds(struct zx_xpon *xpon, u16 gem_id)
{
	unsigned long flags;
	u32 data = 0;
	int i;

	if (xpon->onu_id_valid && gem_id == xpon->omcc_gem_id)
		return 0;

	spin_lock_irqsave(&xpon->hw_lock, flags);
	zx_xmac_write(xpon, XMAC_DGEM_CMD, (gem_id & 0xffffU) | BIT(27));
	for (i = 0; i < 4096; i++) {
		if (zx_xmac_read(xpon, XMAC_DGEM_BUSY))
			break;
	}
	data = zx_xmac_read(xpon, XMAC_DGEM_DATA);
	data &= ~(BIT(0) | BIT(1));

	zx_xmac_write(xpon, XMAC_DGEM_CMD, gem_id & 0xffffU);
	zx_xmac_write(xpon, XMAC_DGEM_DATA, data);
	for (i = 0; i < 4096; i++) {
		if (zx_xmac_read(xpon, XMAC_DGEM_BUSY))
			break;
	}
	spin_unlock_irqrestore(&xpon->hw_lock, flags);
	return 0;
}

void zx_xpon_hw_gem_set_us_aes(struct zx_xpon *xpon, u16 gem_id, bool enable)
{
	unsigned long flags;
	int i;

	if (gem_id >= 0xffffU)
		return;

	spin_lock_irqsave(&xpon->hw_lock, flags);
	zx_xmac_write(xpon, XMAC_UGEM_CMD, gem_id & 0xffffU);
	zx_xmac_write(xpon, XMAC_UGEM_DATA, enable ? 1U : 0U);
	for (i = 0; i < 4096; i++) {
		if (zx_xmac_read(xpon, XMAC_UGEM_BUSY))
			break;
	}
	spin_unlock_irqrestore(&xpon->hw_lock, flags);
}

int zx_xpon_hw_tcont_find(struct zx_xpon *xpon, u16 alloc_id)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&xpon->hw_lock, flags);
	for (i = 1; i < ZX_XPON_MAX_TCONTS; i++) {
		if (xpon->tconts[i].active &&
		    xpon->tconts[i].alloc_id == alloc_id) {
			spin_unlock_irqrestore(&xpon->hw_lock, flags);
			return i;
		}
	}
	if (xpon->tconts[0].active && xpon->tconts[0].alloc_id == alloc_id) {
		spin_unlock_irqrestore(&xpon->hw_lock, flags);
		return 0;
	}
	spin_unlock_irqrestore(&xpon->hw_lock, flags);
	return -ENOENT;
}

int zx_xpon_hw_create_omcc(struct zx_xpon *xpon, u16 onu_id)
{
	unsigned long flags;
	u32 v;

	spin_lock_irqsave(&xpon->hw_lock, flags);
	zx_xmac_write_tcont_slot_locked(xpon, 0, onu_id, true);
	xpon->tconts[0].active = true;
	xpon->tconts[0].alloc_id = onu_id;
	xpon->omcc_gem_id = onu_id;

	v = (zx_xmac_read(xpon, XMAC_OMCC_GEM_ID) & 0xffff0000U) |
	    (onu_id & 0xffffU);
	zx_xmac_write(xpon, XMAC_OMCC_GEM_ID, v);
	spin_unlock_irqrestore(&xpon->hw_lock, flags);

	zx_xpon_hw_gem_set_us_aes(xpon, onu_id, false);
	zx_xpon_hw_gem_enable_ds(xpon, onu_id, false);
	return 0;
}

int zx_xpon_hw_tcont_alloc(struct zx_xpon *xpon, u16 alloc_id)
{
	unsigned long flags;
	int i, free_slot = -ENOSPC;

	spin_lock_irqsave(&xpon->hw_lock, flags);
	for (i = 1; i < ZX_XPON_MAX_TCONTS; i++) {
		if (xpon->tconts[i].active &&
		    xpon->tconts[i].alloc_id == alloc_id) {
			spin_unlock_irqrestore(&xpon->hw_lock, flags);
			return i;
		}
		if (!xpon->tconts[i].active && free_slot < 0)
			free_slot = i;
	}
	if (free_slot > 0) {
		zx_xmac_write_tcont_slot_locked(xpon, free_slot, alloc_id, true);
		xpon->tconts[free_slot].active = true;
		xpon->tconts[free_slot].alloc_id = alloc_id;
	}
	spin_unlock_irqrestore(&xpon->hw_lock, flags);
	return free_slot;
}

void zx_xpon_hw_tcont_remove(struct zx_xpon *xpon, u16 alloc_id)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&xpon->hw_lock, flags);
	for (i = 1; i < ZX_XPON_MAX_TCONTS; i++) {
		if (xpon->tconts[i].active &&
		    xpon->tconts[i].alloc_id == alloc_id) {
			zx_xmac_write_tcont_slot_locked(xpon, i, 0, false);
			xpon->tconts[i].active = false;
			xpon->tconts[i].alloc_id = 0;
		}
	}
	spin_unlock_irqrestore(&xpon->hw_lock, flags);
}

void zx_xpon_hw_tcont_clear_all(struct zx_xpon *xpon)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&xpon->hw_lock, flags);
	for (i = 0; i < ZX_XPON_MAX_TCONTS; i++) {
		zx_xmac_write_tcont_slot_locked(xpon, i, 0, false);
		xpon->tconts[i].active = false;
		xpon->tconts[i].alloc_id = 0;
	}
	zx_xmac_write(xpon, XMAC_OMCC_GEM_ID,
		      zx_xmac_read(xpon, XMAC_OMCC_GEM_ID) & 0xffff0000U);
	spin_unlock_irqrestore(&xpon->hw_lock, flags);
}

int zx_xpon_hw_send_ploam(struct zx_xpon *xpon, const u8 msg[48])
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&xpon->hw_lock, flags);
	for (i = 0; i < 32; i++) {
		if (!(zx_xmac_read(xpon, XMAC_PLOAM_TX_KICK) & BIT(0)))
			break;
		udelay(2);
	}
	for (i = 0; i < 12; i++)
		zx_xmac_write(xpon, XMAC_PLOAM_TX_DATA0 + i,
			      get_unaligned_be32(msg + i * 4));
	zx_xmac_write(xpon, XMAC_PLOAM_TX_KICK, 1U);
	for (i = 0; i < 32; i++) {
		if (!(zx_xmac_read(xpon, XMAC_PLOAM_TX_KICK) & BIT(0)))
			break;
		udelay(2);
	}
	spin_unlock_irqrestore(&xpon->hw_lock, flags);

	xpon->stats.ploamu_tx++;
	memcpy(xpon->stats.last_ploamu, msg, 48);
	return 0;
}

int zx_xpon_hw_read_ploam(struct zx_xpon *xpon, u8 msg[48])
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&xpon->hw_lock, flags);
	if (!(zx_xmac_read(xpon, XMAC_PLOAM_RX_RDY) & BIT(0))) {
		spin_unlock_irqrestore(&xpon->hw_lock, flags);
		return -EAGAIN;
	}
	for (i = 0; i < 12; i++) {
		u32 w = zx_xmac_read(xpon, XMAC_PLOAM_RX_DATA0 + i);

		put_unaligned_be32(w, msg + i * 4);
	}
	zx_xmac_write(xpon, XMAC_PLOAM_RX_RDY, 0);
	spin_unlock_irqrestore(&xpon->hw_lock, flags);

	xpon->stats.ploamd_rx++;
	memcpy(xpon->stats.last_ploamd, msg, 48);
	return 0;
}

static int zx_usch_ram_write_u32(u32 ram, u32 idx, u32 val)
{
	u32 st;
	int t;

	for (t = 0; t < 1000; t++) {
		st = zx279131_eth_pp_read(0x1c018U);
		if (st & 1)
			break;
		udelay(2);
	}
	zx279131_eth_pp_write(0x1c014U, ((ram & 0xfU) << 22) | (idx & 0xfffffU));
	for (t = 0; t < 1000; t++) {
		st = zx279131_eth_pp_read(0x1c018U);
		if (st & 1)
			break;
		udelay(2);
	}
	zx279131_eth_pp_write(0x1c01cU, val);
	return 0;
}

static u32 zx_usch_ram_read_u32(u32 ram, u32 idx)
{
	u32 st, v = 0;
	int t;

	for (t = 0; t < 1000; t++) {
		st = zx279131_eth_pp_read(0x1c018U);
		if (st & 1)
			break;
		udelay(2);
	}
	zx279131_eth_pp_write(0x1c014U, (1U << 27) | ((ram & 0xfU) << 22) | (idx & 0xfffffU));
	for (t = 0; t < 1000; t++) {
		st = zx279131_eth_pp_read(0x1c018U);
		if (st & 1)
			break;
		udelay(2);
	}
	v = zx279131_eth_pp_read(0x1c01cU);
	return v;
}

static void *g_xpon_ptr;
static void zx_epon_write_mac(struct zx_xpon *xpon, const u8 *mac);
static void pp_cmd_cla_read(u32 ram, u32 addr, u32 *out, int n)
{
	u32 st;
	int i, t;

	for (t = 0; t < 2000; t++) {
		st = zx279131_eth_pp_read(0x4338U);
		if (st & 1)
			break;
		udelay(1);
	}
	zx279131_eth_pp_write(0x4334U, (1U << 27) | ((ram & 0x1fU) << 21) | (addr & 0x1fffffU));
	for (t = 0; t < 2000; t++) {
		st = zx279131_eth_pp_read(0x4338U);
		if (st & 1)
			break;
		udelay(1);
	}
	for (i = 0; i < n && i < 20; i++)
		out[i] = zx279131_eth_pp_read(0x433cU + i * 4U);
}

static int pp_cmd_set(const char *val, const struct kernel_param *kp)
{
	unsigned int a, b, c, cnt, k;
	char op;

	if (sscanf(val, " %c", &op) != 1)
		return -EINVAL;
	if (op == 'w' && sscanf(val, " w %x %x", &a, &b) == 2) {
		zx279131_eth_pp_write(a, b);
		pr_info("pp_cmd w %05x -> %08x (now %08x)\n", a, b, zx279131_eth_pp_read(a));
		return 0;
	}
	if (op == 'r' && sscanf(val, " r %x", &a) == 1) {
		pr_info("pp_cmd r %05x = %08x\n", a, zx279131_eth_pp_read(a));
		return 0;
	}
	if (op == 's' && sscanf(val, " s %u %u %x %u", &a, &b, &c, &cnt) == 4) {
		for (k = 0; k < cnt && k < 512U; k++)
			zx_usch_ram_write_u32(a, b + k, c);
		pr_info("pp_cmd usch write ram%u start%u val=%x cnt=%u\n", a, b, c, cnt);
		return 0;
	}
	if (op == 'u' && sscanf(val, " u %u %u %u", &a, &b, &cnt) == 3) {
		for (k = 0; k < cnt && k < 256U; k += 8) {
			pr_info("USCHR ram%u [%u..%u]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
				a, b + k, b + k + 7,
				zx_usch_ram_read_u32(a, b + k),
				zx_usch_ram_read_u32(a, b + k + 1),
				zx_usch_ram_read_u32(a, b + k + 2),
				zx_usch_ram_read_u32(a, b + k + 3),
				zx_usch_ram_read_u32(a, b + k + 4),
				zx_usch_ram_read_u32(a, b + k + 5),
				zx_usch_ram_read_u32(a, b + k + 6),
				zx_usch_ram_read_u32(a, b + k + 7));
		}
		return 0;
	}
	if (op == 'm' && g_xpon_ptr) {
		struct zx_xpon *x = g_xpon_ptr;
		const u8 *mac = x->pon_netdev ? x->pon_netdev->dev_addr : NULL;
		u32 lo, hi;
		u8 slot = (unsigned char)b; /* optional slot arg: m <slot> */

		if (!mac || !is_valid_ether_addr(mac)) {
			pr_info("onu_mac: invalid pon mac\n");
			return -EINVAL;
		}
		if (!slot || slot >= 16)
			slot = 1;
		/* EMAC MAC (keep LLID in low16 of HI) */
		zx_epon_write_mac(x, mac);
		lo = ((u32)mac[2] << 24) | ((u32)mac[3] << 16) | ((u32)mac[4] << 8) | mac[5];
		hi = ((u32)mac[0] << 8) | mac[1];
		/* PP ONU MAC slots */
		{
			u32 lo_off = (slot < 8) ? (0x0004U + slot * 8U) : (0x04a0U + (slot - 8U) * 8U);
			u32 hi_off = (slot < 8) ? (0x0008U + slot * 8U) : (0x04a4U + (slot - 8U) * 8U);
			u32 cur;
			zx279131_eth_pp_write(lo_off, lo);
			cur = zx279131_eth_pp_read(hi_off) & 0xffff0000U;
			zx279131_eth_pp_write(hi_off, cur | hi);
		}
		/* Switch ONU MAC slots: SW 0x00140 + slot*8 */
		{
			u32 soff = 0x00140U + (u32)slot * 8U;
			u32 cur;
			zx279131_eth_sw_write(soff, lo);
			cur = zx279131_eth_sw_read(soff + 4U) & 0xffff0000U;
			zx279131_eth_sw_write(soff + 4U, cur | hi);
		}
		pr_info("onu_mac slot%u programmed mac=%pM pp=%08x/%08x sw=%08x/%08x emac=%08x/%08x\n",
			slot, mac,
			zx279131_eth_pp_read((slot < 8) ? (0x0004U + slot * 8U) : (0x04a0U + (slot - 8U) * 8U)),
			zx279131_eth_pp_read((slot < 8) ? (0x0008U + slot * 8U) : (0x04a4U + (slot - 8U) * 8U)),
			zx279131_eth_sw_read(0x00140U + (u32)slot * 8U),
			zx279131_eth_sw_read(0x00144U + (u32)slot * 8U),
			readl(x->pon_base + 0x180048U), readl(x->pon_base + 0x18004cU));
		return 0;
	}
	if ((op == 'e' || op == 'E') && g_xpon_ptr) {
		struct zx_xpon *x = g_xpon_ptr;
		if (op == 'e' && sscanf(val, " e %x", &a) == 1) {
			pr_info("pon_reg r %06x = %08x\n", a, readl(x->pon_base + a));
			return 0;
		}
		if (op == 'E' && sscanf(val, " E %x %x", &a, &b) == 2) {
			writel(b, x->pon_base + a);
			pr_info("pon_reg w %06x = %08x (now %08x)\n", a, b, readl(x->pon_base + a));
			return 0;
		}
	}
	if (op == 'c') {
		unsigned int ram, start, cnt, nw = 18, i, k;
		u32 b[20];
		if (sscanf(val, " c %u %u %u %u", &ram, &start, &cnt, &nw) >= 3) {
			if (nw > 18) nw = 18;
			for (i = 0; i < cnt && i < 512U; i++) {
				int nonzero = 0;
				pp_cmd_cla_read(ram, start + i, b, (int)nw);
				for (k = 0; k < nw; k++)
					if (b[k]) nonzero = 1;
				if (!nonzero) continue;
				pr_info("CLR r%u a%u: %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
					ram, start + i, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8]);
				pr_info("CLR2 r%u a%u: %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
					ram, start + i, b[9], b[10], b[11], b[12], b[13], b[14], b[15], b[16], b[17]);
			}
			return 0;
		}
	}
	return -EINVAL;
}
static const struct kernel_param_ops pp_cmd_ops = { .set = pp_cmd_set };
module_param_cb(pp_cmd, &pp_cmd_ops, NULL, 0600);
MODULE_PARM_DESC(pp_cmd, "runtime PP/USCH debug: w off val | s ram start val cnt | u ram start cnt");

static uint epon_reg_fix;
module_param(epon_reg_fix, uint, 0644);
MODULE_PARM_DESC(epon_reg_fix, "Apply vendor-derived EPON EMAC config regs (live diff)");

static uint epon_pp_fix;
module_param(epon_pp_fix, uint, 0644);
MODULE_PARM_DESC(epon_pp_fix, "Apply vendor-derived PP 0x1c000 bit4 for EPON");

static inline bool zx_epon_is_sym(enum airoha_xpon_mode mode)
{
	return mode == AIROHA_XPON_MODE_EPON_10G_10G;
}

static u32 zx_epon_block_base(enum airoha_xpon_mode mode)
{
	return zx_epon_is_sym(mode) ? 0x1c0000U : 0x180000U;
}

static u32 zx_epon_llid_reg_off(enum airoha_xpon_mode mode)
{
	return zx_epon_block_base(mode) +
	       (zx_epon_is_sym(mode) ? 0x0008U : 0x0004U);
}

static void zx_epon_write_mac(struct zx_xpon *xpon, const u8 *mac)
{
	u32 reg0, reg1, r0, r1;

	if (!xpon->pon_base || !mac || zx_epon_is_sym(xpon->active_mode))
		return;

	reg0 = EPON_ASYM_REG(EPON_EMAC_MAC_HI);
	reg1 = EPON_ASYM_REG(EPON_EMAC_MAC_LO);

	/* Preserve HW-assigned 16-bit LLID in low half of reg0 */
	r0 = (readl(xpon->pon_base + reg0) & 0x0000ffffU) |
	     ((u32)mac[0] << 24) | ((u32)mac[1] << 16);
	r1 = ((u32)mac[2] << 24) | ((u32)mac[3] << 16) |
	     ((u32)mac[4] << 8) | (u32)mac[5];
	writel(r0, xpon->pon_base + reg0);
	writel(r1, xpon->pon_base + reg1);
}

void zx_epon_sync_mac_hw(struct zx_xpon *xpon)
{
	const u8 *mac;
	u32 lo, hi, slot = 1U, cur;

	if (!xpon || !xpon->pon_netdev || !xpon->pon_base)
		return;
	mac = xpon->pon_netdev->dev_addr;
	if (!is_valid_ether_addr(mac))
		return;

	zx_epon_write_mac(xpon, mac);
	lo = ((u32)mac[2] << 24) | ((u32)mac[3] << 16) | ((u32)mac[4] << 8) | mac[5];
	hi = ((u32)mac[0] << 8) | mac[1];

	/* ONU MAC slot 1 in PP & switch */
	zx279131_eth_pp_write(0x000cU, lo);
	cur = zx279131_eth_pp_read(0x0010U) & 0xffff0000U;
	zx279131_eth_pp_write(0x0010U, cur | hi);
	zx279131_eth_sw_write(0x00148U, lo);
	cur = zx279131_eth_sw_read(0x0014cU) & 0xffff0000U;
	zx279131_eth_sw_write(0x0014cU, cur | hi);
	(void)slot;
}

static void zx_epon_random_delay(struct zx_xpon *xpon)
{
	u32 val;

	if (zx_epon_is_sym(xpon->active_mode)) {
		u32 off = EPON_SYM_REG(0x006c);

		val = readl(xpon->pon_base + off);
		val = (val & ~0x03ff0000U) |
		      ((get_random_u32() & 0x3ffU) << 16);
		writel(val, xpon->pon_base + off);
	} else {
		u32 off = EPON_ASYM_REG(EPON_EMAC_RDM);

		val = readl(xpon->pon_base + off);
		val = (val & ~0x00ff0000U) | BIT(23) |
		      ((get_random_u32() % 127U) << 16);
		writel(val, xpon->pon_base + off);
	}
}

static void zx_epon_wait_llid_down(struct zx_xpon *xpon, u32 llid_off)
{
	int i;

	for (i = 0; i < 40; i++) {
		if (!((readl(xpon->pon_base + llid_off) >> 8) & 0xffU))
			break;
		usleep_range(500, 1000);
	}
}

static void zx_epon_set_connect(struct zx_xpon *xpon, bool enable)
{
	enum airoha_xpon_mode mode = xpon->active_mode;
	void __iomem *base = xpon->pon_base;
	u32 llid = zx_epon_llid_reg_off(mode);
	u32 ctrl = zx_epon_block_base(mode) + EPON_EMAC_CTRL;

	if (mode == AIROHA_XPON_MODE_EPON_10G_10G) {
		if (enable) {
			writel(readl(base + llid) | BIT(0), base + llid);
			writel((readl(base + 0x1c0a44) & ~0x3U) | 0x3U,
			       base + 0x1c0a44);
			writel((readl(base + 0x1c0a44) & ~0x3U) | 0x2U,
			       base + 0x1c0a44);
			writel(readl(base + ctrl) | BIT(0), base + ctrl);
			writel(readl(base + EPON_RX_FEC) | BIT(0),
			       base + EPON_RX_FEC);
		} else {
			writel(readl(base + ctrl) & ~BIT(0), base + ctrl);
			zx_epon_wait_llid_down(xpon, ctrl);
			writel(readl(base + llid) & ~BIT(0), base + llid);
			writel(readl(base + EPON_RX_FEC) & ~BIT(0),
			       base + EPON_RX_FEC);
		}
		return;
	}

	if (enable) {
		writel(0U, base + EPON_ASYM_REG(EPON_EMAC_HOLD));
		writel(readl(base + llid) | BIT(0), base + llid);
		writel(readl(base + EPON_ASYM_REG(EPON_EMAC_LASER)) & ~BIT(31),
		       base + EPON_ASYM_REG(EPON_EMAC_LASER));
		if (mode == AIROHA_XPON_MODE_EPON_10G_1G) {
			writel(readl(base + ctrl) | BIT(1), base + ctrl);
			writel(1U, base + EPON_RX_FEC);
		} else {
			writel(readl(base + ctrl) | BIT(1) | BIT(0),
			       base + ctrl);
		}
	} else {
		writel(1U, base + EPON_ASYM_REG(EPON_EMAC_HOLD));
		writel(readl(base + llid) & ~BIT(0), base + llid);
		zx_epon_wait_llid_down(xpon, llid);
		if (mode == AIROHA_XPON_MODE_EPON_10G_1G) {
			writel(readl(base + ctrl) & ~BIT(1), base + ctrl);
			writel(0U, base + EPON_RX_FEC);
		} else {
			writel(readl(base + ctrl) & ~(BIT(1) | BIT(0)),
			       base + ctrl);
		}
		writel(0x50U, base + EPON_ASYM_REG(EPON_EMAC_SRESET));
	}
}

static void zx_epon_hw_init(struct zx_xpon *xpon, enum airoha_xpon_mode mode)
{
	void __iomem *base = xpon->pon_base;

	xpon->epon.llid_valid = false;
	xpon->epon.llid = 0;
	xpon->epon.llid_idx = 0;
	xpon->epon.mpcp_state = ZX_EPON_MPCP_WAIT;
	xpon->epon.last_event = 0;
	xpon->epon.last_alarm = 0;
	xpon->epon.eop_err_cnt = 0;

	writel(1U, base + 0x80);

	if (mode == AIROHA_XPON_MODE_EPON_10G_10G) {
		/* 10G-EPON symmetric (10G/10G): 0x1c0000 EMAC block */
		writel(EPON_TOP_MODE_10G_SYM_INIT, base + PON_TOP_MODE_REG);
		writel(0x00000006U, base + EPON_SYM_REG(0x0004));
		writel(0x00000000U, base + 0x200880U);
		writel(0x00000001U, base + 0x1c0084U);
		writel(0x000000c9U, base + EPON_EMAC_RDM);
		writel(0x80000003U, base + 0x1c0110U);
		writel(0x00000000U, base + 0x1c0014U);
		writel(0x00000000U, base + 0x1c0018U);
		writel(0x6f00100bU, base + 0x1c0a48U);
		writel(0x00000002U, base + 0x1c0a40U);
		writel(0x00000034U, base + 0x1c0048U);
		writel(0xffffff00U, base + 0x2009fcU);
		writel(0xffffff7eU, base + 0x200a00U);
		writel(0xc1900000U, base + 0x1c005cU);
		writel(0x61a88158U, base + 0x68U);
		writel(0x00000002U, base + 0x1c0064U);
		writel(0x00000003U, base + 0x1c064cU);
		writel(0x001b300cU, base + 0x1c0074U);
		writel(0x0000070cU, base + 0x1c00dcU);
		zx_epon_random_delay(xpon);
		writel(EPON_TOP_MODE_10G_SYM_RUN, base + PON_TOP_MODE_REG);
		writel(0U, base + 0x2008c0U);
		writel(1U, base + 0x200888U);
	} else if (mode == AIROHA_XPON_MODE_EPON_10G_1G) {
		/*
		 * 10G-EPON asymmetric (10G DS / 1G US) - 0x180000 EMAC block.
		 * Sequence from community 420-net-zx279133-pon.patch
		 * (OEM zte_xeaspon.ko::xemac_init), then calibrated against
		 * live F4610U 4.1.25 vendor firmware register dumps.
		 */
		writel(EPON_TOP_MODE_10G_ASYM_INIT, base + PON_TOP_MODE_REG);
		writel(0U, base + EPON_RX_FEC);
		udelay(50);
		writel(0U, base + EPON_ASYM_REG(EPON_EMAC_HOLD));
		writel(0x50U, base + EPON_ASYM_REG(EPON_EMAC_SRESET));
		writel(0x000000c9U, base + EPON_EMAC_RDM);
		writel(0x61a88158U, base + 0x68U);
		writel(0x00000bd8U, base + 0x6cU);
		writel(0x00000300U, base + 0x20U);
		writel(0x00000001U, base + EPON_ASYM_REG(EPON_EMAC_MAC_LO));
		writel(0x000003e8U, base + EPON_ASYM_REG(EPON_EMAC_TO));
		/* live ZX279131 value (ZX279133 patch uses 0x2b200000) */
		writel(0x26202020U, base + EPON_ASYM_REG(EPON_EMAC_CFG7));
		writel(0x01010101U, base + EPON_ASYM_REG(EPON_EMAC_CFG9));
		/* live ZX279131 value (ZX279133 patch uses 0x010041cb) */
		writel(0x010040cbU, base + EPON_ASYM_REG(EPON_EMAC_CTRL));
		writel(0x00000006U, base + EPON_ASYM_REG(EPON_EMAC_CFG8));
		writel(0x003c0001U, base + EPON_ASYM_REG(EPON_EMAC_LLID0));
		writel(0x41900000U, base + EPON_ASYM_REG(EPON_EMAC_CFG1));
		writel(0x00000000U, base + EPON_ASYM_REG(EPON_EMAC_CFG5));
		writel(0x0000ff00U, base + EPON_ASYM_REG(EPON_EMAC_CFG6));
		writel(0xffffff7eU, base + EPON_RX_FEC_CFG5);
		writel(0x00000001U, base + EPON_UOPC_CFG);
		writel(readl(base + EPON_ASYM_REG(EPON_EMAC_CFG10)) | BIT(13),
		       base + EPON_ASYM_REG(EPON_EMAC_CFG10));
		writel(0x80000003U, base + EPON_ASYM_REG(EPON_EMAC_RATE));
		writel(EPON_TOP_MODE_10G_ASYM_RUN, base + PON_TOP_MODE_REG);
		zx_epon_random_delay(xpon);
		writel(0U, base + EPON_RX_FEC_CFG2);
		writel(0x7cU, base + EPON_RX_FEC_CFG3);
		/* RS(255,223) FEC RX on 10G downstream */
		writel(0U, base + EPON_RX_FEC_CFG4);
		writel(1U, base + EPON_RX_FEC_CFG1);
	} else {
		/* 1G-EPON (1.25G/1.25G) */
		writel(EPON_TOP_MODE_1G_INIT, base + PON_TOP_MODE_REG);
		writel(0x000000c8U, base + EPON_EMAC_RDM);
		writel(0x61a88158U, base + 0x68U);
		writel(0x00000bd8U, base + 0x6cU);
		writel(0x00000300U, base + 0x20U);
		writel(0x00000001U, base + EPON_ASYM_REG(EPON_EMAC_MAC_LO));
		writel(0x000003e8U, base + EPON_ASYM_REG(EPON_EMAC_TO));
		writel(0x26202020U, base + EPON_ASYM_REG(EPON_EMAC_CFG7));
		writel(0x01010101U, base + EPON_ASYM_REG(EPON_EMAC_CFG9));
		writel(0x01004088U, base + EPON_ASYM_REG(EPON_EMAC_CTRL));
		writel(0x00000006U, base + EPON_ASYM_REG(EPON_EMAC_CFG8));
		writel(0x003c0001U, base + EPON_ASYM_REG(EPON_EMAC_LLID0));
		writel(0x41900000U, base + EPON_ASYM_REG(EPON_EMAC_CFG1));
		writel(readl(base + EPON_ASYM_REG(EPON_EMAC_CFG10)) | BIT(13),
		       base + EPON_ASYM_REG(EPON_EMAC_CFG10));
		writel(0x00000000U, base + EPON_ASYM_REG(EPON_EMAC_CFG5));
		writel(0x00000000U, base + EPON_ASYM_REG(EPON_EMAC_CFG6));
		writel(0x80000003U, base + EPON_ASYM_REG(EPON_EMAC_RATE));
		zx_epon_random_delay(xpon);
		writel(EPON_TOP_MODE_1G_RUN, base + PON_TOP_MODE_REG);
	}
}

void zx_xpon_epon_poll_locked(struct zx_xpon *xpon)
{
	enum airoha_xpon_mode mode = xpon->active_mode;
	void __iomem *base = xpon->pon_base;
	u32 llid_off, reg, mask, ev, al;
	u16 idx, llid;

	if (!xpon->hw_initialized || !xpon->pon_base)
		return;

	llid_off = zx_epon_llid_reg_off(mode);
	xpon->phy_ready = zx_xpon_hw_serdes_rx_ready(xpon);
	xpon->rx_active = xpon->phy_ready;

	ev = readl(base + (zx_epon_is_sym(mode) ?
			   EPON_SYM_REG(EPON_EMAC_EVT) :
			   EPON_ASYM_REG(EPON_EMAC_EVT)));
	al = readl(base + (zx_epon_is_sym(mode) ?
			   EPON_SYM_REG(EPON_EMAC_ALM) :
			   EPON_ASYM_REG(EPON_EMAC_ALM)));
	if (zx_epon_is_sym(mode)) {
		(void)readl(base + 0x200a04U);
		(void)readl(base + 0x200a08U);
	} else {
		(void)readl(base + EPON_RX_FEC_STA);
		(void)readl(base + EPON_RX_FEC_ALM);
	}
	if (ev)
		xpon->epon.last_event = ev;
	if (al)
		xpon->epon.last_alarm = al;
	if (!zx_epon_is_sym(mode) && (al & BIT(2))) {
		xpon->epon.eop_err_cnt++;
		dev_warn_ratelimited(xpon->dev,
				     "EPON EMAC EOP ERR alarm (cnt=%u al=0x%08x)\n",
				     xpon->epon.eop_err_cnt, al);
	}

	/* OEM zte_xeaspon: on low event bits update 0x180368 from 0x180024 */
	if (ev & 0x000000ffU) {
		u32 st = readl(base + 0x180024U) & 0xffffU;

		writel(st + 1U, base + 0x180368U);
	}

	/* Refresh MPCP discovery random backoff while not registered */
	if (xpon->epon.mpcp_state != ZX_EPON_MPCP_REGISTERED)
		zx_epon_random_delay(xpon);

	/*
	 * NOTE: the ZX279133 SG351 driver clamps 0x180044 to 0x2020 when
	 * bits[31:16] exceed 0x20. The live F4610U (ZX279131) keeps
	 * 0x180044 = 0x81000910 while registered, so that clamp must not
	 * be applied here.
	 */

	if (mode == AIROHA_XPON_MODE_EPON_10G_1G && !(readl(base + llid_off) & 0x0000ff00U) &&
	    (al & BIT(0)))
		writel(0x50U, base + EPON_ASYM_REG(EPON_EMAC_SRESET));

	reg = readl(base + llid_off);
	mask = (reg >> 8) & 0xffU;

	if (mask) {
		idx = __ffs(mask);
		llid = readl(base + 0x180048U + (u32)idx * 8U) & 0xffffU;

		if (!xpon->epon.llid_valid || xpon->epon.llid != llid ||
		    xpon->epon.llid_idx != idx) {
			xpon->epon.llid_valid = true;
			xpon->epon.llid = llid;
			xpon->epon.llid_idx = (u8)idx;
			xpon->epon.mpcp_state = ZX_EPON_MPCP_REGISTERED;
			xpon->onu_state = ZX_XGPON_O5;
			xpon->onu_id = idx;
			xpon->onu_id_valid = true;
			xpon->xgtc_sync = true;
			xpon->tx_armed = true;

			if (xpon->pon_netdev &&
			    is_valid_ether_addr(xpon->pon_netdev->dev_addr))
				zx_epon_write_mac(xpon,
						  xpon->pon_netdev->dev_addr);
			if (epon_reg_fix) {
				u32 lr = readl(base + llid_off);

				writel(1U, base + 0x180124U);
				writel(1U, base + 0x180128U);
				writel(0x1100U, base + 0x18012cU);
				writel(lr, base + 0x180230U);
				writel(lr, base + 0x180234U);
				writel(lr, base + 0x180238U);
				writel(lr, base + 0x18023cU);
				writel(lr, base + 0x180240U);
				writel(lr, base + 0x1802fcU);
				writel(1U, base + 0x180300U);
				writel(1U, base + 0x180304U);
			}
			if (epon_pp_fix)
				zx279131_eth_pp_write(0x1c000U, 0x56U);

			/* zte_api_ep_set_wan_state(1): live online value */
			writel(0x000100c8U, base + EPON_EMAC_RDM);
			if (mode == AIROHA_XPON_MODE_EPON_10G_1G) {
				writel(0U, base + EPON_ASYM_REG(EPON_EMAC_HOLD));
				writel(readl(base + EPON_ASYM_REG(EPON_EMAC_CTRL)) |
				       BIT(1),
				       base + EPON_ASYM_REG(EPON_EMAC_CTRL));
				writel(1U, base + EPON_RX_FEC);
			}
			dev_info(xpon->dev,
				 "EPON registered: LLID idx %u assigned 0x%04x evt=0x%08x alm=0x%08x llid0=0x%08x req=%u dis=%u ack=%u gate=%u p20=0x%08x mac=0x%08x/%08x\n",
				 idx, llid, ev, al, readl(base + llid_off),
				 readl(base + 0x180154U), readl(base + 0x18014cU),
				 readl(base + 0x180158U), readl(base + 0x180150U),
				 readl(base + 0x20U),
				 readl(base + 0x180048U), readl(base + 0x18004cU));
			zx_xpon_update_service_carrier_locked(xpon);
			zx_xpon_leds_update(xpon);
		}
		if (time_after(jiffies, xpon->epon.last_mac_sync_jiffies +
			       msecs_to_jiffies(1000))) {
			u32 r0 = readl(base + 0x180048U);
			u32 r1 = readl(base + 0x18004cU);
			const u8 *dm = xpon->pon_netdev ? xpon->pon_netdev->dev_addr : NULL;
			int mismatch = 1;

			if (dm)
				mismatch = (r1 != ((u32)dm[2] << 24 | (u32)dm[3] << 16 | (u32)dm[4] << 8 | dm[5])) ||
					   ((r0 >> 16) != ((u32)dm[0] << 8 | dm[1]));
			if (mismatch)
				zx_epon_sync_mac_hw(xpon);
			xpon->epon.last_mac_sync_jiffies = jiffies;
		}
	} else if (xpon->epon.llid_valid ||
		   xpon->epon.mpcp_state == ZX_EPON_MPCP_REGISTERED) {
		xpon->epon.llid_valid = false;
		xpon->epon.llid = 0;
		xpon->epon.mpcp_state = ZX_EPON_MPCP_WAIT;
		xpon->onu_state = ZX_XGPON_O1;
		xpon->onu_id_valid = false;
		xpon->xgtc_sync = false;
		if (mode == AIROHA_XPON_MODE_EPON_10G_1G) {
			writel(1U, base + EPON_ASYM_REG(EPON_EMAC_HOLD));
			writel(readl(base + EPON_ASYM_REG(EPON_EMAC_CTRL)) &
			       ~BIT(1),
			       base + EPON_ASYM_REG(EPON_EMAC_CTRL));
			writel(0U, base + EPON_RX_FEC);
			writel(0x50U, base + EPON_ASYM_REG(EPON_EMAC_SRESET));
			/*
			 * Re-arm the EMAC so the hardware MPCP engine
			 * runs discovery again (vendor recovery does the
			 * same via soft reset).
			 */
			zx_epon_hw_init(xpon, mode);
			if (xpon->pon_netdev &&
			    is_valid_ether_addr(xpon->pon_netdev->dev_addr))
				zx_epon_write_mac(xpon,
						  xpon->pon_netdev->dev_addr);
			zx_epon_set_connect(xpon, true);
		}
		dev_info(xpon->dev,
			 "EPON deregistered (mask=0) evt=0x%08x alm=0x%08x llid0=0x%08x req=%u dis=%u ack=%u gate=%u p20=0x%08x\n",
			 ev, al, readl(base + llid_off),
			 readl(base + 0x180154U), readl(base + 0x18014cU),
			 readl(base + 0x180158U), readl(base + 0x180150U),
			 readl(base + 0x20U));
		zx_xpon_update_service_carrier_locked(xpon);
		zx_xpon_leds_update(xpon);
	}
}

static void zx_xmac_hw_init_registers(struct zx_xpon *xpon,
				      enum airoha_xpon_mode mode)
{
	u32 v;

	/* Soft reset XMAC */
	v = zx_xmac_read(xpon, XMAC_SOFT_RST);
	zx_xmac_write(xpon, XMAC_SOFT_RST, v | 0x1fU);
	udelay(2000);

	zx_xmac_pon_mode_set(xpon, mode);
	zx_xmac_set_max_pli(xpon, ZX_XPON_MAX_TCONTS);

	v = zx_xmac_read(xpon, XMAC_PON_ID_HI) | BIT(19);
	zx_xmac_write(xpon, XMAC_PON_ID_HI, v);

	zx_xpon_hw_set_upstream_enable(xpon, false);
	zx_xpon_hw_set_downstream_enable(xpon, false);

	zx_xmac_write(xpon, XMAC_DS_CFG,
		      zx_xmac_read(xpon, XMAC_DS_CFG) | BIT(5));
	zx_xmac_write(xpon, XMAC_US_CFG,
		      zx_xmac_read(xpon, XMAC_US_CFG) | BIT(4));
	zx_xmac_write(xpon, XMAC_US_CTRL_89F,
		      zx_xmac_read(xpon, XMAC_US_CTRL_89F) | BIT(0));

	v = zx_xmac_read(xpon, XMAC_GLB_CTRL_1A) & ~(BIT(2) | BIT(3));
	zx_xmac_write(xpon, XMAC_GLB_CTRL_1A, v);

	v = zx_xmac_read(xpon, XMAC_LINK_EN) & ~(BIT(16) | BIT(0));
	zx_xmac_write(xpon, XMAC_LINK_EN, v);

	zx_xmac_write(xpon, XMAC_GLB_EN,
		      zx_xmac_read(xpon, XMAC_GLB_EN) | BIT(0));
	zx_xmac_write(xpon, XMAC_AUX_50040, 1U);
	zx_xmac_write(xpon, XMAC_AUX_500C0, 1U);

	v = zx_xmac_read(xpon, XMAC_BWMAP_CFG);
	v = (v | BIT(16)) & ~BIT(17);
	if (mode == AIROHA_XPON_MODE_XGSPON)
		v |= BIT(2);
	zx_xmac_write(xpon, XMAC_BWMAP_CFG, v);

	v = (zx_xmac_read(xpon, XMAC_RX_GEM_CFG) & ~0x3fffU) | 0x8U;
	zx_xmac_write(xpon, XMAC_RX_GEM_CFG, v);

	zx_xmac_write(xpon, XMAC_LP_CTRL_0A,
		      zx_xmac_read(xpon, XMAC_LP_CTRL_0A) | BIT(0));
	zx_xmac_write(xpon, XMAC_TX_BURST_35,
		      zx_xmac_read(xpon, XMAC_TX_BURST_35) | BIT(0));

	zx_gmac_write(xpon, ZX_GMAC_CFG_1000,
		      zx_gmac_read(xpon, ZX_GMAC_CFG_1000) | BIT(16));

	v = zx_xmac_read(xpon, XMAC_LASER_TIMING) & ~0xffffU;
	v |= (mode == AIROHA_XPON_MODE_XGSPON) ? 0x1601U : 0x1b01U;
	zx_xmac_write(xpon, XMAC_LASER_TIMING, v);
}

static void zx_xmac_irq_init(struct zx_xpon *xpon)
{
	u32 v;

	if (!xpon->pon_base)
		return;

	xpon->irq_masked_fallback = false;

	/* Clear stale statuses */
	zx_xmac_write(xpon, XMAC_INT_STA, 0xffffffffU);

	/* Route & enable XMAC interrupts matching fi_Configure_Interrupt_Init */
	zx_xmac_write(xpon, XMAC_INT_PRI0, 0x36db6cbeU);
	v = (zx_xmac_read(xpon, XMAC_INT_PRI1) & ~0x3fU) | 0x12U;
	zx_xmac_write(xpon, XMAC_INT_PRI1, v);

	v = (zx_xmac_read(xpon, XMAC_INT_EN) & ~0xffffU) | 0x00beU;
	zx_xmac_write(xpon, XMAC_INT_EN, v);

	v = (zx_xmac_read(xpon, XMAC_TOP_IRQ_CFG) & ~0xf0U) | 0x01U;
	zx_xmac_write(xpon, XMAC_TOP_IRQ_CFG, v);

	/* Unmask only XGMAC (bit 7) at PON top wrapper */
	writel(~(u32)PON_TOP_INT_XGMAC, xpon->pon_base + PON_TOP_INT_MASK);
}

int zx_xpon_hw_start_locked(struct zx_xpon *xpon)
{
	g_xpon_ptr = xpon;
	enum airoha_xpon_mode mode = xpon->active_mode;
	int ret;

	if (!xpon->pon_base || !xpon->pon_serdes || !xpon->top_crm)
		return -ENODEV;

	/* Prepare shared SW/PP/PON reset & bridge path */
	ret = zx279131_eth_pon_hw_prepare();
	if (ret)
		dev_warn(xpon->dev, "eth PON prepare returned %d\n", ret);

	/* Program PP global register matching tm_pp_reg_initial -> tmglb_set_cfg */
	zx279131_eth_pp_write(0x00000,
			      (zx279131_eth_pp_read(0x00000) & ~0x3fff7fffU) |
			      0x07e00140U);
	{
		int i;

		for (i = 0; i < 32; i++)
			zx279131_eth_pp_write(0x1c380 + i * 4, 0x000000ffU);
		zx279131_eth_pp_write(0x1c000, 0x00000046U);
	}

	if (zx_xpon_mode_is_epon(mode)) {
		/* 10G-EPON / EPON: clocks + default SerDes, then EMAC init */
		zx_pon_clk_reset_init(xpon, mode);
		zx_epon_hw_init(xpon, mode);

		if (xpon->pon_netdev &&
		    is_valid_ether_addr(xpon->pon_netdev->dev_addr))
			zx_epon_write_mac(xpon, xpon->pon_netdev->dev_addr);

		if (xpon->pon_serdes)
			writel(0x03e23333U, xpon->pon_serdes + 0x58);

		/* Route GPIO45 pinmux to PON MAC hardware Burst-Enable (BEN) */
		if (xpon->pin_mux) {
			u32 pm = (readl(xpon->pin_mux + 0x0c) & ~0x9U) | 0x8U;

			writel(pm, xpon->pin_mux + 0x0c);
		}

		/* EPON state is polled; keep top-level interrupts masked */
		writel(0xffffffffU, xpon->pon_base + PON_TOP_INT_MASK);

		zx_epon_set_connect(xpon, true);
		xpon->tx_armed = true;
		xpon->hw_initialized = true;
		xpon->stats.rx_start_count++;
		xpon->stats.full_reinit_count++;

		dev_info(xpon->dev, "EPON MAC initialized (mode=%s)\n",
			 zx_xpon_mode_name(mode));
		return 0;
	}

	/* Select PON wrapper mode = 3 (XG-PON/XGS-PON) and init clocks/SerDes */
	writel(0x3U, xpon->pon_base + PON_TOP_MODE_REG);
	zx_pon_clk_reset_init(xpon, mode);

	zx_xmac_hw_init_registers(xpon, mode);

	if (xpon->pon_serdes)
		writel(0x03e23333U, xpon->pon_serdes + 0x58);

	/* Route GPIO45 pinmux to PON MAC hardware Burst-Enable (BEN) */
	if (xpon->pin_mux) {
		u32 pm = (readl(xpon->pin_mux + 0x0c) & ~0x9U) | 0x8U;

		writel(pm, xpon->pin_mux + 0x0c);
	}

	zx_xpon_hw_set_default_profiles(xpon);
	zx_xpon_hw_tcont_clear_all(xpon);
	zx_xpon_hw_clear_ugemt_key(xpon);

	if (xpon->identity.active_identity.serial_configured)
		zx_xpon_hw_set_sn(xpon,
				  xpon->identity.active_identity.serial_number);
	zx_xpon_hw_set_reg_id(xpon,
			      xpon->identity.active_identity.registration_id);

	zx_xpon_hw_set_onu_state(xpon, ZX_XGPON_O1, 0x3ff);
	zx_xpon_hw_set_sn_alloc_enable(xpon, false);
	zx_xpon_hw_set_downstream_enable(xpon, true);

	zx_xmac_irq_init(xpon);
	xpon->hw_initialized = true;
	xpon->stats.rx_start_count++;
	xpon->stats.full_reinit_count++;

	return 0;
}

void zx_xpon_hw_stop_locked(struct zx_xpon *xpon)
{
	if (!xpon->pon_base)
		return;

	if (xpon->hw_initialized && zx_xpon_mode_is_epon(xpon->active_mode)) {
		writel(0xffffffffU, xpon->pon_base + PON_TOP_INT_MASK);
		zx_epon_set_connect(xpon, false);
		xpon->epon.llid_valid = false;
		xpon->epon.llid = 0;
		xpon->epon.mpcp_state = ZX_EPON_MPCP_WAIT;
		xpon->tx_armed = false;
		xpon->hw_initialized = false;
		xpon->phy_ready = false;
		xpon->xgtc_sync = false;
		xpon->rx_active = false;
		return;
	}

	/* Mask PON interrupts and disarm TX immediately */
	writel(0xffffffffU, xpon->pon_base + PON_TOP_INT_MASK);
	zx_xmac_write(xpon, XMAC_INT_EN, 0);
	zx_xpon_hw_set_upstream_enable(xpon, false);
	zx_xpon_hw_set_downstream_enable(xpon, false);
	zx_xpon_hw_set_sn_alloc_enable(xpon, false);
	zx_xpon_hw_set_onu_state(xpon, ZX_XGPON_O1, 0x3ff);
	xpon->hw_initialized = false;
	xpon->phy_ready = false;
	xpon->xgtc_sync = false;
	xpon->rx_active = false;
}

void zx_xpon_hw_poll_counters_locked(struct zx_xpon *xpon)
{
	if (!xpon->hw_initialized)
		return;

	/* Keep XGTC activity counter ticking while synced */
	if (xpon->xgtc_sync)
		xpon->stats.xgtc_rx++;
}

irqreturn_t zx_xpon_irq_thread(int irq, void *data)
{
	struct zx_xpon *xpon = data;
	u8 msg[48];
	u32 top_sta, top_mask, pending, raw_sta = 0, xmac_sta = 0, xmac_en = 0;
	int budget = 32;

	if (!xpon->pon_base)
		return IRQ_NONE;

	top_sta = readl(xpon->pon_base + PON_TOP_INT_STATUS);
	top_mask = readl(xpon->pon_base + PON_TOP_INT_MASK);
	pending = top_sta & ~top_mask;
	if (!pending)
		return IRQ_NONE;

	if (pending & ~PON_TOP_INT_XGMAC) {
		top_mask |= (pending & ~PON_TOP_INT_XGMAC);
		writel(top_mask, xpon->pon_base + PON_TOP_INT_MASK);
	}

	mutex_lock(&xpon->state_lock);
	if (xpon->removing || !xpon->hw_initialized) {
		writel(0xffffffffU, xpon->pon_base + PON_TOP_INT_MASK);
		mutex_unlock(&xpon->state_lock);
		return IRQ_HANDLED;
	}

	if (pending & PON_TOP_INT_XGMAC) {
		xmac_en = zx_xmac_read(xpon, XMAC_INT_EN);
		raw_sta = zx_xmac_read(xpon, XMAC_INT_STA);
		if (raw_sta)
			zx_xmac_write(xpon, XMAC_INT_STA, raw_sta);

		if (raw_sta & XMAC_INT_UTXC_ERR)
			xpon->stats.utxc_err++;

		xmac_sta = raw_sta & xmac_en;
		if (xmac_sta & XMAC_INT_SN_REQ) {
			xpon->stats.sn_grants++;
			xpon->stats.upstream_bursts_tx++;
		}
		if (xmac_sta & XMAC_INT_RG_REQ) {
			xpon->stats.rng_grants++;
			xpon->stats.upstream_bursts_tx++;
		}
		if (xmac_sta & XMAC_INT_BURST_EOP)
			xpon->stats.upstream_bursts_tx++;

		if (xmac_sta & XMAC_INT_LODS) {
			xpon->xgtc_sync = zx_xpon_hw_xgtc_synced(xpon);
			zx_xpon_ploam_on_sync_change_locked(xpon,
							    xpon->xgtc_sync);
		}

		if (xmac_sta & XMAC_INT_DPLM) {
			while (budget-- > 0 &&
			       zx_xpon_hw_read_ploam(xpon, msg) == 0)
				zx_xpon_ploam_handle_rx_locked(xpon, msg);
		}

		if (!xmac_sta &&
		    (readl(xpon->pon_base + PON_TOP_INT_STATUS) & PON_TOP_INT_XGMAC)) {
			writel(0xffffffffU, xpon->pon_base + PON_TOP_INT_MASK);
			xpon->irq_masked_fallback = true;
			dev_warn_once(xpon->dev,
				      "unhandled level-high PON IRQ (top=0x%08x xmac=0x%08x en=0x%08x), falling back to polling\n",
				      top_sta, raw_sta, xmac_en);
		}
	}

	zx_xpon_sync_laser_locked(xpon);
	zx_xpon_leds_update(xpon);
	mutex_unlock(&xpon->state_lock);

	return IRQ_HANDLED;
}
