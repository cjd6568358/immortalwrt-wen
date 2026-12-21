// SPDX-License-Identifier: GPL-2.0-only
/*
 * ZTE ZX279132 NP (PPU + SE_SMMU0 ERAM + SE_STAT + SPA) Hardware Flow Offload
 */

#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/hashtable.h>
#include <linux/if_arp.h>
#include <linux/if_ether.h>
#include <linux/if_pppox.h>
#include <linux/if_vlan.h>
#include <linux/in.h>
#include <linux/in6.h>
#include <linux/iopoll.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/jiffies.h>
#include <linux/list.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/notifier.h>
#include <linux/ppp_defs.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/soc/zte/zx279132_woe.h>
#include <linux/spinlock.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <linux/unaligned.h>
#include <linux/zx279132_pon_np.h>
#include <net/cfg80211.h>
#include <net/flow_offload.h>
#include <net/netfilter/nf_flow_table.h>
#include <net/netfilter/nf_conntrack.h>
#include <net/netfilter/nf_conntrack_acct.h>
#include <net/pkt_cls.h>

#include "zx279132_eth.h"

#ifndef ZX279133_WOE_NP_PORT0
#define ZX279133_WOE_NP_PORT0	49U
#define ZX279133_WOE_NP_PORT1	50U
#define ZX279133_WOE_EG_QID0	0x1b1U
#define ZX279133_WOE_EG_QID1	0x1b3U
#endif

/*
 * Hardware SE_SMMU0 ERAM (128-bit rows, 12 blocks = 0x0000..0xbfff) & SE_STAT:
 *   - EX_STAT_CFG=0x6 routes blocks 10..11 (0xa000..0xbfff, 8192 rows) to SE_STAT
 *   - ZX279133: 1024 buckets x 8 ways = 8192 slots x 4 rows (64 B/flow):
 *       buckets   0..127  (slots    0..1023) -> ERAM 0x0000..0x0fff (block 0)
 *       QMG SERAM (never touched)            -> ERAM 0x1000..0x2fff (blocks 1..2)
 *       buckets 128..1023 (slots 1024..8191) -> ERAM 0x3000..0x9fff (blocks 3..9)
 *       16 Way-7 slots in buckets 896..911   -> 64-entry (match_dmac, eg_smac) dict
 *       usable flows_max = 8176
 *   - ZX279132: 512 buckets x 8 ways = 4096 slots x 4 rows (64 B/flow):
 *       buckets 0..511 (slots 0..4095)       -> ERAM 0x5000..0x8fff (blocks 5..8)
 *       64-entry (match_dmac, eg_smac) dict  -> ERAM 0x9000..0x903f (block 9)
 *       usable flows_max = 4096 (0x0000..0x4fff untouched)
 */
#define SE_SMMU0_CMD		0x048004U
#define SE_SMMU0_ADDR		0x048008U
#define SE_SMMU0_WDATA(i)	(0x04800cU + ((i) * 4U))
#define SE_SMMU0_READY		0x04801cU
#define SE_SMMU0_RDATA(i)	(0x048024U + ((i) * 4U))
#define SE_SMMU0_EX_STAT_CFG	0x048090U
#define SE_SMMU0_IKEY_CNT	0x048098U
#define SE_SMMU0_STAT_REQ	0x0480d8U

#define SE_STAT_CMD		0x058804U
#define SE_STAT_D0		0x058808U
#define SE_STAT_D1		0x05880cU
#define SE_STAT_STAT		0x058818U
#define SE_STAT_OVF_MODE	0x058848U
#define SE_STAT_KEY_VLD_CNT	0x05885cU

#define ZX_PPU_NUM_MES			8U
#define ZX_PPU_ME_ENABLE_MASK		0x090008U
#define ZX_PPU_ME_BUSY_MASK		0x090018U
#define ZX_PPU_ME_IKEY_REQ_LO(me)	(0x092110U + ((me) * 0x40U))
#define ZX_PPU_ME_STAT_REQ_LO(me)	(0x092118U + ((me) * 0x40U))
#define ZX_PPU_ME_MF_IN_SOP_LO(me)	(0x092320U + ((me) * 0x08U))
#define ZX_PPU_ME_MF_OUT_SOP_LO(me)	(0x0923e0U + ((me) * 0x08U))

#define ZX_NP_ERAM_SDT_ID		0x10U
#define ZX_NP_FLOW_WAYS			8U
#define ZX_NP_FLOW_ROWS			4U
#define ZX_NP_MAX_BUCKETS_133		1024U
#define ZX_NP_MAX_BUCKETS_132		512U
#define ZX_NP_MAX_SLOTS			8192U
#define ZX_NP_MAC_PAIRS_MAX		64U
#define ZX_NP_133_HOLE_START_SLOT	1024U
#define ZX_NP_133_HOLE_SKIP_SLOTS	2048U
#define ZX_NP_133_MAC_RSV_BUCKET_BASE	896U
#define ZX_NP_133_MAC_RSV_BUCKETS	16U
#define ZX_NP_132_ERAM_BASE_ROW		0x5000U
#define ZX_NP_132_MAC_BASE_ROW		0x9000U

#define ZX_NP_STAT_SDT_ID		0x1dU
#define ZX_NP_STAT_BASE_ROW		0xa000U
#define ZX_NP_EX_STAT_CFG_VAL		0x6U

#define ZX_NP_EVICT_MIN_AGE		(3 * HZ)
#define ZX_NP_EVICT_IDLE_AGE		(5 * HZ)
#define ZX_NP_EVICT_MICE_AGE		(5 * HZ)
#define ZX_NP_EVICT_MICE_MAX_PKTS	32ULL
#define ZX_NP_EVICT_MICE_MAX_BPS	8192ULL
#define ZX_NP_EVICT_BUCKET_COOLDOWN	(1 * HZ)
#define ZX_NP_EVICT_CHAL_TCP_PKTS	8ULL
#define ZX_NP_EVICT_CHAL_UDP_PKTS	32ULL
#define ZX_NP_EVICT_CHAL_UDP_BYTES	4096ULL

#define ZX_NP_MAX_PPU_INSNS		2048U
#define ZX_NP_FLOW_L3_MTU_MAX		1500U

/* Row +0 w2 rewrite flags */
#define ZX_FLOW_F_TX_MINIOLT		BIT(0)
#define ZX_FLOW_F_BRIDGE		BIT(1)
#define ZX_FLOW_F_TX_VLAN		BIT(2)
#define ZX_FLOW_F_DPORT_MANGLE		BIT(3)
#define ZX_FLOW_F_SPORT_MANGLE		BIT(4)
#define ZX_FLOW_F_DNAT			BIT(5)
#define ZX_FLOW_F_SNAT			BIT(6)
#define ZX_FLOW_F_TX_PPPOE		BIT(7)

struct zx_np_mac_pair {
	u32 refcnt;
	u8 match_dmac[ETH_ALEN];
	u8 eg_smac[ETH_ALEN];
};

struct zx_np_flow_entry {
	struct hlist_node hnode;
	struct list_head list;
	unsigned long cookie;
	const void *block;

	u16 flow_id;
	u16 bucket;
	u8 way;
	u8 mac_pair_id;
	bool is_ipv6;
	bool is_bridge;
	bool out_is_wifi;
	bool rx_vlan;
	bool tx_vlan;
	bool rx_pppoe;
	bool tx_pppoe;
	u8 ip_proto;
	u8 in_port;
	u8 out_port;
	u8 tcont_idx;
	u16 gem_id;
	u16 rx_vid;
	u16 tx_vid;
	u8 tx_pcp;
	u16 pppoe_sid;
	u16 l3_mtu;
	int in_ifindex;
	int out_ifindex;

	__be16 sport_be;
	__be16 dport_be;
	__be32 sip4_be;
	__be32 dip4_be;
	struct in6_addr sip6;
	struct in6_addr dip6;

	u64 last_packets;
	u64 last_bytes;
	u64 total_packets;
	u64 total_bytes;
	u64 snap_packets;
	u64 snap_bytes;
	u64 probe_packets;
	u64 probe_bytes;
	unsigned long added_jiffies;
	unsigned long active_jiffies;
	unsigned long last_used;
};

struct zx_np_block_ctx {
	struct zx279132_eth *eth;
	const void *block;
	bool is_bridge;
};

struct zx279132_np_offload {
	struct zx279132_eth *eth;
	struct mutex lock;
	spinlock_t se_lock;
	DECLARE_HASHTABLE(flow_ht, 13);
	struct list_head flow_list;
	struct list_head block_cb_list;
	unsigned long slot_used[BITS_TO_LONGS(ZX_NP_MAX_SLOTS)];
	struct zx_np_flow_entry *slots[ZX_NP_MAX_SLOTS];
	struct zx_np_mac_pair mac_pairs[ZX_NP_MAC_PAIRS_MAX];
	unsigned long bucket_evict_jiffies[ZX_NP_MAX_BUCKETS_133];

	u32 num_buckets;
	u32 bucket_bits;
	u32 total_slots;
	u32 flows_max;
	u32 eram_base_row;
	u32 eram_sdt_depth;
	u32 stat_depth_rows;

	struct notifier_block netdev_nb;
	bool nb_registered;
	bool indr_registered;

	struct dentry *dbg_dir;
	struct dentry *dbg_offload;
	struct dentry *dbg_enable;

	bool hw_ready;
	bool enabled;
	bool spa_active;
	u32 ppu_prog_len;
	u32 flows_active;
	u32 woe_wcid_mode; /* 0: 0x03ff for 3-addr STA (default), 1: raw wcid */
	u32 woe_txp_flags; /* default 0x0080 (MT_CT_INFO_FROM_HOST) */
	u64 flows_added;
	u64 flows_deleted;
	u64 flows_failed;
	u64 flows_evicted;
	u64 hash_full;
	char wifi_port_name[ZX279132_WOE_NUM_ENGINES][IFNAMSIZ];
	struct {
		bool used;
		int ifindex;
		u8 band;
		char name[IFNAMSIZ];
	} wifi_slots[ZX_WIFI_MAX_SLOTS];

	u64 retired_pkts_total;
	u64 retired_bytes_total;
	u64 retired_pkts_up;
	u64 retired_bytes_up;
	u64 retired_pkts_dn;
	u64 retired_bytes_dn;
	u64 retired_pkts_lan;
	u64 retired_bytes_lan;
	u64 retired_port_rx_pkts[ZX_MAX_NP_PORTS];
	u64 retired_port_rx_bytes[ZX_MAX_NP_PORTS];
	u64 retired_port_tx_pkts[ZX_MAX_NP_PORTS];
	u64 retired_port_tx_bytes[ZX_MAX_NP_PORTS];
	u64 snap_port_rx_bytes[ZX_MAX_NP_PORTS];
	u64 snap_port_tx_bytes[ZX_MAX_NP_PORTS];
};

/* ---------- SE_SMMU0 ERAM & SE_STAT Accessors ---------- */

static int zx_np_smmu0_wait_ready(struct zx279132_eth *eth)
{
	u32 v;

	return readl_poll_timeout_atomic(eth->pps + SE_SMMU0_READY, v,
					 (v & 0x3U) != 0U, 1, 5000);
}

static int zx_np_eram_write_row_locked(struct zx279132_eth *eth, u32 row,
				       u32 spr32, u32 spr33, u32 spr34,
				       u32 spr35)
{
	int ret;

	ret = zx_np_smmu0_wait_ready(eth);
	if (ret)
		return ret;

	writel(row << 7, eth->pps + SE_SMMU0_ADDR);
	writel(spr35, eth->pps + SE_SMMU0_WDATA(0));
	writel(spr34, eth->pps + SE_SMMU0_WDATA(1));
	writel(spr33, eth->pps + SE_SMMU0_WDATA(2));
	writel(spr32, eth->pps + SE_SMMU0_WDATA(3));
	writel(0x8c000000U, eth->pps + SE_SMMU0_CMD);
	return zx_np_smmu0_wait_ready(eth);
}

static int zx_np_eram_write_row(struct zx279132_np_offload *offload, u32 row,
				u32 spr32, u32 spr33, u32 spr34, u32 spr35)
{
	int ret;

	spin_lock_bh(&offload->se_lock);
	ret = zx_np_eram_write_row_locked(offload->eth, row,
					  spr32, spr33, spr34, spr35);
	spin_unlock_bh(&offload->se_lock);
	return ret;
}

static int zx_np_read_flow_stats(struct zx279132_np_offload *offload,
				 u16 flow_id, u64 *pkts, u64 *bytes)
{
	struct zx279132_eth *eth = offload->eth;
	u32 row = ZX_NP_STAT_BASE_ROW + flow_id;
	int ret;

	spin_lock_bh(&offload->se_lock);
	ret = zx_np_smmu0_wait_ready(eth);
	if (!ret) {
		writel(row << 7, eth->pps + SE_SMMU0_ADDR);
		writel(0x0c000000U, eth->pps + SE_SMMU0_CMD);
		ret = zx_np_smmu0_wait_ready(eth);
		if (!ret) {
			u32 r0 = readl(eth->pps + SE_SMMU0_RDATA(0));
			u32 r1 = readl(eth->pps + SE_SMMU0_RDATA(1));
			u32 r2 = readl(eth->pps + SE_SMMU0_RDATA(2));
			u32 r3 = readl(eth->pps + SE_SMMU0_RDATA(3));

			*bytes = ((u64)r0 << 32) | r1;
			*pkts = ((u64)r2 << 32) | r3;
		}
	}
	spin_unlock_bh(&offload->se_lock);
	return ret;
}

static inline u32 zx_np_slot_eram_row(const struct zx279132_np_offload *offload,
				      u16 flow_id)
{
	if (offload->eth->is_zx279133) {
		u32 eslot = (flow_id < ZX_NP_133_HOLE_START_SLOT) ?
			    (u32)flow_id :
			    ((u32)flow_id + ZX_NP_133_HOLE_SKIP_SLOTS);

		return eslot * ZX_NP_FLOW_ROWS;
	}
	return ZX_NP_132_ERAM_BASE_ROW + (u32)flow_id * ZX_NP_FLOW_ROWS;
}

static inline u32
zx_np_mac_pair_eram_row(const struct zx279132_np_offload *offload, u8 mac_id)
{
	if (offload->eth->is_zx279133)
		return 0x901cU | (((u32)mac_id & 0x3cU) << 3) |
		       ((u32)mac_id & 0x03U);
	return ZX_NP_132_MAC_BASE_ROW + (u32)mac_id;
}

static int zx_np_zero_eram_range(struct zx279132_np_offload *offload,
				 u32 start_row, u32 end_row)
{
	struct zx279132_eth *eth = offload->eth;
	u32 r = start_row;
	int ret = 0;

	while (r < end_row) {
		u32 chunk_end = min(r + 256U, end_row);

		spin_lock_bh(&offload->se_lock);
		for (; r < chunk_end; r++) {
			ret = zx_np_eram_write_row_locked(eth, r, 0, 0, 0, 0);
			if (ret)
				break;
		}
		spin_unlock_bh(&offload->se_lock);
		if (ret)
			return ret;
		cond_resched();
	}
	return 0;
}

static int zx_np_se_tables_init(struct zx279132_np_offload *offload)
{
	struct zx279132_eth *eth = offload->eth;
	u32 b, v, stat_entries;
	int ret;

	/* Route SE_SMMU0 blocks 10..11 (0xa000..0xbfff) to SE_STAT; block 9 stays ERAM */
	spin_lock_bh(&offload->se_lock);
	writel(ZX_NP_EX_STAT_CFG_VAL, eth->pps + SE_SMMU0_EX_STAT_CFG);
	writel(0U, eth->pps + SE_STAT_OVF_MODE);
	spin_unlock_bh(&offload->se_lock);

	/* Zero only flow ERAM and SE_STAT; never touch QMG SERAM (0x1000..0x2fff) */
	if (eth->is_zx279133) {
		ret = zx_np_zero_eram_range(offload, 0x0000U, 0x1000U);
		if (ret)
			return ret;
		ret = zx_np_zero_eram_range(offload, 0x3000U, 0xa000U);
		if (ret)
			return ret;
	} else {
		ret = zx_np_zero_eram_range(offload, ZX_NP_132_ERAM_BASE_ROW,
					    ZX_NP_132_MAC_BASE_ROW +
					    ZX_NP_MAC_PAIRS_MAX);
		if (ret)
			return ret;
	}
	ret = zx_np_zero_eram_range(offload, ZX_NP_STAT_BASE_ROW,
				    ZX_NP_STAT_BASE_ROW +
				    offload->stat_depth_rows);
	if (ret)
		return ret;

	spin_lock_bh(&offload->se_lock);

	/* Register SDT 0x10: type=1 (ERAM), width=3 (128-bit) */
	ret = zx_np_smmu0_wait_ready(eth);
	if (ret)
		goto out_unlock;
	writel(ZX_NP_ERAM_SDT_ID, eth->pps + SE_SMMU0_ADDR);
	writel((offload->eram_sdt_depth & 0x7ffffU) << 2,
	       eth->pps + SE_SMMU0_WDATA(0));
	writel((0x1U << 28) | (0x3U << 25) |
	       ((offload->eram_base_row & 0xffffU) << 4),
	       eth->pps + SE_SMMU0_WDATA(1));
	writel(0xa8000000U, eth->pps + SE_SMMU0_CMD);
	ret = zx_np_smmu0_wait_ready(eth);
	if (ret)
		goto out_unlock;

	/* Register SDT 0x1d: type=4 (SE_STAT), stat_mode=2 (dual 64-bit pkt+byte) */
	stat_entries = offload->stat_depth_rows * 2U;
	ret = readl_poll_timeout_atomic(eth->pps + SE_STAT_STAT, v,
					(v & 1U) != 0U, 1, 5000);
	if (ret)
		goto out_unlock;
	writel((stat_entries & 0xfffffU) << 12,
	       eth->pps + SE_STAT_D0);
	writel((0x4U << 28) | (0x2U << 25) | (ZX_NP_STAT_BASE_ROW & 0xfffffU),
	       eth->pps + SE_STAT_D1);
	writel(0x00000300U | ZX_NP_STAT_SDT_ID, eth->pps + SE_STAT_CMD);
	ret = readl_poll_timeout_atomic(eth->pps + SE_STAT_STAT, v,
					(v & 1U) != 0U, 1, 5000);

out_unlock:
	spin_unlock_bh(&offload->se_lock);
	if (ret)
		return ret;

	/* Reserve 16 Way-7 slots on ZX279133 for the 64-entry MAC pair dictionary */
	if (eth->is_zx279133) {
		for (b = 0; b < ZX_NP_133_MAC_RSV_BUCKETS; b++)
			set_bit(((ZX_NP_133_MAC_RSV_BUCKET_BASE + b) << 3) | 7U,
				offload->slot_used);
	}
	return 0;
}

/* ---------- Two-Pass PPU VLIW Assembler & Fast-L3 Program ---------- */

enum zx_ppu_lbl {
	LBL_NONE = 0,
	LBL_EXT_CPU_RX, /* Fixed absolute PC = ZX_PPU_PC_CPU_RX (0x002c) */
	LBL_INPORT_OK,
	LBL_NO_MINIOLT,
	LBL_NO_VLAN,
	LBL_NOT_PPPOE,
	LBL_L3_IPV4,
	LBL_V4_NO_PPPOE_LEN,
	LBL_L4_V4_TCP,
	LBL_L3_IPV6,
	LBL_V6_NO_PPPOE_LEN,
	LBL_L4_V6_TCP,
	LBL_L4_TCP,
	LBL_L4_UDP,
	LBL_HASH_LOOKUP,
	LBL_HASH_V6,
	LBL_HASH_FOLD,
	LBL_PROBE_INIT_DONE,
	LBL_PROBE_LOOP,
	LBL_PROBE_V6,
	LBL_PROBE_CHECK_DMAC,
	LBL_PROBE_MATCH_DONE,
	LBL_PROBE_NEXT,
	LBL_HIT,
	LBL_L4_CSUM_SKIP_LOAD,
	LBL_REWRITE_V4,
	LBL_V4_AFTER_TTL,
	LBL_SKIP_SNAT,
	LBL_SKIP_DNAT,
	LBL_V4_CHK_PORTS,
	LBL_V4_SKIP_SPORT,
	LBL_V4_SKIP_DPORT,
	LBL_V4_L4_CSUM_WB,
	LBL_V4_SKIP_L4_CSUM,
	LBL_REWRITE_V6,
	LBL_V6_AFTER_HOPLIM,
	LBL_V6_L4_CSUM_WB,
	LBL_V6_WRITE_L2,
	LBL_EG_NO_MINIOLT,
	LBL_EG_NO_VLAN,
	LBL_EG_TX_PPPOE,
	LBL_EG_STORE_ETYPE,
	LBL_EG_STORE_PPPOE,
	LBL_EGRESS_SEL,
	LBL_EG_LAN,
	LBL_EG_WIFI,
	LBL_EG_WIFI_LEN_OK,
	LBL_EG_WIFI_IDM,
	LBL_EG_WIFI_IDM_NO_PAD,
	LBL_EG_PON_NO_PAD,
	LBL_COUNT
};

enum zx_ppu_fixup_kind {
	FIX_NONE = 0,
	FIX_JMP,
	FIX_BR_IMM,
	FIX_BR_LE_IMM,
};

#define ZX_PPU_NUM_SPRS		36U

struct zx_ppu_asm {
	struct zx279132_ppu_insn insns[ZX_NP_MAX_PPU_INSNS];
	u32 fixup_pc[ZX_NP_MAX_PPU_INSNS];
	u8 fixup_kind[ZX_NP_MAX_PPU_INSNS];
	u16 fixup_lbl[ZX_NP_MAX_PPU_INSNS];
	u32 lbl_pc[LBL_COUNT];
	bool lbl_bound[LBL_COUNT];
	u32 prev_wmask[ZX_PPU_NUM_SPRS];
	u32 count;
	bool error;
};

static u32 ppu_bitmask(u32 lsb, u32 width)
{
	if (!width || lsb >= 32U)
		return 0U;
	if (lsb + width >= 32U)
		return ~0U << lsb;
	return ((1U << width) - 1U) << lsb;
}

static void emit_raw(struct zx_ppu_asm *a, u32 hi, u32 lo)
{
	if (a->count >= ZX_NP_MAX_PPU_INSNS) {
		a->error = true;
		return;
	}
	a->insns[a->count].hi = hi;
	a->insns[a->count].lo = lo;
	a->fixup_kind[a->count] = FIX_NONE;
	a->count++;
}

static void ppu_wait_raw(struct zx_ppu_asm *a, const u32 rmask[ZX_PPU_NUM_SPRS])
{
	u32 i;

	if (!rmask)
		return;
	for (i = 0; i < ZX_PPU_NUM_SPRS; i++) {
		if (a->prev_wmask[i] & rmask[i]) {
			emit_raw(a, 0x00000000U, 0x00000000U);
			memset(a->prev_wmask, 0, sizeof(a->prev_wmask));
			return;
		}
	}
}

static void ppu_emit(struct zx_ppu_asm *a, u32 hi, u32 lo,
		     const u32 rmask[ZX_PPU_NUM_SPRS],
		     const u32 wmask[ZX_PPU_NUM_SPRS])
{
	ppu_wait_raw(a, rmask);
	emit_raw(a, hi, lo);
	if (wmask)
		memcpy(a->prev_wmask, wmask, sizeof(a->prev_wmask));
	else
		memset(a->prev_wmask, 0, sizeof(a->prev_wmask));
}

static void emit_lbl(struct zx_ppu_asm *a, enum zx_ppu_lbl lbl)
{
	if (lbl <= LBL_EXT_CPU_RX || lbl >= LBL_COUNT || a->lbl_bound[lbl]) {
		a->error = true;
		return;
	}
	a->lbl_pc[lbl] = ZX_PPU_PC_FAST_L3 + a->count;
	a->lbl_bound[lbl] = true;
}

static void emit_nop(struct zx_ppu_asm *a)
{
	ppu_emit(a, 0x00000000U, 0x00000000U, NULL, NULL);
}

static void emit_end_fwd(struct zx_ppu_asm *a)
{
	ppu_emit(a, 0x00180000U, 0x00000000U, NULL, NULL);
}

static void emit_imm(struct zx_ppu_asm *a, u32 dst_spr, u32 dst_lsb,
		     u32 imm16, u32 width)
{
	u32 db = dst_spr * 32U + dst_lsb;
	u32 w = width - 1U;
	u32 wmask[ZX_PPU_NUM_SPRS] = { 0 };

	if (dst_spr < ZX_PPU_NUM_SPRS)
		wmask[dst_spr] = ppu_bitmask(dst_lsb, width);
	ppu_emit(a,
		 0x01000000U | ((db & 0x7ffU) << 9) | ((imm16 >> 7) & 0x1ffU),
		 ((imm16 & 0x7fU) << 25) | 0x0520U | (w & 0x1fU),
		 NULL, wmask);
}

static void emit_zero32(struct zx_ppu_asm *a, u32 spr)
{
	emit_imm(a, spr, 0, 0, 16);
	emit_imm(a, spr, 16, 0, 16);
}

static void emit_add_imm(struct zx_ppu_asm *a, bool is_sub, u32 dst_spr,
			 u32 dst_lsb, u32 src_spr, u32 src_lsb,
			 u32 imm16, u32 width)
{
	u32 db = dst_spr * 32U + dst_lsb;
	u32 sb = src_spr * 32U + src_lsb;
	u32 w = width - 1U;
	u32 rmask[ZX_PPU_NUM_SPRS] = { 0 };
	u32 wmask[ZX_PPU_NUM_SPRS] = { 0 };

	if (src_spr < ZX_PPU_NUM_SPRS)
		rmask[src_spr] = ppu_bitmask(src_lsb, width);
	if (dst_spr < ZX_PPU_NUM_SPRS)
		wmask[dst_spr] = ppu_bitmask(dst_lsb, width);
	ppu_emit(a,
		 (is_sub ? 0x02100000U : 0x02000000U) |
		 ((db & 0x7ffU) << 9) | ((sb >> 2) & 0x1ffU),
		 ((sb & 3U) << 30) | ((imm16 & 0xffffU) << 14) |
		 ((w & 0x1fU) << 5) | (w & 0x1fU),
		 rmask, wmask);
}

static void emit_mov(struct zx_ppu_asm *a, u32 dst_spr, u32 dst_lsb,
		     u32 src_spr, u32 src_lsb, u32 width)
{
	u32 db = dst_spr * 32U + dst_lsb;
	u32 sb = src_spr * 32U + src_lsb;
	u32 w = width - 1U;
	u32 rmask[ZX_PPU_NUM_SPRS] = { 0 };
	u32 wmask[ZX_PPU_NUM_SPRS] = { 0 };

	if (src_spr < ZX_PPU_NUM_SPRS)
		rmask[src_spr] = ppu_bitmask(src_lsb, width);
	if (dst_spr < ZX_PPU_NUM_SPRS)
		wmask[dst_spr] = ppu_bitmask(dst_lsb, width);
	ppu_emit(a,
		 0x05000000U | ((db & 0x7ffU) << 9) | ((sb >> 2) & 0x1ffU),
		 ((sb & 3U) << 30) | 0x0520U | (w & 0x1fU),
		 rmask, wmask);
}

static void emit_add(struct zx_ppu_asm *a, bool is_sub, u32 dst_spr,
		     u32 dst_lsb, u32 a_spr, u32 a_lsb, u32 b_spr,
		     u32 b_lsb, u32 width)
{
	u32 db = dst_spr * 32U + dst_lsb;
	u32 ab = a_spr * 32U + a_lsb;
	u32 bb = b_spr * 32U + b_lsb;
	u32 w = width - 1U;
	u32 rmask[ZX_PPU_NUM_SPRS] = { 0 };
	u32 wmask[ZX_PPU_NUM_SPRS] = { 0 };

	if (a_spr < ZX_PPU_NUM_SPRS)
		rmask[a_spr] |= ppu_bitmask(a_lsb, width);
	if (b_spr < ZX_PPU_NUM_SPRS)
		rmask[b_spr] |= ppu_bitmask(b_lsb, width);
	if (dst_spr < ZX_PPU_NUM_SPRS)
		wmask[dst_spr] = ppu_bitmask(dst_lsb, width);
	ppu_emit(a,
		 (is_sub ? 0x06100000U : 0x06000000U) |
		 ((db & 0x7ffU) << 9) | ((ab >> 2) & 0x1ffU),
		 ((ab & 3U) << 30) | ((bb & 0x7ffU) << 19) |
		 ((w & 0x1fU) << 5) | (w & 0x1fU),
		 rmask, wmask);
}

static void emit_jmp(struct zx_ppu_asm *a, enum zx_ppu_lbl lbl)
{
	u32 idx = a->count;

	if (idx >= ZX_NP_MAX_PPU_INSNS) {
		a->error = true;
		return;
	}
	ppu_emit(a, 0x01080000U, 0x00000520U, NULL, NULL);
	a->fixup_pc[idx] = ZX_PPU_PC_FAST_L3 + idx;
	a->fixup_kind[idx] = FIX_JMP;
	a->fixup_lbl[idx] = lbl;
}

static void emit_br_imm(struct zx_ppu_asm *a, enum zx_ppu_lbl lbl, u32 spr,
			u32 lsb, u32 width, u32 imm16, bool is_ne)
{
	u32 b = spr * 32U + lsb;
	u32 rmask[ZX_PPU_NUM_SPRS] = { 0 };
	u32 idx;

	if (spr < ZX_PPU_NUM_SPRS)
		rmask[spr] = ppu_bitmask(lsb, width);
	ppu_wait_raw(a, rmask);
	idx = a->count;
	if (idx >= ZX_NP_MAX_PPU_INSNS) {
		a->error = true;
		return;
	}
	ppu_emit(a,
		 0x02900000U | ((b >> 2) & 0x1ffU),
		 ((b & 3U) << 30) |
		 (((imm16 >> 6) & 0x3ffU) << 20) |
		 (((imm16 >> 5) & 0x1U) << 19) |
		 ((is_ne ? 1U : 0U) << 10) |
		 ((imm16 & 0x1fU) << 5) |
		 ((width - 1U) & 0x1fU),
		 NULL, NULL);
	a->fixup_pc[idx] = ZX_PPU_PC_FAST_L3 + idx;
	a->fixup_kind[idx] = FIX_BR_IMM;
	a->fixup_lbl[idx] = lbl;
}

static void emit_br_le_imm(struct zx_ppu_asm *a, enum zx_ppu_lbl lbl, u32 spr,
			   u32 lsb, u32 width, u32 imm16)
{
	u32 b = spr * 32U + lsb;
	u32 rmask[ZX_PPU_NUM_SPRS] = { 0 };
	u32 idx;

	if (spr < ZX_PPU_NUM_SPRS)
		rmask[spr] = ppu_bitmask(lsb, width);
	ppu_wait_raw(a, rmask);
	idx = a->count;
	if (idx >= ZX_NP_MAX_PPU_INSNS) {
		a->error = true;
		return;
	}
	ppu_emit(a,
		 0x02980000U | ((b >> 2) & 0x1ffU),
		 ((b & 3U) << 30) |
		 (((imm16 >> 6) & 0x3ffU) << 20) |
		 (((imm16 >> 5) & 0x1U) << 19) |
		 (7U << 10) |
		 ((imm16 & 0x1fU) << 5) |
		 ((width - 1U) & 0x1fU),
		 NULL, NULL);
	a->fixup_pc[idx] = ZX_PPU_PC_FAST_L3 + idx;
	a->fixup_kind[idx] = FIX_BR_LE_IMM;
	a->fixup_lbl[idx] = lbl;
}

static void emit_load_key(struct zx_ppu_asm *a, u32 dst_spr, u32 key_off,
			  u32 len4_or_8)
{
	u32 wmask[ZX_PPU_NUM_SPRS] = { 0 };

	if (len4_or_8 == 8U && dst_spr > 0U && dst_spr - 1U < ZX_PPU_NUM_SPRS)
		wmask[dst_spr - 1U] = ~0U;
	if (dst_spr < ZX_PPU_NUM_SPRS)
		wmask[dst_spr] = ~0U;
	ppu_emit(a,
		 0x07000000U | ((dst_spr * 4U) << 12),
		 0x18000520U | ((key_off & 0xffU) << 16) |
		 ((len4_or_8 - 1U) & 7U),
		 NULL, wmask);
}

static void emit_load_pkt(struct zx_ppu_asm *a, u32 dst_spr, u32 lane,
			  u32 ptr_mode, u32 byte_off, u32 len)
{
	u32 db = dst_spr * 4U + (lane & 3U);
	u32 rmask[ZX_PPU_NUM_SPRS] = { 0 };
	u32 wmask[ZX_PPU_NUM_SPRS] = { 0 };

	if (ptr_mode == 0x28U) {
		rmask[6] = ppu_bitmask(16, 8);
	} else if (ptr_mode == 0x08U) {
		rmask[6] = ppu_bitmask(0, 8);
	} else {
		rmask[6] = ppu_bitmask(0, 8);
		rmask[7] = ppu_bitmask(0, 10);
	}
	if (dst_spr < ZX_PPU_NUM_SPRS)
		wmask[dst_spr] = ppu_bitmask((lane & 3U) * 8U, len * 8U);
	ppu_emit(a,
		 0x07000000U | ((db & 0xffU) << 12),
		 ((ptr_mode & 0xffU) << 24) | ((byte_off & 0x7fU) << 17) |
		 0x0520U | ((len - 1U) & 7U),
		 rmask, wmask);
}

static void emit_store_pkt(struct zx_ppu_asm *a, u32 src_spr, u32 lane,
			   u32 ptr_idx, u32 byte_off, u32 len)
{
	u32 sb = src_spr * 4U + (lane & 3U);
	u32 rmask[ZX_PPU_NUM_SPRS] = { 0 };

	if (src_spr < ZX_PPU_NUM_SPRS)
		rmask[src_spr] |= ppu_bitmask((lane & 3U) * 8U, len * 8U);
	rmask[6] |= ppu_bitmask((ptr_idx ? 16U : 0U), 8);
	ppu_emit(a,
		 0x04000000U | ((sb & 0xffU) << 1),
		 ((ptr_idx & 0xffU) << 16) | ((byte_off & 0x7fU) << 5) |
		 0x08U | ((len - 1U) & 7U),
		 rmask, NULL);
}

static void emit_store_wb(struct zx_ppu_asm *a, u32 src_spr, u32 wb_code)
{
	u32 rmask[ZX_PPU_NUM_SPRS] = { 0 };

	if ((wb_code & 7U) == 7U && src_spr > 0U && src_spr - 1U < ZX_PPU_NUM_SPRS)
		rmask[src_spr - 1U] = ~0U;
	if (src_spr < ZX_PPU_NUM_SPRS)
		rmask[src_spr] = ~0U;
	ppu_emit(a, 0x04000000U | ((src_spr * 4U) << 1), wb_code,
		 rmask, NULL);
}

static void emit_csum16_ip4(struct zx_ppu_asm *a, u32 src30_or_31)
{
	u32 rmask[ZX_PPU_NUM_SPRS] = { 0 };
	u32 wmask[ZX_PPU_NUM_SPRS] = { 0 };

	if (src30_or_31 < ZX_PPU_NUM_SPRS)
		rmask[src30_or_31] = ~0U;
	rmask[5] |= ppu_bitmask(0, 16);
	wmask[5] = ppu_bitmask(0, 16);
	ppu_emit(a, 0x06814028U, ((src30_or_31 & 0x3fU) << 24) | 0x0004000fU,
		 rmask, wmask);
}

static void emit_csum16_l4(struct zx_ppu_asm *a, u32 src30_or_31)
{
	u32 rmask[ZX_PPU_NUM_SPRS] = { 0 };
	u32 wmask[ZX_PPU_NUM_SPRS] = { 0 };

	if (src30_or_31 < ZX_PPU_NUM_SPRS)
		rmask[src30_or_31] = ~0U;
	rmask[5] |= ppu_bitmask(16, 16);
	wmask[5] = ppu_bitmask(16, 16);
	ppu_emit(a, 0x0681602cU, ((src30_or_31 & 0x3fU) << 24) | 0x0004000fU,
		 rmask, wmask);
}

static void emit_eram_read(struct zx_ppu_asm *a, u32 flow_spr, u32 subrow)
{
	u32 rmask[ZX_PPU_NUM_SPRS] = { 0 };
	u32 wmask[ZX_PPU_NUM_SPRS] = { 0 };

	/* row_idx = (eram_slot << 2) | subrow (14-bit eram_slot -> 16-bit row) */
	emit_imm(a, 3, 0, subrow & 0x3U, 16);
	emit_imm(a, 3, 16, 0, 16);
	emit_mov(a, 3, 2, flow_spr, 0, 14);
	rmask[3] = ~0U;
	ppu_emit(a, 0x05400018U, 0x00000523U, rmask, NULL); /* SE_ERAM_ADDR <= SPR3 */
	wmask[32] = ~0U;
	wmask[33] = ~0U;
	wmask[34] = ~0U;
	wmask[35] = ~0U;
	ppu_emit(a, 0x00180002U, 0x00000002U, NULL, wmask); /* SE_ERAM_READ SDT 0x10 */
}

/* Branch to miss_lbl if 32-bit SPRa != SPRb (clobbers SPR0) */
static void emit_cmp32_ne(struct zx_ppu_asm *a, enum zx_ppu_lbl miss_lbl,
			  u32 spr_a, u32 spr_b)
{
	emit_add(a, true, 0, 0, spr_a, 0, spr_b, 0, 32);
	emit_br_imm(a, miss_lbl, 0, 0, 16, 0, true);
	emit_br_imm(a, miss_lbl, 0, 16, 16, 0, true);
}

/* Branch to miss_lbl if 16-bit SPRa[a_lsb+15:a_lsb] != SPRb[b_lsb+15:b_lsb] */
static void emit_cmp16_ne(struct zx_ppu_asm *a, enum zx_ppu_lbl miss_lbl,
			  u32 spr_a, u32 a_lsb, u32 spr_b, u32 b_lsb)
{
	emit_add(a, true, 0, 0, spr_a, a_lsb, spr_b, b_lsb, 16);
	emit_br_imm(a, miss_lbl, 0, 0, 16, 0, true);
}

static int zx_np_asm_resolve(struct zx_ppu_asm *a)
{
	u32 i;

	a->lbl_pc[LBL_EXT_CPU_RX] = ZX_PPU_PC_CPU_RX;
	a->lbl_bound[LBL_EXT_CPU_RX] = true;

	if (a->error)
		return -ENOSPC;

	for (i = 0; i < a->count; i++) {
		u32 kind = a->fixup_kind[i];
		u32 lbl = a->fixup_lbl[i];
		u32 tgt;

		if (kind == FIX_NONE)
			continue;
		if (lbl >= LBL_COUNT || !a->lbl_bound[lbl])
			return -EINVAL;

		tgt = a->lbl_pc[lbl];
		if (tgt >= 16384U)
			return -ERANGE;

		if (kind == FIX_JMP) {
			u32 ret_pc = a->fixup_pc[i] + 1U;

			a->insns[i].hi |= (ret_pc >> 1) & 0x1fffU;
			a->insns[i].lo |= ((ret_pc & 1U) << 31) |
					  ((tgt & 0x3fffU) << 15);
		} else {
			/* FIX_BR_IMM and FIX_BR_LE_IMM share identical target bits */
			a->insns[i].hi |= ((tgt >> 6) & 0xffU) << 9;
			a->insns[i].lo |= (tgt & 0x3fU) << 13;
		}
	}

	return 0;
}

static inline u8 zx_np_wifi_band_port(const struct zx279132_eth *eth, u8 band)
{
	if (eth->is_zx279133)
		return band == 0 ? ZX279133_WOE_NP_PORT0 : ZX279133_WOE_NP_PORT1;
	return band == 0 ? ZX279132_WOE_NP_PORT0 : ZX279132_WOE_NP_PORT1;
}

static inline u16 zx_np_wifi_band_qid(const struct zx279132_eth *eth, u8 band)
{
	if (eth->is_zx279133)
		return band == 0 ? ZX279133_WOE_EG_QID0 : ZX279133_WOE_EG_QID1;
	return band == 0 ? ZX279132_WOE_EG_QID0 : ZX279132_WOE_EG_QID1;
}

static inline int zx_np_wifi_port_to_band(const struct zx279132_eth *eth, u8 port)
{
	if (port == zx_np_wifi_band_port(eth, 0))
		return 0;
	if (port == zx_np_wifi_band_port(eth, 1))
		return 1;
	return -1;
}

static int zx_np_build_fast_l3_ppu(struct zx279132_eth *eth,
				     struct zx_ppu_asm *a)
{
	u32 bucket_bits = eth->is_zx279133 ? 10U : 9U;

	memset(a, 0, sizeof(*a));

	/*
	 * Register allocation across ZX_PPU_PC_FAST_L3 (0x0040):
	 *   SPR6: PKT base ptrs (ptr0=[7:0], ptr1=[23:16]), SPR7: L4 offset [9:0]
	 *   SPR8: [7:0]=in_l2_len, [8]=rx_vlan, [9]=rx_pppoe, [10]=is_ipv6,
	 *         [21:16]=in_port, [31:24]=sop_in
	 *   SPR9: [15:0]=rx_pppoe_sid, [27:16]=rx_vid (reused after hit:
	 *         [7:0]=sop_out, [15:8]=wifi_bss, [31:16]=wifi_txp_flags/tx_pppoe_sid)
	 *   SPR10: [7:0]=ip_proto, [15:8]=L3_base, [23:16]=L4_base
	 *   SPR11: [15:0]=l3_tot_len, [31:16]=pppoe_plen
	 *   SPR12: dmac[0..3] (after hit: eg_smac[0..3])
	 *   SPR13[31:16]: dmac[4..5] (after hit: eg_smac[4..5])
	 *   SPR14: [15:0]=in_pkt_len
	 *   SPR15: match_ports (sport[31:16] | dport[15:0])
	 *   SPR16..19: match_sip4 / match_sip6[0..3]
	 *   SPR20..23: match_dip6[0..3] (or SPR17=match_dip4)
	 *   SPR24: [13:0]=eram_slot, [28:16]=flow_id (13-bit, way=[18:16])
	 *   SPR25..28: matched Row +0 (w0..w3)
	 *   SPR29: [15:0]=eg_pkt_len, [16]=udp_zero_csum
	 *   SPR32..35: SE_ERAM_READ output
	 */

	/* ----- Stage 1: Load KEY metadata & validate OMCI/port/headroom ----- */
	/* PPU ME thread-init prologue present at all SPA entry points */
	ppu_emit(a, 0x0012c000U, 0x0001001fU, NULL, NULL);
	ppu_emit(a, 0x00130000U, 0x0000001fU, NULL, NULL);
	ppu_emit(a, 0x0013c000U, 0x0001001fU, NULL, NULL);
	ppu_emit(a, 0x00144000U, 0x0001001fU, NULL, NULL);
	ppu_emit(a, 0x0014c000U, 0x0001001fU, NULL, NULL);
	ppu_emit(a, 0x00154000U, 0x0001001fU, NULL, NULL);
	ppu_emit(a, 0x0015c000U, 0x0001001fU, NULL, NULL);
	ppu_emit(a, 0x0011c000U, 0x0001001fU, NULL, NULL);

	emit_load_key(a, 4, 0x38U, 4);
	emit_load_key(a, 5, 0x28U, 4);
	emit_load_key(a, 14, 0x40U, 4);
	emit_load_key(a, 1, 0x50U, 8); /* SPR0=KEY[0x50], SPR1=KEY[0x54] (sport) */
	emit_nop(a);

	/* NOTE: KEY[0x38][16] is Color (green=1); only punt OMCI flags/trap_code */
	emit_br_imm(a, LBL_EXT_CPU_RX, 4, 17, 1, 1, false);   /* omci_l3 */

	emit_zero32(a, 6);
	emit_zero32(a, 7);
	emit_zero32(a, 8);
	emit_mov(a, 8, 0, 4, 25, 7);                          /* trap_code[6:0] */
	emit_br_imm(a, LBL_EXT_CPU_RX, 8, 0, 8, 0x23U, false);
	emit_imm(a, 8, 0, 0U, 16);
	emit_zero32(a, 9);
	emit_zero32(a, 10);
	emit_zero32(a, 11);
	emit_zero32(a, 13);
	emit_zero32(a, 24);
	emit_zero32(a, 29);

	emit_mov(a, 8, 24, 5, 8, 8);   /* sop_in = KEY[0x28][15:8] */
	emit_mov(a, 8, 16, 1, 26, 6);  /* in_port = KEY[0x54][31:26] */
	emit_mov(a, 0, 0, 14, 18, 14); /* save in_pkt_len[13:0] */
	emit_zero32(a, 14);
	emit_mov(a, 14, 0, 0, 0, 14);  /* SPR14 = (u32)in_pkt_len */

	emit_br_le_imm(a, LBL_EXT_CPU_RX, 8, 24, 8, 15); /* sop_in >= 16 */

	/* Accept PON port 0 or UNI ports 1..6 (SMAC0..3, XMAC0/Chip_201, XMAC1) */
	emit_br_imm(a, LBL_INPORT_OK, 8, 16, 8, 0, false);
	emit_br_imm(a, LBL_INPORT_OK, 8, 16, 8, 1, false);
	emit_br_imm(a, LBL_INPORT_OK, 8, 16, 8, 2, false);
	emit_br_imm(a, LBL_INPORT_OK, 8, 16, 8, 3, false);
	emit_br_imm(a, LBL_INPORT_OK, 8, 16, 8, 4, false);
	emit_br_imm(a, LBL_INPORT_OK, 8, 16, 8, 5, false);
	emit_br_imm(a, LBL_INPORT_OK, 8, 16, 8, 6, false);
	emit_jmp(a, LBL_EXT_CPU_RX);

	emit_lbl(a, LBL_INPORT_OK);

	/* ----- Stage 2: Parse L2 (DMAC, optional 802.1Q, optional PPPoE) ----- */
	emit_mov(a, 6, 0, 8, 24, 8); /* SPR6[7:0] = sop_in */
	emit_imm(a, 8, 0, 14, 8);    /* in_l2_len = 14 */
	emit_nop(a);

	emit_load_pkt(a, 12, 0, 0x08U, 0, 4);  /* DMAC[0..3] */
	emit_load_pkt(a, 13, 2, 0x08U, 4, 2);  /* DMAC[4..5] in [31:16] */
	emit_load_pkt(a, 0, 0, 0x08U, 12, 2);  /* eth_type */
	emit_nop(a);

	/* Reject multicast/broadcast DMAC (DMAC[0] bit 0 -> SPR12[24]) */
	emit_br_imm(a, LBL_EXT_CPU_RX, 12, 24, 1, 1, false);

	/* Check optional 4-byte Chip_201 mini-OLT tag (0x0703 0x0000) */
	emit_br_imm(a, LBL_NO_MINIOLT, 0, 8, 8, 0x07U, true);
	emit_br_imm(a, LBL_NO_MINIOLT, 0, 0, 8, 0x03U, true);
	emit_imm(a, 8, 0, 18, 8);                  /* in_l2_len = 18 */
	emit_add_imm(a, false, 6, 0, 6, 0, 4, 8);  /* ptr0 = sop_in + 4 */
	emit_nop(a);
	emit_load_pkt(a, 0, 0, 0x08U, 12, 2);      /* inner eth_type at sop_in + 16 */
	emit_nop(a);

	emit_lbl(a, LBL_NO_MINIOLT);

	/* Check optional single 802.1Q tag (0x8100) */
	emit_br_imm(a, LBL_NO_VLAN, 0, 8, 8, 0x81U, true);
	emit_br_imm(a, LBL_NO_VLAN, 0, 0, 8, 0x00U, true);
	emit_imm(a, 8, 8, 1, 1);     /* rx_vlan = 1 */
	emit_add_imm(a, false, 8, 0, 8, 0, 4, 8); /* in_l2_len += 4 (18 or 22) */
	emit_load_pkt(a, 1, 0, 0x08U, 14, 2); /* TCI */
	emit_load_pkt(a, 0, 0, 0x08U, 16, 2); /* inner eth_type */
	emit_nop(a);
	emit_mov(a, 9, 16, 1, 0, 12); /* rx_vid = TCI[11:0] */

	emit_lbl(a, LBL_NO_VLAN);
	/* Check optional PPPoE Session (0x8864) */
	emit_br_imm(a, LBL_NOT_PPPOE, 0, 8, 8, 0x88U, true);
	emit_br_imm(a, LBL_NOT_PPPOE, 0, 0, 8, 0x64U, true);

	emit_add(a, false, 6, 0, 8, 24, 8, 0, 8); /* ptr0 = sop_in + in_l2_len */
	emit_nop(a);
	emit_load_pkt(a, 1, 0, 0x08U, 0, 4); /* ver_type[31:24], code[23:16], sid[15:0] */
	emit_load_pkt(a, 2, 0, 0x08U, 4, 4); /* pppoe_plen[31:16], ppp_proto[15:0] */
	emit_nop(a);
	emit_br_imm(a, LBL_EXT_CPU_RX, 1, 24, 8, 0x11U, true); /* ver=1, type=1 */
	emit_br_imm(a, LBL_EXT_CPU_RX, 1, 16, 8, 0x00U, true); /* Session Data */
	emit_imm(a, 8, 9, 1, 1);                              /* rx_pppoe = 1 */
	emit_mov(a, 9, 0, 1, 0, 16);                          /* rx_pppoe_sid */
	emit_mov(a, 11, 16, 2, 16, 16);                       /* pppoe_plen */
	emit_add_imm(a, false, 8, 0, 8, 0, 8, 8);             /* in_l2_len += 8 */

	emit_br_imm(a, LBL_EXT_CPU_RX, 2, 8, 8, 0x00U, true);
	emit_br_imm(a, LBL_L3_IPV4, 2, 0, 8, 0x21U, false);
	emit_br_imm(a, LBL_L3_IPV6, 2, 0, 8, 0x57U, false);
	emit_jmp(a, LBL_EXT_CPU_RX);

	emit_lbl(a, LBL_NOT_PPPOE);
	/* Check 0x86dd -> IPv6, 0x0800 -> IPv4 (lower 0xdd byte verified at LBL_L3_IPV6) */
	emit_br_imm(a, LBL_L3_IPV6, 0, 8, 8, 0x86U, false);
	emit_br_imm(a, LBL_EXT_CPU_RX, 0, 8, 8, 0x08U, true);
	emit_br_imm(a, LBL_L3_IPV4, 0, 0, 8, 0x00U, false);
	emit_jmp(a, LBL_EXT_CPU_RX);

	/* ----- Stage 3A: IPv4 Parse & Validation ----- */
	emit_lbl(a, LBL_L3_IPV4);
	emit_imm(a, 8, 10, 0, 1); /* is_ipv6 = 0 */
	emit_add(a, false, 10, 8, 8, 24, 8, 0, 8); /* L3_base = sop_in + in_l2_len */
	emit_mov(a, 6, 16, 10, 8, 8);              /* SPR6[23:16] = L3_base */
	emit_nop(a);

	emit_load_pkt(a, 0, 0, 0x28U, 0, 4);   /* ver_ihl[31:24], tot_len[15:0] */
	emit_load_pkt(a, 1, 0, 0x28U, 6, 4);   /* frag[31:16], ttl[15:8], proto[7:0] */
	emit_load_pkt(a, 16, 0, 0x28U, 12, 4); /* sip4 */
	emit_load_pkt(a, 17, 0, 0x28U, 16, 4); /* dip4 */
	emit_nop(a);

	emit_br_imm(a, LBL_EXT_CPU_RX, 0, 24, 8, 0x45U, true); /* IHL==5, IPv4 */
	emit_br_imm(a, LBL_EXT_CPU_RX, 1, 24, 6, 0x00U, true); /* MF/frag_off hi */
	emit_br_imm(a, LBL_EXT_CPU_RX, 1, 16, 8, 0x00U, true); /* frag_off lo */
	emit_br_le_imm(a, LBL_EXT_CPU_RX, 1, 8, 8, 1);         /* TTL > 1 */

	emit_mov(a, 10, 0, 1, 0, 8);  /* ip_proto */
	emit_mov(a, 11, 0, 0, 0, 16); /* l3_tot_len */

	/* Check l3_tot_len >= 28 and in_pkt_len >= in_l2_len + l3_tot_len */
	emit_zero32(a, 2);
	emit_mov(a, 2, 0, 11, 0, 16);
	emit_add_imm(a, true, 3, 0, 2, 0, 28, 32);
	emit_br_imm(a, LBL_EXT_CPU_RX, 3, 31, 1, 1, false); /* l3_tot_len < 28 */

	emit_zero32(a, 3);
	emit_mov(a, 3, 0, 8, 0, 8);
	emit_add(a, false, 3, 0, 3, 0, 2, 0, 32); /* in_l2_len + l3_tot_len */
	emit_add(a, true, 4, 0, 14, 0, 3, 0, 32); /* in_pkt_len - expected */
	emit_br_imm(a, LBL_EXT_CPU_RX, 4, 31, 1, 1, false);

	/* If rx_pppoe == 1, verify pppoe_plen == l3_tot_len + 2 */
	emit_br_imm(a, LBL_V4_NO_PPPOE_LEN, 8, 9, 1, 0, false);
	emit_add_imm(a, false, 3, 0, 11, 0, 2, 16);
	emit_cmp16_ne(a, LBL_EXT_CPU_RX, 11, 16, 3, 0);

	emit_lbl(a, LBL_V4_NO_PPPOE_LEN);
	emit_add_imm(a, false, 10, 16, 10, 8, 20, 8); /* L4_base = L3_base + 20 */
	emit_br_imm(a, LBL_L4_V4_TCP, 10, 0, 8, IPPROTO_TCP, false);
	emit_br_imm(a, LBL_L4_UDP, 10, 0, 8, IPPROTO_UDP, false);
	emit_jmp(a, LBL_EXT_CPU_RX);

	emit_lbl(a, LBL_L4_V4_TCP);
	emit_add_imm(a, true, 3, 0, 2, 0, 40, 32);
	emit_br_imm(a, LBL_EXT_CPU_RX, 3, 31, 1, 1, false); /* l3_tot_len < 40 */
	emit_jmp(a, LBL_L4_TCP);

	/* ----- Stage 3B: IPv6 Parse & Validation ----- */
	emit_lbl(a, LBL_L3_IPV6);
	/* When coming from NOT_PPPOE, verify eth_type[7:0] == 0xdd (harmless if PPPoE) */
	emit_br_imm(a, LBL_V6_NO_PPPOE_LEN, 8, 9, 1, 1, false); /* reuse if already pppoe */
	emit_br_imm(a, LBL_EXT_CPU_RX, 0, 0, 8, 0xddU, true);
	emit_lbl(a, LBL_V6_NO_PPPOE_LEN);

	emit_imm(a, 8, 10, 1, 1); /* is_ipv6 = 1 */
	emit_add(a, false, 10, 8, 8, 24, 8, 0, 8); /* L3_base = sop_in + in_l2_len */
	emit_mov(a, 6, 16, 10, 8, 8);              /* SPR6[23:16] = L3_base */
	emit_nop(a);

	emit_load_pkt(a, 0, 0, 0x28U, 0, 4);  /* version[31:28] */
	emit_load_pkt(a, 1, 0, 0x28U, 4, 4);  /* pay_len[31:16], nexthdr[15:8], hop_limit[7:0] */
	emit_load_pkt(a, 16, 0, 0x28U, 8, 4);
	emit_load_pkt(a, 17, 0, 0x28U, 12, 4);
	emit_load_pkt(a, 18, 0, 0x28U, 16, 4);
	emit_load_pkt(a, 19, 0, 0x28U, 20, 4);
	emit_load_pkt(a, 20, 0, 0x28U, 24, 4);
	emit_load_pkt(a, 21, 0, 0x28U, 28, 4);
	emit_load_pkt(a, 22, 0, 0x28U, 32, 4);
	emit_load_pkt(a, 23, 0, 0x28U, 36, 4);
	emit_nop(a);

	emit_br_imm(a, LBL_EXT_CPU_RX, 0, 28, 4, 6U, true); /* version == 6 */
	emit_br_le_imm(a, LBL_EXT_CPU_RX, 1, 0, 8, 1);      /* hop_limit > 1 */

	emit_mov(a, 10, 0, 1, 8, 8); /* ip_proto = nexthdr */
	emit_zero32(a, 2);
	emit_mov(a, 2, 0, 1, 16, 16); /* SPR2 = pay_len */
	emit_add_imm(a, true, 3, 0, 2, 0, 8, 32);
	emit_br_imm(a, LBL_EXT_CPU_RX, 3, 31, 1, 1, false); /* pay_len < 8 */
	emit_add_imm(a, false, 2, 0, 2, 0, 40, 32);         /* l3_tot_len = pay_len + 40 */
	/* Reject if l3_tot_len > 1500 */
	emit_add_imm(a, true, 3, 0, 2, 0, 1501, 32);
	emit_br_imm(a, LBL_EXT_CPU_RX, 3, 31, 1, 0, false); /* >= 1501 */
	emit_mov(a, 11, 0, 2, 0, 16);

	emit_zero32(a, 3);
	emit_mov(a, 3, 0, 8, 0, 8);
	emit_add(a, false, 3, 0, 3, 0, 2, 0, 32);
	emit_add(a, true, 4, 0, 14, 0, 3, 0, 32);
	emit_br_imm(a, LBL_EXT_CPU_RX, 4, 31, 1, 1, false);

	/* If rx_pppoe == 1, verify pppoe_plen == l3_tot_len + 2 */
	emit_br_imm(a, LBL_L4_V6_TCP, 8, 9, 1, 0, false); /* jump to after pppoe len check */
	emit_add_imm(a, false, 3, 0, 11, 0, 2, 16);
	emit_cmp16_ne(a, LBL_EXT_CPU_RX, 11, 16, 3, 0);

	emit_lbl(a, LBL_L4_V6_TCP);
	emit_add_imm(a, false, 10, 16, 10, 8, 40, 8); /* L4_base = L3_base + 40 */
	emit_br_imm(a, LBL_L4_UDP, 10, 0, 8, IPPROTO_UDP, false);
	emit_br_imm(a, LBL_EXT_CPU_RX, 10, 0, 8, IPPROTO_TCP, true);
	/* TCP requires l3_tot_len >= 60 */
	emit_add_imm(a, true, 3, 0, 2, 0, 60, 32);
	emit_br_imm(a, LBL_EXT_CPU_RX, 3, 31, 1, 1, false);

	/* ----- Stage 3C: L4 Parse (TCP / UDP) ----- */
	emit_lbl(a, LBL_L4_TCP);
	emit_mov(a, 6, 0, 10, 16, 8); /* SPR6[7:0] = L4_base */
	emit_nop(a);
	emit_load_pkt(a, 15, 0, 0x08U, 0, 4); /* ports */
	emit_load_pkt(a, 0, 0, 0x08U, 12, 1); /* data_offset in [7:4] */
	emit_load_pkt(a, 1, 0, 0x08U, 13, 1); /* tcp_flags in [7:0] */
	emit_nop(a);
	emit_br_le_imm(a, LBL_EXT_CPU_RX, 0, 0, 8, 0x4fU);  /* data_off >= 5 */
	emit_br_imm(a, LBL_EXT_CPU_RX, 1, 0, 3, 0, true);   /* FIN|SYN|RST == 0 */
	emit_jmp(a, LBL_HASH_LOOKUP);

	emit_lbl(a, LBL_L4_UDP);
	emit_mov(a, 6, 0, 10, 16, 8);
	emit_nop(a);
	emit_load_pkt(a, 15, 0, 0x08U, 0, 4); /* ports */
	emit_load_pkt(a, 0, 0, 0x08U, 6, 2);  /* UDP csum in SPR0[15:0] */
	emit_nop(a);
	/* RFC 6935: punt IPv6 UDP with zero checksum before ERAM/SE_STAT */
	emit_br_imm(a, LBL_HASH_LOOKUP, 8, 10, 1, 0, false);
	emit_br_imm(a, LBL_HASH_LOOKUP, 0, 8, 8, 0, true);
	emit_br_imm(a, LBL_EXT_CPU_RX, 0, 0, 8, 0, false);

	/* ----- Stage 4: Asymmetric Rotated 5-Tuple Hash & 8-Way ERAM Lookup ----- */
	emit_lbl(a, LBL_HASH_LOOKUP);
	emit_br_imm(a, LBL_HASH_V6, 8, 10, 1, 1, false);
	/* IPv4: h32 = sip4 + rol32(dip4, 7) + ports + rol32(ports, 11) */
	emit_zero32(a, 1);
	emit_mov(a, 1, 7, 17, 0, 25);
	emit_mov(a, 1, 0, 17, 25, 7);
	emit_zero32(a, 2);
	emit_mov(a, 2, 11, 15, 0, 21);
	emit_mov(a, 2, 0, 15, 21, 11);
	emit_add(a, false, 0, 0, 16, 0, 1, 0, 32);
	emit_add(a, false, 0, 0, 0, 0, 15, 0, 32);
	emit_add(a, false, 0, 0, 0, 0, 2, 0, 32);
	emit_jmp(a, LBL_HASH_FOLD);

	emit_lbl(a, LBL_HASH_V6);
	/* IPv6: s32 = sum(sip6), d32 = sum(dip6), h32 = s32 + rol32(d32, 7) + ports + rol32(ports, 11) */
	emit_add(a, false, 0, 0, 16, 0, 17, 0, 32);
	emit_add(a, false, 0, 0, 0, 0, 18, 0, 32);
	emit_add(a, false, 0, 0, 0, 0, 19, 0, 32);
	emit_add(a, false, 3, 0, 20, 0, 21, 0, 32);
	emit_add(a, false, 3, 0, 3, 0, 22, 0, 32);
	emit_add(a, false, 3, 0, 3, 0, 23, 0, 32);
	emit_zero32(a, 1);
	emit_mov(a, 1, 7, 3, 0, 25);
	emit_mov(a, 1, 0, 3, 25, 7);
	emit_zero32(a, 2);
	emit_mov(a, 2, 11, 15, 0, 21);
	emit_mov(a, 2, 0, 15, 21, 11);
	emit_add(a, false, 0, 0, 0, 0, 1, 0, 32);
	emit_add(a, false, 0, 0, 0, 0, 15, 0, 32);
	emit_add(a, false, 0, 0, 0, 0, 2, 0, 32);

	emit_lbl(a, LBL_HASH_FOLD);
	/* h16 = (u16)((h32 & 0xffff) + (h32 >> 16)) */
	emit_zero32(a, 1);
	emit_zero32(a, 2);
	emit_mov(a, 1, 0, 0, 0, 16);
	emit_mov(a, 2, 0, 0, 16, 16);
	emit_add(a, false, 0, 0, 1, 0, 2, 0, 16);
	/* Add meta16 = ((in_port & 0x3f) << 8) | ip_proto */
	emit_zero32(a, 1);
	emit_mov(a, 1, 8, 8, 16, 6);
	emit_mov(a, 1, 0, 10, 0, 8);
	emit_add(a, false, 0, 0, 0, 0, 1, 0, 16);
	/* 3-slice fold into B bits (10 on ZX279133, 9 on ZX279132):
	 * bucket = ((h16 & mask) + (h16 >> B) + ((h16 >> 6) & mask)) & mask
	 */
	emit_zero32(a, 1);
	emit_zero32(a, 2);
	emit_zero32(a, 3);
	emit_mov(a, 1, 0, 0, 0, bucket_bits);
	emit_mov(a, 2, 0, 0, bucket_bits, 16U - bucket_bits);
	emit_mov(a, 3, 0, 0, 6U, bucket_bits);
	emit_add(a, false, 0, 0, 1, 0, 2, 0, bucket_bits);
	emit_add(a, false, 0, 0, 0, 0, 3, 0, bucket_bits);

	/*
	 * Precompute expected Row +0 w0 in SPR29 and expected Row +0 w1 in SPR28:
	 *   w0: BIT(31)=1 | is_ipv6[30] | rx_vlan[29] | rx_pppoe[28] |
	 *       ip_proto[23:16] | in_l2_len[15:8] | in_port[5:0]
	 *   w1: rx_vid[27:16] | rx_pppoe_sid[15:0]
	 */
	emit_zero32(a, 29);
	emit_imm(a, 29, 31, 1, 1);
	emit_mov(a, 29, 30, 8, 10, 1);  /* is_ipv6 -> BIT(30) */
	emit_mov(a, 29, 29, 8, 8, 1);   /* rx_vlan -> BIT(29) */
	emit_mov(a, 29, 28, 8, 9, 1);   /* rx_pppoe -> BIT(28) */
	emit_mov(a, 29, 16, 10, 0, 8);  /* ip_proto */
	emit_mov(a, 29, 8, 8, 0, 8);   /* in_l2_len */
	emit_mov(a, 29, 0, 8, 16, 6);  /* in_port */
	emit_zero32(a, 28);
	emit_mov(a, 28, 16, 9, 16, 12); /* rx_vid */
	emit_mov(a, 28, 0, 9, 0, 16);   /* rx_pppoe_sid */

	/* flow_id in SPR24[28:16] = bucket << 3; eram_slot in SPR24[13:0] */
	emit_zero32(a, 24);
	emit_mov(a, 24, 19, 0, 0, bucket_bits);
	emit_mov(a, 24, 3, 0, 0, bucket_bits);
	if (eth->is_zx279133) {
		/* Skip QMG SERAM blocks 1..2 (0x1000..0x2fff) for buckets >= 128 */
		emit_br_imm(a, LBL_PROBE_INIT_DONE, 0, 7, 3, 0U, false);
		emit_add_imm(a, false, 24, 0, 24, 0, ZX_NP_133_HOLE_SKIP_SLOTS, 16);
		emit_lbl(a, LBL_PROBE_INIT_DONE);
	}

	emit_lbl(a, LBL_PROBE_LOOP);
	emit_eram_read(a, 24, 0); /* Row +0 */
	emit_br_imm(a, LBL_PROBE_NEXT, 32, 31, 1, 0, false); /* !valid */
	emit_cmp32_ne(a, LBL_PROBE_NEXT, 32, 29);            /* w0 */
	emit_cmp32_ne(a, LBL_PROBE_NEXT, 33, 28);            /* w1 */

	/* Copy Row +0 into SPR25..28 before issuing further ERAM reads */
	emit_mov(a, 25, 0, 32, 0, 32);
	emit_mov(a, 26, 0, 33, 0, 32);
	emit_mov(a, 27, 0, 34, 0, 32);
	emit_mov(a, 28, 0, 35, 0, 32);

	/* Compare 5-tuple */
	emit_br_imm(a, LBL_PROBE_V6, 8, 10, 1, 1, false);
	emit_eram_read(a, 24, 1); /* v4 Row +1 */
	emit_cmp32_ne(a, LBL_PROBE_NEXT, 32, 16);
	emit_cmp32_ne(a, LBL_PROBE_NEXT, 33, 17);
	emit_cmp32_ne(a, LBL_PROBE_NEXT, 34, 15);
	emit_eram_read(a, 24, 3); /* Row +3: SPR34[5:0] = mac_pair_id */
	emit_jmp(a, LBL_PROBE_CHECK_DMAC);

	emit_lbl(a, LBL_PROBE_V6);
	emit_eram_read(a, 24, 1); /* v6 Row +1: sip6[0..3] */
	emit_cmp32_ne(a, LBL_PROBE_NEXT, 32, 16);
	emit_cmp32_ne(a, LBL_PROBE_NEXT, 33, 17);
	emit_cmp32_ne(a, LBL_PROBE_NEXT, 34, 18);
	emit_cmp32_ne(a, LBL_PROBE_NEXT, 35, 19);
	emit_eram_read(a, 24, 2); /* v6 Row +2: dip6[0..3] */
	emit_cmp32_ne(a, LBL_PROBE_NEXT, 32, 20);
	emit_cmp32_ne(a, LBL_PROBE_NEXT, 33, 21);
	emit_cmp32_ne(a, LBL_PROBE_NEXT, 34, 22);
	emit_cmp32_ne(a, LBL_PROBE_NEXT, 35, 23);
	emit_eram_read(a, 24, 3); /* v6 Row +3: SPR34[5:0]=mac_pair_id, SPR35=orig_ports */
	emit_cmp32_ne(a, LBL_PROBE_NEXT, 35, 15);

	emit_lbl(a, LBL_PROBE_CHECK_DMAC);
	{
		u32 rmask[ZX_PPU_NUM_SPRS] = { 0 };
		u32 wmask[ZX_PPU_NUM_SPRS] = { 0 };

		emit_zero32(a, 3);
		if (eth->is_zx279133) {
			/* 16 Way-7 slots in buckets 896..911: 0x901c | ((id&0x3c)<<3) | (id&3) */
			emit_imm(a, 3, 0, 0x901cU, 16);
			emit_mov(a, 3, 0, 34, 0, 2);
			emit_mov(a, 3, 5, 34, 2, 4);
		} else {
			/* Contiguous 64 rows at ERAM 0x9000 (SDT offset 0x4000) */
			emit_imm(a, 3, 0, 0x4000U, 16);
			emit_mov(a, 3, 0, 34, 0, 6);
		}
		rmask[3] = ~0U;
		ppu_emit(a, 0x05400018U, 0x00000523U, rmask, NULL);
		wmask[32] = ~0U;
		wmask[33] = ~0U;
		wmask[34] = ~0U;
		wmask[35] = ~0U;
		ppu_emit(a, 0x00180002U, 0x00000002U, NULL, wmask);
	}
	/* Compare match_dmac: SPR32[15:0]=dmac[0..1], SPR33[31:16]=dmac[2..3], SPR33[15:0]=dmac[4..5] */
	emit_cmp16_ne(a, LBL_PROBE_NEXT, 32, 0, 12, 16);
	emit_cmp16_ne(a, LBL_PROBE_NEXT, 33, 16, 12, 0);
	emit_cmp16_ne(a, LBL_PROBE_NEXT, 33, 0, 13, 16);
	/* Guaranteed hit: save eg_smac from SPR34/SPR35 into SPR12/SPR13[31:16] */
	emit_mov(a, 12, 0, 34, 0, 32);
	emit_mov(a, 13, 16, 35, 16, 16);

	emit_lbl(a, LBL_PROBE_MATCH_DONE);
	emit_jmp(a, LBL_HIT);

	emit_lbl(a, LBL_PROBE_NEXT);
	/* Restore SPR29 (w0) and SPR28 (w1) before next way */
	emit_zero32(a, 29);
	emit_imm(a, 29, 31, 1, 1);
	emit_mov(a, 29, 30, 8, 10, 1);  /* is_ipv6 -> BIT(30) */
	emit_mov(a, 29, 29, 8, 8, 1);   /* rx_vlan -> BIT(29) */
	emit_mov(a, 29, 28, 8, 9, 1);   /* rx_pppoe -> BIT(28) */
	emit_mov(a, 29, 16, 10, 0, 8);
	emit_mov(a, 29, 8, 8, 0, 8);
	emit_mov(a, 29, 0, 8, 16, 6);
	emit_zero32(a, 28);
	emit_mov(a, 28, 16, 9, 16, 12);
	emit_mov(a, 28, 0, 9, 0, 16);

	emit_br_imm(a, LBL_EXT_CPU_RX, 24, 16, 3, 7, false); /* way == 7 exhausted */
	emit_add_imm(a, false, 24, 16, 24, 16, 1, 16);       /* flow_id++ */
	emit_add_imm(a, false, 24, 0, 24, 0, 1, 16);         /* eram_slot++ */
	emit_jmp(a, LBL_PROBE_LOOP);

	/* ----- Stage 5: Hit! MTU Check, SE_STAT, L3/L4 NAT, L2 & WB ----- */
	emit_lbl(a, LBL_HIT);
	/* Check l3_tot_len <= flow_l3_mtu (SPR27[31:16]) */
	emit_zero32(a, 0);
	emit_zero32(a, 1);
	emit_mov(a, 0, 0, 27, 16, 16); /* flow_l3_mtu */
	emit_mov(a, 1, 0, 11, 0, 16);  /* l3_tot_len */
	emit_add(a, true, 0, 0, 0, 0, 1, 0, 32);
	emit_br_imm(a, LBL_EXT_CPU_RX, 0, 31, 1, 1, false); /* frag needed */

	/* Atomic SE_STAT (SDT 0x1d, stat_mode=2) dual 64-bit pkt (SPR4=1) + byte (SPR5) */
	{
		u32 r3[ZX_PPU_NUM_SPRS] = { [3] = ~0U };
		u32 r45[ZX_PPU_NUM_SPRS] = { [4] = ~0U, [5] = ~0U };

		emit_zero32(a, 3);
		emit_imm(a, 3, 23, 0x34U, 6);
		emit_mov(a, 3, 1, 24, 16, 13); /* stat_index = 13-bit flow_id << 1 */
		emit_zero32(a, 4);
		emit_imm(a, 4, 0, 1U, 16);     /* +1 packet */
		emit_zero32(a, 5);
		emit_mov(a, 5, 0, 11, 0, 16);  /* +l3_tot_len bytes */
		ppu_emit(a, 0x05480018U, 0x00000523U, r3, NULL); /* SE_STAT_ADDR */
		ppu_emit(a, 0x05484028U, 0x00000527U, r45, NULL); /* SE_STAT_DATA */
		ppu_emit(a, 0x00180003U, 0xa0000003U, NULL, NULL); /* SE_STAT_INC SDT 0x1d */
	}

	/* Clear SPR29 (will hold [15:0]=eg_pkt_len, [16]=udp_zero_csum) */
	emit_zero32(a, 29);

	/*
	 * Load L4 checksum into SPR5[31:16] if any NAT/port mangle is enabled
	 * OR for all packets when v4 is routed (loading SPR7=6 or 16).
	 */
	emit_mov(a, 6, 0, 10, 16, 8); /* ptr0 = L4_base */
	emit_imm(a, 7, 0, 6U, 10);     /* UDP csum offset = 6 */
	emit_br_imm(a, LBL_L4_CSUM_SKIP_LOAD, 10, 0, 8, IPPROTO_UDP, false);
	emit_imm(a, 7, 0, 16U, 10);    /* TCP csum offset = 16 */
	emit_lbl(a, LBL_L4_CSUM_SKIP_LOAD);
	emit_nop(a);
	emit_load_pkt(a, 5, 2, 0x00U, 0, 2); /* SPR5[31:16] = L4 csum */
	emit_nop(a);
	emit_br_imm(a, LBL_REWRITE_V4, 8, 10, 1, 0, false);
	emit_jmp(a, LBL_REWRITE_V6);

	/* ----- IPv4 Rewrite ----- */
	emit_lbl(a, LBL_REWRITE_V4);
	/* Record UDP zero-checksum if proto == UDP && csum == 0 */
	emit_br_imm(a, LBL_V4_CHK_PORTS, 10, 0, 8, IPPROTO_TCP, false);
	emit_br_imm(a, LBL_V4_CHK_PORTS, 5, 24, 8, 0, true);
	emit_br_imm(a, LBL_V4_CHK_PORTS, 5, 16, 8, 0, true);
	emit_imm(a, 29, 16, 1, 1); /* udp_zero_csum = 1 */
	emit_lbl(a, LBL_V4_CHK_PORTS);

	/* Load IPv4 header checksum into SPR5[15:0] */
	emit_load_pkt(a, 5, 0, 0x28U, 10, 2);
	/* Skip TTL decrement and IPv4 csum update on L2 bridge flows */
	emit_br_imm(a, LBL_V4_AFTER_TTL, 27, 1, 1, 1, false);
	/* Load IPv4+8 (TTL, Proto) into SPR31[15:0] */
	emit_load_pkt(a, 31, 0, 0x28U, 8, 2);
	emit_nop(a);
	emit_mov(a, 31, 16, 31, 0, 16);
	emit_add_imm(a, true, 31, 24, 31, 24, 1, 8); /* new TTL */
	emit_nop(a);
	emit_csum16_ip4(a, 31);
	emit_store_pkt(a, 31, 3, 1, 8, 1); /* PKT[L3+8] = new TTL */
	emit_lbl(a, LBL_V4_AFTER_TTL);

	/* Check SNAT / DNAT */
	emit_br_imm(a, LBL_SKIP_DNAT, 27, 5, 2, 0, false);
	emit_eram_read(a, 24, 2); /* SPR32 = new_sip4, SPR33 = new_dip4 */
	emit_mov(a, 2, 0, 32, 0, 32);
	emit_mov(a, 4, 0, 33, 0, 32);

	/* SNAT (bit 6) */
	emit_br_imm(a, LBL_SKIP_SNAT, 27, 6, 1, 0, false);
	emit_mov(a, 30, 0, 16, 0, 16);  /* old sip lo16 */
	emit_mov(a, 30, 16, 2, 0, 16);  /* new sip lo16 */
	emit_mov(a, 31, 0, 16, 16, 16); /* old sip hi16 */
	emit_mov(a, 31, 16, 2, 16, 16); /* new sip hi16 */
	emit_store_pkt(a, 2, 0, 1, 12, 4);
	emit_nop(a);
	emit_csum16_ip4(a, 30);
	emit_csum16_l4(a, 30);
	emit_csum16_ip4(a, 31);
	emit_csum16_l4(a, 31);

	emit_lbl(a, LBL_SKIP_SNAT);
	/* DNAT (bit 5) */
	emit_br_imm(a, LBL_SKIP_DNAT, 27, 5, 1, 0, false);
	emit_mov(a, 30, 0, 17, 0, 16);  /* old dip lo16 */
	emit_mov(a, 30, 16, 4, 0, 16);  /* new dip lo16 */
	emit_mov(a, 31, 0, 17, 16, 16); /* old dip hi16 */
	emit_mov(a, 31, 16, 4, 16, 16); /* new dip hi16 */
	emit_store_pkt(a, 4, 0, 1, 16, 4);
	emit_nop(a);
	emit_csum16_ip4(a, 30);
	emit_csum16_l4(a, 30);
	emit_csum16_ip4(a, 31);
	emit_csum16_l4(a, 31);

	emit_lbl(a, LBL_SKIP_DNAT);
	/* Store updated IPv4 header checksum BEFORE we clobber SPR30/31 */
	emit_nop(a);
	emit_store_pkt(a, 5, 0, 1, 10, 2);

	/* SPORT / DPORT mangle (bits 4..3) */
	emit_br_imm(a, LBL_V4_L4_CSUM_WB, 27, 3, 2, 0, false);
	emit_eram_read(a, 24, 1); /* SPR35 = new_ports */
	emit_br_imm(a, LBL_V4_SKIP_SPORT, 27, 4, 1, 0, false);
	emit_mov(a, 30, 0, 15, 16, 16);  /* old sport */
	emit_mov(a, 30, 16, 35, 16, 16); /* new sport */
	emit_nop(a);
	emit_store_pkt(a, 30, 2, 0, 0, 2);
	emit_csum16_l4(a, 30);

	emit_lbl(a, LBL_V4_SKIP_SPORT);
	emit_br_imm(a, LBL_V4_SKIP_DPORT, 27, 3, 1, 0, false);
	emit_mov(a, 31, 0, 15, 0, 16);  /* old dport */
	emit_mov(a, 31, 16, 35, 0, 16); /* new dport */
	emit_nop(a);
	emit_store_pkt(a, 31, 2, 0, 2, 2);
	emit_csum16_l4(a, 31);
	emit_lbl(a, LBL_V4_SKIP_DPORT);

	emit_lbl(a, LBL_V4_L4_CSUM_WB);
	emit_br_imm(a, LBL_V4_SKIP_L4_CSUM, 29, 16, 1, 1, false); /* udp_zero_csum */
	emit_br_imm(a, LBL_V6_L4_CSUM_WB, 10, 0, 8, IPPROTO_TCP, false);
	/* UDP non-zero: if SPR5[31:16] == 0, convert to 0xffff per RFC 768 */
	emit_br_imm(a, LBL_V6_L4_CSUM_WB, 5, 24, 8, 0, true);
	emit_br_imm(a, LBL_V6_L4_CSUM_WB, 5, 16, 8, 0, true);
	emit_imm(a, 5, 16, 0xffffU, 16);
	emit_jmp(a, LBL_V6_L4_CSUM_WB);

	emit_lbl(a, LBL_V4_SKIP_L4_CSUM);
	emit_jmp(a, LBL_V6_WRITE_L2);

	/* ----- IPv6 Rewrite ----- */
	emit_lbl(a, LBL_REWRITE_V6);
	emit_br_imm(a, LBL_V6_AFTER_HOPLIM, 27, 1, 1, 1, false); /* bridge: skip hop_limit-- */
	emit_load_pkt(a, 31, 0, 0x28U, 7, 1); /* hop_limit */
	emit_nop(a);
	emit_add_imm(a, true, 31, 0, 31, 0, 1, 8);
	emit_nop(a);
	emit_store_pkt(a, 31, 0, 1, 7, 1);
	emit_lbl(a, LBL_V6_AFTER_HOPLIM);
	emit_jmp(a, LBL_V6_WRITE_L2);

	/* IPv4 TCP/UDP L4 checksum writeback entry point */
	emit_lbl(a, LBL_V6_L4_CSUM_WB);
	{
		u32 rcsum[ZX_PPU_NUM_SPRS] = { 0 };

		rcsum[5] = ppu_bitmask(16, 16);
		rcsum[6] = ppu_bitmask(0, 8);
		rcsum[7] = ppu_bitmask(0, 10);
		ppu_emit(a, 0x0400002cU, 0x00000001U, rcsum, NULL); /* STORE_PKT SPR5[31:16] -> [SPR6[7:0] + SPR7[9:0]] */
	}

	/* ----- Dynamic In-Place Egress L2 Header Synthesis (Row +3 + eg_smac) ----- */
	emit_lbl(a, LBL_V6_WRITE_L2);
	/* sop_out = L3_base - eg_l2_len -> SPR9[7:0] */
	emit_zero32(a, 9);
	emit_add(a, true, 9, 0, 10, 8, 27, 8, 8);
	/* eg_pkt_len = eg_l2_len + l3_tot_len -> SPR29[15:0] (clear stale bit 16) */
	emit_zero32(a, 0);
	emit_zero32(a, 29);
	emit_mov(a, 0, 0, 27, 8, 8);
	emit_add(a, false, 29, 0, 0, 0, 11, 0, 16);

	emit_eram_read(a, 24, 3); /* SPR32=eg_dmac[0..3], SPR33=dmac[4..5]|tx_tci, SPR34=flags_or_sid|bss|mac_id */
	/* Preserve Wi-Fi/PPPoE metadata: SPR9[15:8]=wifi_bss, SPR9[31:16]=wifi_txp_flags/tx_pppoe_sid */
	emit_mov(a, 9, 8, 34, 8, 24);
	emit_mov(a, 6, 0, 9, 0, 8); /* ptr0 = sop_out */

	/* Write 12-byte Ethernet MAC header (eg_dmac + eg_smac) */
	emit_mov(a, 30, 16, 33, 16, 16); /* eg_dmac[4..5] */
	emit_mov(a, 30, 0, 12, 16, 16);  /* eg_smac[0..1] */
	emit_mov(a, 31, 16, 12, 0, 16);  /* eg_smac[2..3] */
	emit_mov(a, 31, 0, 13, 16, 16);  /* eg_smac[4..5] */
	emit_store_pkt(a, 32, 0, 0, 0, 4);
	emit_store_pkt(a, 30, 0, 0, 4, 4);
	emit_store_pkt(a, 31, 0, 0, 8, 4);
	emit_add_imm(a, false, 6, 0, 6, 0, 12U, 8);

	/* Optional 4-byte Chip_201 mini-OLT tag (0x0703 0x0000) */
	emit_br_imm(a, LBL_EG_NO_MINIOLT, 27, 0, 1, 0, false);
	emit_imm(a, 30, 16, 0x0703U, 16);
	emit_imm(a, 30, 0, 0x0000U, 16);
	emit_store_pkt(a, 30, 0, 0, 0, 4);
	emit_add_imm(a, false, 6, 0, 6, 0, 4U, 8);
	emit_lbl(a, LBL_EG_NO_MINIOLT);

	/* Optional 4-byte 802.1Q VLAN tag (0x8100 | tx_tci) */
	emit_br_imm(a, LBL_EG_NO_VLAN, 27, 2, 1, 0, false);
	emit_imm(a, 30, 16, 0x8100U, 16);
	emit_mov(a, 30, 0, 33, 0, 16);
	emit_store_pkt(a, 30, 0, 0, 0, 4);
	emit_add_imm(a, false, 6, 0, 6, 0, 4U, 8);
	emit_lbl(a, LBL_EG_NO_VLAN);

	/* Optional PPPoE Session header (10B) or plain EtherType (2B) */
	emit_br_imm(a, LBL_EG_TX_PPPOE, 27, 7, 1, 1, false);
	emit_imm(a, 30, 16, 0x0800U, 16);
	emit_br_imm(a, LBL_EG_STORE_ETYPE, 8, 10, 1, 0, false);
	emit_imm(a, 30, 16, 0x86ddU, 16);
	emit_lbl(a, LBL_EG_STORE_ETYPE);
	emit_store_pkt(a, 30, 2, 0, 0, 2);
	emit_jmp(a, LBL_EGRESS_SEL);

	emit_lbl(a, LBL_EG_TX_PPPOE);
	emit_imm(a, 30, 16, 0x8864U, 16);
	emit_imm(a, 30, 0, 0x1100U, 16);
	emit_store_pkt(a, 30, 0, 0, 0, 4);
	emit_mov(a, 31, 16, 9, 16, 16);           /* tx_pppoe_sid */
	emit_add_imm(a, false, 31, 0, 11, 0, 2U, 16); /* pppoe_plen = l3_tot_len + 2 */
	emit_store_pkt(a, 31, 0, 0, 4, 4);
	emit_imm(a, 30, 16, 0x0021U, 16);
	emit_br_imm(a, LBL_EG_STORE_PPPOE, 8, 10, 1, 0, false);
	emit_imm(a, 30, 16, 0x0057U, 16);
	emit_lbl(a, LBL_EG_STORE_PPPOE);
	emit_store_pkt(a, 30, 2, 0, 8, 2);

	/*
	 * ----- Egress WB Commit (PON vs LAN) & END_FWD -----
	 * Mirrors vendor mcode_mtk.bin real_pc 0x03a8..0x03cf:
	 *   LAN: WB 029b (outport/sop), 011b (qid), 041b (pkt_len), 049f (KEY[0x48..0x50])
	 *   PON: WB 041b (pkt_len), 011b (qid), 029b (outport/sop), 051f (KEY[0x50..0x58])
	 * KEY[0x48] (2nd BMU ptr / VLAN / OMCI type) is NOT rewritten on PON egress and
	 * KEY[0x40][15:0] / KEY[0x48][13:12] are never touched.
	 */
	emit_lbl(a, LBL_EGRESS_SEL);
	emit_load_key(a, 19, 0x68U, 4);
	emit_load_key(a, 4, 0x60U, 4);
	emit_load_key(a, 3, 0x28U, 4);
	emit_load_key(a, 2, 0x10U, 4);
	emit_load_key(a, 5, 0x40U, 4);
	emit_load_key(a, 31, 0x48U, 8); /* SPR30 = KEY[0x48], SPR31 = KEY[0x50] */
	emit_load_key(a, 1, 0x50U, 8);  /* SPR0 = KEY[0x50], SPR1 = KEY[0x58] */
	emit_nop(a);

	/* Set outport + sop_out in SPR3 (WB[0x029b]) and qid in SPR2 (WB[0x011b]) */
	emit_mov(a, 3, 2, 28, 0, 6);    /* outport */
	emit_mov(a, 3, 8, 9, 0, 8);     /* sop_out from SPR9[7:0] */
	emit_mov(a, 2, 7, 28, 7, 9);    /* eg_qid */

	emit_br_imm(a, LBL_EG_WIFI, 28, 0, 6,
		    zx_np_wifi_band_port(eth, 0), false);
	emit_br_imm(a, LBL_EG_WIFI, 28, 0, 6,
		    zx_np_wifi_band_port(eth, 1), false);
	emit_br_imm(a, LBL_EG_WIFI_IDM, 28, 5, 1, 1, false);
	emit_br_imm(a, LBL_EG_LAN, 28, 0, 6, 0U, true);

	/* PON Egress: zero-pad frames < 60B, then +4 for SMCT hardware FCS */
	emit_add_imm(a, true, 12, 0, 29, 0, 60U, 32);
	emit_br_imm(a, LBL_EG_PON_NO_PAD, 12, 31, 1, 0, false);
	emit_add(a, false, 6, 0, 10, 8, 11, 0, 8); /* ptr0 = L3_base + l3_tot_len */
	emit_zero32(a, 12);
	emit_nop(a);
	emit_store_pkt(a, 12, 0, 0, 0, 4);
	emit_store_pkt(a, 12, 0, 0, 4, 4);
	emit_store_pkt(a, 12, 0, 0, 8, 4);
	emit_store_pkt(a, 12, 0, 0, 12, 4);
	emit_store_pkt(a, 12, 0, 0, 16, 4);
	emit_imm(a, 29, 0, 60U, 16);

	emit_lbl(a, LBL_EG_PON_NO_PAD);
	emit_add_imm(a, false, 29, 0, 29, 0, 4U, 16); /* +4 hardware FCS */

	/* WB[0x041b] <= SPR5 (KEY[0x40][31:18] pkt_len = SPR29[13:0]) */
	emit_mov(a, 5, 18, 29, 0, 14);
	/* WB[0x051f] <= SPR0..1 (KEY[0x50][24]=0, [0]=0, KEY[0x58][15:0]=gem_id) */
	emit_imm(a, 0, 24, 0U, 1);
	emit_imm(a, 0, 0, 0U, 1);
	emit_mov(a, 1, 0, 28, 16, 16);

	emit_store_wb(a, 5, 0x041bU);
	emit_store_wb(a, 2, 0x011bU);
	emit_store_wb(a, 3, 0x029bU);
	emit_store_wb(a, 1, 0x051fU);
	emit_end_fwd(a);

	/* LAN Egress: SOPC mode 0 pads < 60B and adds 4B FCS automatically */
	emit_lbl(a, LBL_EG_LAN);
	emit_mov(a, 5, 18, 29, 0, 14);   /* pkt_len without FCS */
	/* KEY[0x48..0x50] BMU/VLAN meta exactly like vendor LAN egress */
	emit_mov(a, 30, 0, 19, 16, 12);  /* KEY[0x48][11:0]  <= KEY[0x68][27:16] */
	emit_mov(a, 30, 14, 4, 24, 2);   /* KEY[0x48][15:14] <= KEY[0x60][25:24] */
	emit_imm(a, 31, 24, 0U, 1);      /* KEY[0x50][24] = 0 */
	emit_imm(a, 31, 0, 0U, 1);       /* KEY[0x50][0] = np1_que_flag (0) */
	emit_mov(a, 31, 19, 19, 29, 3);  /* KEY[0x50][21:19] <= KEY[0x68][31:29] */
	emit_store_wb(a, 3, 0x029bU);
	emit_store_wb(a, 2, 0x011bU);
	emit_store_wb(a, 5, 0x041bU);
	emit_store_wb(a, 31, 0x049fU);
	emit_end_fwd(a);

	/*
	 * Wi-Fi WOE0/WOE1 Egress:
	 * ZX279133 (WOE v2, ports 49/50) uses 16-byte NP->WOE descriptor (mcode 0x1170..0x118c).
	 * ZX279132 (WOE v1, ports 49/50) uses full 92-byte NP->WOE descriptor (0x0ab7..0x0ad6).
	 */
	emit_lbl(a, LBL_EG_WIFI);
	/* Reconstruct wifi_txp_dw9 from SPR28[25:16] (wcid) & SPR9[15:8] (bss) BEFORE clobbering SPR28 */
	emit_zero32(a, 12);
	emit_mov(a, 12, 0, 29, 0, 16);  /* SPR12[15:0] = eg_pkt_len */
	emit_mov(a, 13, 0, 3, 0, 32);   /* SPR13 = saved WB[0x029b] */
	emit_zero32(a, 29);
	emit_imm(a, 29, 24, 0x01U, 8);
	emit_mov(a, 29, 8, 28, 16, 10); /* txp_wcid */
	emit_mov(a, 29, 0, 9, 8, 8);    /* wifi_bss */

	if (eth->is_zx279133) {
		emit_zero32(a, 26);
		emit_add_imm(a, false, 26, 0, 12, 0, 0x20U, 16); /* eg_pkt_len + 0x20 */

		emit_mov(a, 5, 18, 12, 0, 14);  /* KEY[0x40][31:18] <= eg_pkt_len */
		emit_imm(a, 0, 24, 0U, 1);      /* KEY[0x50][24] = 0 */
		emit_imm(a, 0, 0, 0U, 1);       /* KEY[0x50][0] = np1_que_flag (0 for WOE) */

		emit_store_wb(a, 12, 0x0619U);  /* KEY[0x60..0x61] = eg_pkt_len */
		emit_store_wb(a, 26, 0x0659U);  /* KEY[0x64..0x65] = eg_pkt_len + 0x20 */
		emit_store_wb(a, 12, 0x0699U);  /* KEY[0x68..0x69] = eg_pkt_len */
		emit_store_wb(a, 29, 0x06dbU);  /* KEY[0x6c..0x6f] = wifi_txp_dw9 */
		emit_store_wb(a, 2, 0x011bU);
		emit_store_wb(a, 13, 0x029bU);
		emit_store_wb(a, 5, 0x041bU);
		emit_store_wb(a, 0, 0x051bU);
		emit_end_fwd(a);
	} else {
		/* WB[0x061b] <= SPR25: min(eg_pkt_len, 0x48) for cut-through parse len */
		emit_zero32(a, 25);
		emit_mov(a, 25, 0, 12, 0, 16);
		emit_br_le_imm(a, LBL_EG_WIFI_LEN_OK, 12, 0, 16, 0x0048U);
		emit_imm(a, 25, 0, 0x0048U, 16);
		emit_lbl(a, LBL_EG_WIFI_LEN_OK);

		/* WB[0x069f] <= {SPR26, SPR27}: TXD DW0 (pkt_len+32) and DW1 (0x80000000) */
		emit_zero32(a, 26);
		emit_add_imm(a, false, 26, 0, 12, 0, 0x20U, 16);
		emit_imm(a, 27, 16, 0x8000U, 16);
		emit_imm(a, 27, 0, 0x0000U, 16);

		/* WB[0x079f] <= {SPR28, SPR29}: txp.len[0] | txp.flags and txp DW9 */
		emit_zero32(a, 28);
		emit_mov(a, 28, 0, 9, 16, 16);
		emit_mov(a, 28, 16, 12, 0, 16);

		emit_mov(a, 5, 18, 12, 0, 14);  /* KEY[0x40][31:18] <= eg_pkt_len (no +4 FCS) */
		emit_imm(a, 0, 24, 0U, 1);      /* KEY[0x50][24] = 0 */

		emit_store_wb(a, 25, 0x061bU);
		emit_store_wb(a, 27, 0x069fU);
		emit_store_wb(a, 29, 0x079fU);
		emit_store_wb(a, 2, 0x011bU);
		emit_store_wb(a, 13, 0x029bU);
		emit_store_wb(a, 5, 0x041bU);
		emit_store_wb(a, 0, 0x051bU);
		emit_end_fwd(a);
	}

	/*
	 * Wi-Fi IDM Zero-Copy CPU Trap Egress (ports 32..47 -> CPU port 15, qid 0x193):
	 * Zero-pads stripped PPPoE/VLAN frames < 60B to ETH_ZLEN (60B, no +4 FCS),
	 * clears is_omci (KEY[0x38][16]=0) and drop (KEY[0x50][24]=0), and encodes
	 * sport = 32 + slot in KEY[0x54][31:26] while preserving KEY[0x50][23:0]
	 * and KEY[0x54][25:0] so SMCT->IDM releases RAM-IN cells cleanly.
	 */
	emit_lbl(a, LBL_EG_WIFI_IDM);
	emit_add_imm(a, true, 12, 0, 29, 0, 60U, 32);
	emit_br_imm(a, LBL_EG_WIFI_IDM_NO_PAD, 12, 31, 1, 0, false);
	emit_add(a, false, 6, 0, 10, 8, 11, 0, 8); /* ptr0 = L3_base + l3_tot_len */
	emit_zero32(a, 12);
	emit_nop(a);
	emit_store_pkt(a, 12, 0, 0, 0, 4);
	emit_store_pkt(a, 12, 0, 0, 4, 4);
	emit_store_pkt(a, 12, 0, 0, 8, 4);
	emit_store_pkt(a, 12, 0, 0, 12, 4);
	emit_store_pkt(a, 12, 0, 0, 16, 4);
	emit_store_pkt(a, 12, 0, 0, 20, 4);
	emit_store_pkt(a, 12, 0, 0, 24, 4);
	emit_imm(a, 29, 0, 60U, 16);

	emit_lbl(a, LBL_EG_WIFI_IDM_NO_PAD);
	emit_load_key(a, 12, 0x38U, 4);
	emit_nop(a);
	emit_imm(a, 12, 16, 0U, 1);        /* KEY[0x38][16] (is_omci) = 0 */
	emit_imm(a, 3, 2, 15U, 6);         /* KEY[0x28][7:2] (outport) = 15 */
	emit_mov(a, 5, 18, 29, 0, 14);     /* KEY[0x40][31:18] (pkt_len) = eg_pkt_len */
	emit_imm(a, 0, 24, 0U, 1);         /* KEY[0x50][24] (drop) = 0; preserve [23:0] */
	emit_mov(a, 1, 26, 28, 0, 6);      /* KEY[0x54][31:26] (sport) = 32 + slot; preserve [25:0] */
	emit_store_wb(a, 12, 0x039bU);
	emit_store_wb(a, 5, 0x041bU);
	emit_store_wb(a, 2, 0x011bU);
	emit_store_wb(a, 3, 0x029bU);
	emit_store_wb(a, 1, 0x051fU);
	emit_end_fwd(a);

	return zx_np_asm_resolve(a);
}

/* ---------- Flow Table & ERAM Entry Management ---------- */

static u16 zx_np_fold_bucket(u32 h32, u8 ip_proto, u8 in_port, u32 bucket_bits)
{
	u16 mask = (u16)((1U << bucket_bits) - 1U);
	u16 h16 = (u16)((h32 & 0xffffU) + (h32 >> 16));
	u16 meta16 = (u16)(((u16)(in_port & 0x3fU) << 8) | ip_proto);

	h16 = (u16)(h16 + meta16);
	return (u16)(((h16 & mask) + (h16 >> bucket_bits) +
		      ((h16 >> 6) & mask)) & mask);
}

static u16 zx_np_compute_bucket_v4(__be32 sip, __be32 dip, __be16 sport,
				   __be16 dport, u8 ip_proto, u8 in_port,
				   u32 bucket_bits)
{
	u32 ports = ((u32)ntohs(sport) << 16) | ntohs(dport);
	u32 d = ntohl(dip);
	u32 h32 = ntohl(sip) + rol32(d, 7) + ports + rol32(ports, 11);

	return zx_np_fold_bucket(h32, ip_proto, in_port, bucket_bits);
}

static u16 zx_np_compute_bucket_v6(const struct in6_addr *sip,
				   const struct in6_addr *dip,
				   __be16 sport, __be16 dport, u8 ip_proto,
				   u8 in_port, u32 bucket_bits)
{
	u32 ports = ((u32)ntohs(sport) << 16) | ntohs(dport);
	u32 s32 = 0, d32 = 0, h32;
	int i;

	for (i = 0; i < 4; i++) {
		s32 += ntohl(sip->s6_addr32[i]);
		d32 += ntohl(dip->s6_addr32[i]);
	}
	h32 = s32 + rol32(d32, 7) + ports + rol32(ports, 11);
	return zx_np_fold_bucket(h32, ip_proto, in_port, bucket_bits);
}

static int zx_np_acquire_mac_pair_locked(struct zx279132_np_offload *offload,
					 const u8 match_dmac[ETH_ALEN],
					 const u8 eg_smac[ETH_ALEN],
					 u8 *mac_id_out)
{
	int free_id = -1;
	int i, ret;
	u32 w0, w1, w2, w3;

	for (i = 0; i < ZX_NP_MAC_PAIRS_MAX; i++) {
		if (offload->mac_pairs[i].refcnt > 0) {
			if (ether_addr_equal(offload->mac_pairs[i].match_dmac,
					     match_dmac) &&
			    ether_addr_equal(offload->mac_pairs[i].eg_smac,
					     eg_smac)) {
				offload->mac_pairs[i].refcnt++;
				*mac_id_out = (u8)i;
				return 0;
			}
		} else if (free_id < 0) {
			free_id = i;
		}
	}

	if (free_id < 0)
		return -ENOSPC;

	/* w0[31] stays 0 so reserved Way-7 slots on ZX279133 always read !valid */
	w0 = (u32)get_unaligned_be16(match_dmac + 0);
	w1 = get_unaligned_be32(match_dmac + 2);
	w2 = get_unaligned_be32(eg_smac + 0);
	w3 = ((u32)get_unaligned_be16(eg_smac + 4)) << 16;

	ret = zx_np_eram_write_row(offload,
				   zx_np_mac_pair_eram_row(offload, (u8)free_id),
				   w0, w1, w2, w3);
	if (ret)
		return ret;

	offload->mac_pairs[free_id].refcnt = 1U;
	ether_addr_copy(offload->mac_pairs[free_id].match_dmac, match_dmac);
	ether_addr_copy(offload->mac_pairs[free_id].eg_smac, eg_smac);
	*mac_id_out = (u8)free_id;
	return 0;
}

static void zx_np_release_mac_pair_locked(struct zx279132_np_offload *offload,
					  u8 mac_id)
{
	if (mac_id >= ZX_NP_MAC_PAIRS_MAX)
		return;
	if (!offload->mac_pairs[mac_id].refcnt)
		return;
	offload->mac_pairs[mac_id].refcnt--;
}

static struct zx_np_flow_entry *
zx_np_flow_lookup_locked(struct zx279132_np_offload *offload,
			 unsigned long cookie)
{
	struct zx_np_flow_entry *entry;

	hash_for_each_possible(offload->flow_ht, entry, hnode, cookie) {
		if (entry->cookie == cookie)
			return entry;
	}
	return NULL;
}

static void zx_np_sync_spa_locked(struct zx279132_np_offload *offload)
{
	bool want = offload->hw_ready && offload->enabled &&
		    offload->flows_active > 0;
	int ret;

	if (want == offload->spa_active)
		return;

	ret = zx279132_spa_set_offload_active(offload->eth, want);
	if (!ret)
		offload->spa_active = want;
	else
		dev_warn(offload->eth->dev,
			 "failed to switch SPA offload=%u: %d\n", want, ret);
}

static void zx_np_account_port_stats(struct zx279132_eth *eth,
				     const struct zx_np_flow_entry *entry,
				     u64 delta_pkts, u64 delta_bytes)
{
	int i;

	if (!eth || (!delta_pkts && !delta_bytes))
		return;

	for (i = 0; i < eth->nr_ports; i++) {
		struct zx279132_port *zp = eth->ports[i];

		if (!zp)
			continue;

		if (entry->in_port != 0 && zp->np_port == entry->in_port) {
			atomic64_add(delta_pkts, &zp->hw_rx_packets);
			atomic64_add(delta_bytes, &zp->hw_rx_bytes);
		}
		if (!entry->out_is_wifi && entry->out_port != 0 &&
		    zp->np_port == entry->out_port) {
			atomic64_add(delta_pkts, &zp->hw_tx_packets);
			atomic64_add(delta_bytes, &zp->hw_tx_bytes);
		}
	}
}

static void zx_np_flow_remove_locked(struct zx279132_np_offload *offload,
				     struct zx_np_flow_entry *entry)
{
	u32 row_base = zx_np_slot_eram_row(offload, entry->flow_id);
	u64 final_pkts = entry->total_packets;
	u64 final_bytes = entry->total_bytes;
	u64 pkts_now = 0, bytes_now = 0;
	u64 rem_pkts = 0, rem_bytes = 0;

	/* Clear Row +0 (valid=0) first, then collect final stats before zeroing STAT row */
	zx_np_eram_write_row(offload, row_base, 0, 0, 0, 0);
	if (!zx_np_read_flow_stats(offload, entry->flow_id, &pkts_now, &bytes_now)) {
		if (pkts_now > entry->last_packets)
			rem_pkts = pkts_now - entry->last_packets;
		if (bytes_now > entry->last_bytes)
			rem_bytes = bytes_now - entry->last_bytes;
		final_pkts += rem_pkts;
		final_bytes += rem_bytes;
	}
	zx_np_account_port_stats(offload->eth, entry, rem_pkts, rem_bytes);
	offload->retired_pkts_total += final_pkts;
	offload->retired_bytes_total += final_bytes;
	if (entry->in_port == 0 && entry->out_port != 0) {
		offload->retired_pkts_dn += final_pkts;
		offload->retired_bytes_dn += final_bytes;
	} else if (entry->out_port == 0 && entry->in_port != 0) {
		offload->retired_pkts_up += final_pkts;
		offload->retired_bytes_up += final_bytes;
	} else {
		offload->retired_pkts_lan += final_pkts;
		offload->retired_bytes_lan += final_bytes;
	}
	if (entry->in_port < ZX_MAX_NP_PORTS) {
		offload->retired_port_rx_pkts[entry->in_port] += final_pkts;
		offload->retired_port_rx_bytes[entry->in_port] += final_bytes;
	}
	if (entry->out_port < ZX_MAX_NP_PORTS) {
		offload->retired_port_tx_pkts[entry->out_port] += final_pkts;
		offload->retired_port_tx_bytes[entry->out_port] += final_bytes;
	}

	zx_np_eram_write_row(offload, ZX_NP_STAT_BASE_ROW + entry->flow_id,
			     0, 0, 0, 0);

	zx_np_release_mac_pair_locked(offload, entry->mac_pair_id);
	offload->slots[entry->flow_id] = NULL;
	clear_bit(entry->flow_id, offload->slot_used);
	hash_del(&entry->hnode);
	list_del(&entry->list);

	if (offload->flows_active)
		offload->flows_active--;
	offload->flows_deleted++;

	zx_np_sync_spa_locked(offload);
	kfree(entry);
}

static bool zx_np_bucket_has_free_way(const struct zx279132_np_offload *offload,
				      u16 bucket)
{
	int way;

	for (way = 0; way < ZX_NP_FLOW_WAYS; way++) {
		if (!test_bit((u16)((bucket << 3) | way), offload->slot_used))
			return true;
	}
	return false;
}

static bool zx_np_challenger_qualified(const struct flow_offload_tuple *tuple,
				       u8 ip_proto)
{
#if IS_ENABLED(CONFIG_NF_CONNTRACK)
	const struct flow_offload_tuple_rhash *th;
	const struct flow_offload *nf_flow;
	const struct nf_conn *ct;
	const struct nf_conn_acct *acct;
	s64 p0, p1, b0, b1;
	u64 pkts, bytes;
	u8 dir;

	if (!tuple)
		return true;
	dir = tuple->dir;
	if (dir >= FLOW_OFFLOAD_DIR_MAX)
		return true;

	th = container_of(tuple, struct flow_offload_tuple_rhash, tuple);
	nf_flow = container_of(th, struct flow_offload, tuplehash[dir]);
	ct = READ_ONCE(nf_flow->ct);
	if (!ct)
		return true;

	acct = nf_conn_acct_find(ct);
	if (!acct)
		return true;

	p0 = atomic64_read(&acct->counter[IP_CT_DIR_ORIGINAL].packets);
	p1 = atomic64_read(&acct->counter[IP_CT_DIR_REPLY].packets);
	b0 = atomic64_read(&acct->counter[IP_CT_DIR_ORIGINAL].bytes);
	b1 = atomic64_read(&acct->counter[IP_CT_DIR_REPLY].bytes);
	pkts = (u64)max_t(s64, 0, p0) + (u64)max_t(s64, 0, p1);
	bytes = (u64)max_t(s64, 0, b0) + (u64)max_t(s64, 0, b1);

	if (ip_proto == IPPROTO_TCP)
		return pkts >= ZX_NP_EVICT_CHAL_TCP_PKTS;

	if (ip_proto == IPPROTO_UDP)
		return pkts >= ZX_NP_EVICT_CHAL_UDP_PKTS &&
		       bytes >= ZX_NP_EVICT_CHAL_UDP_BYTES;
#endif
	return true;
}

static int zx_np_evict_victim_locked(struct zx279132_np_offload *offload,
				     u16 bucket)
{
	unsigned long now = jiffies;
	int way;
	int idle_way = -1;
	unsigned long idle_best = 0;
	int mice_way = -1;
	u64 mice_best_bps = U64_MAX;
	u64 mice_best_pkts = U64_MAX;

	for (way = 0; way < ZX_NP_FLOW_WAYS; way++) {
		u16 cand = (u16)((bucket << 3) | way);
		struct zx_np_flow_entry *e = offload->slots[cand];
		u64 pkts_now = 0, bytes_now = 0;
		unsigned long age, idle;
		u64 age_ms, bps;

		if (!e)
			continue;

		age = now - e->added_jiffies;
		if (age < ZX_NP_EVICT_MIN_AGE)
			continue;

		if (!zx_np_read_flow_stats(offload, e->flow_id,
					   &pkts_now, &bytes_now)) {
			if (pkts_now != e->probe_packets ||
			    bytes_now != e->probe_bytes) {
				e->probe_packets = pkts_now;
				e->probe_bytes = bytes_now;
				e->active_jiffies = now;
			}
		}

		idle = now - e->active_jiffies;
		if (idle >= ZX_NP_EVICT_IDLE_AGE) {
			if (idle_way < 0 || idle > idle_best) {
				idle_way = way;
				idle_best = idle;
			}
			continue;
		}

		if (age >= ZX_NP_EVICT_MICE_AGE) {
			age_ms = jiffies_to_msecs(age);
			if (!age_ms)
				age_ms = 1;
			bps = div64_u64(e->probe_bytes * 1000ULL, age_ms);
			if (e->probe_packets <= ZX_NP_EVICT_MICE_MAX_PKTS ||
			    bps < ZX_NP_EVICT_MICE_MAX_BPS) {
				if (mice_way < 0 || bps < mice_best_bps ||
				    (bps == mice_best_bps &&
				     e->probe_packets < mice_best_pkts)) {
					mice_way = way;
					mice_best_bps = bps;
					mice_best_pkts = e->probe_packets;
				}
			}
		}
	}

	if (idle_way >= 0) {
		struct zx_np_flow_entry *v =
			offload->slots[(bucket << 3) | idle_way];

		zx_np_flow_remove_locked(offload, v);
		offload->flows_evicted++;
		return idle_way;
	}
	if (mice_way >= 0) {
		struct zx_np_flow_entry *v =
			offload->slots[(bucket << 3) | mice_way];

		zx_np_flow_remove_locked(offload, v);
		offload->flows_evicted++;
		return mice_way;
	}
	return -1;
}

static void zx_np_flush_all_locked(struct zx279132_np_offload *offload)
{
	struct zx_np_flow_entry *entry, *tmp;

	list_for_each_entry_safe(entry, tmp, &offload->flow_list, list)
		zx_np_flow_remove_locked(offload, entry);
}

static int zx_np_map_port(struct zx279132_eth *eth, const struct net_device *dev,
			  u8 *port_out, bool *is_pon, u16 *miniolt_tpid_out)
{
	const struct zx279132_pon_np_ops *ops;
	int i;

	if (!dev)
		return -ENODEV;

	for (i = 0; i < eth->nr_ports; i++) {
		if (eth->ports[i] && eth->ports[i]->ndev == dev) {
			u16 tpid = eth->ports[i]->miniolt_tpid;

			if (tpid && tpid != 0x0703U)
				return -EOPNOTSUPP;
			*port_out = eth->ports[i]->np_port;
			if (is_pon)
				*is_pon = false;
			if (miniolt_tpid_out)
				*miniolt_tpid_out = tpid;
			return 0;
		}
	}

	rcu_read_lock();
	ops = rcu_dereference(eth->pon_ops);
	if (ops && ops->is_pon_netdev &&
	    ops->is_pon_netdev(READ_ONCE(eth->pon_priv), dev)) {
		rcu_read_unlock();
		*port_out = 0;
		if (is_pon)
			*is_pon = true;
		if (miniolt_tpid_out)
			*miniolt_tpid_out = 0;
		return 0;
	}
	rcu_read_unlock();

	return -EOPNOTSUPP;
}

static bool zx_np_is_wifi_netdev(const struct net_device *dev, u8 *band)
{
	struct wireless_dev *wdev;
	struct wiphy *wiphy;
	u8 b = 0;

	if (!dev || !dev->ieee80211_ptr || !dev->ieee80211_ptr->wiphy)
		return false;

	wdev = dev->ieee80211_ptr;
	wiphy = wdev->wiphy;
	if (wdev->links[0].ap.chandef.chan) {
		if (wdev->links[0].ap.chandef.chan->band != NL80211_BAND_2GHZ)
			b = 1;
	} else if (wdev->u.ap.preset_chandef.chan) {
		if (wdev->u.ap.preset_chandef.chan->band != NL80211_BAND_2GHZ)
			b = 1;
	} else if (wdev->u.mesh.chandef.chan) {
		if (wdev->u.mesh.chandef.chan->band != NL80211_BAND_2GHZ)
			b = 1;
	} else if (!wiphy->bands[NL80211_BAND_2GHZ] &&
		   (wiphy->bands[NL80211_BAND_5GHZ] ||
		    wiphy->bands[NL80211_BAND_6GHZ])) {
		b = 1;
	}
	if (band)
		*band = b;
	return true;
}

static int zx_np_acquire_wifi_slot_locked(struct zx279132_np_offload *offload,
					  struct net_device *dev, u8 *slot_out)
{
	u8 band = 0;
	u32 s;

	if (!zx_np_is_wifi_netdev(dev, &band))
		return -EOPNOTSUPP;

	for (s = 0; s < ZX_WIFI_MAX_SLOTS; s++) {
		if (offload->wifi_slots[s].used &&
		    offload->wifi_slots[s].ifindex == dev->ifindex) {
			if (offload->wifi_slots[s].band != band ||
			    strcmp(offload->wifi_slots[s].name, dev->name)) {
				offload->wifi_slots[s].band = band;
				strscpy(offload->wifi_slots[s].name, dev->name,
					IFNAMSIZ);
				zx279132_eth_set_wifi_dev(offload->eth, (u8)s,
							  dev, band);
			}
			*slot_out = (u8)s;
			return 0;
		}
	}

	for (s = 0; s < ZX_WIFI_MAX_SLOTS; s++) {
		if (!offload->wifi_slots[s].used) {
			offload->wifi_slots[s].used = true;
			offload->wifi_slots[s].ifindex = dev->ifindex;
			offload->wifi_slots[s].band = band;
			strscpy(offload->wifi_slots[s].name, dev->name,
				IFNAMSIZ);
			zx279132_eth_set_wifi_dev(offload->eth, (u8)s, dev,
						  band);
			*slot_out = (u8)s;
			return 0;
		}
	}

	return -ENOSPC;
}

static int zx_np_map_wifi_egress(const struct zx279132_np_offload *offload,
				 const struct net_device *outdev,
				 const u8 *dmac, u8 *port_out,
				 u16 *eg_qid_out, u32 *wifi_txd1_out,
				 u32 *wifi_txp_flags_out,
				 u32 *wifi_txp_dw9_out)
{
	struct net_device_path_stack stack;
	struct net_device_path_ctx path_ctx = {
		.dev = (struct net_device *)outdev,
	};
	const struct net_device_path *path;
	u16 raw_wcid, txp_wcid;
	bool is_4addr;
	u8 band_idx;
	int err;

	if (!outdev || !zx279132_woe_available())
		return -EOPNOTSUPP;

	ether_addr_copy(path_ctx.daddr, dmac);
	rcu_read_lock();
	err = dev_fill_forward_path(&path_ctx, &stack);
	rcu_read_unlock();
	if (err || stack.num_paths <= 0)
		return -EOPNOTSUPP;

	path = &stack.path[stack.num_paths - 1];
	if (path->type != DEV_PATH_MTK_WDMA)
		return -EOPNOTSUPP;

	band_idx = path->mtk_wdma.queue;
	if (band_idx >= ZX279132_WOE_NUM_ENGINES)
		return -EOPNOTSUPP;

	raw_wcid = path->mtk_wdma.wcid & 0x03ffU;
	is_4addr = !!(path->mtk_wdma.wcid & BIT(15));
	txp_wcid = (is_4addr || offload->woe_wcid_mode) ? raw_wcid : 0x03ffU;

	*port_out = zx_np_wifi_band_port(offload->eth, band_idx);
	*eg_qid_out = zx_np_wifi_band_qid(offload->eth, band_idx);
	*wifi_txd1_out = 0x80000000U;
	*wifi_txp_flags_out = offload->woe_txp_flags & 0xffffU;
	*wifi_txp_dw9_out = (0x01U << 24) |
			    ((u32)txp_wcid << 8) |
			    ((u32)path->mtk_wdma.bss & 0xffU);
	return 0;
}

static bool zx_np_ipv6_full_mask(const struct in6_addr *a)
{
	return (a->s6_addr32[0] & a->s6_addr32[1] &
		a->s6_addr32[2] & a->s6_addr32[3]) == htonl(0xffffffffU);
}

static void zx_np_resolve_rx_dmac(const struct net_device *indev, bool rx_vlan,
				  u16 rx_vid, u8 mac_out[ETH_ALEN])
{
	struct net_device *target = (struct net_device *)indev;
	struct net_device *vdev, *master;

	eth_zero_addr(mac_out);
	if (!indev)
		return;

	rcu_read_lock();
	if (rx_vlan) {
		vdev = __vlan_find_dev_deep_rcu((struct net_device *)indev,
						htons(ETH_P_8021Q), rx_vid);
		if (vdev)
			target = vdev;
	}
	if (netif_is_bridge_port(target)) {
		master = netdev_master_upper_dev_get_rcu(target);
		if (master) {
			ether_addr_copy(mac_out, master->dev_addr);
			rcu_read_unlock();
			return;
		}
	}
	ether_addr_copy(mac_out, target->dev_addr);
	rcu_read_unlock();
}

static int zx_np_flow_replace(struct zx279132_np_offload *offload,
			      struct zx_np_block_ctx *ctx,
			      struct flow_cls_offload *cls_flow)
{
	struct zx279132_eth *eth = offload->eth;
	struct flow_rule *rule = flow_cls_offload_flow_rule(cls_flow);
	struct netlink_ext_ack *extack = cls_flow->common.extack;
	const struct flow_offload_tuple *tuple;
	struct net_device *indev = NULL, *outdev = NULL;
	struct flow_match_basic basic;
	struct flow_match_ports ports;
	struct flow_match_ipv4_addrs v4;
	struct flow_match_ipv6_addrs v6;
	struct flow_match_eth_addrs eth_m;
	struct flow_action_entry *act;
	const struct zx279132_pon_np_ops *pon_ops;
	struct zx_np_flow_entry *entry = NULL;

	u8 eth_buf[16] = { 0 };
	u8 ip4_buf[20] = { 0 };
	u8 l4_buf[8] = { 0 };
	u8 match_dmac[ETH_ALEN] = { 0 };
	u8 mac_pair_id = 0;
	bool mac_acquired = false;
	u16 in_miniolt_tpid = 0, out_miniolt_tpid = 0;
	bool has_eth_match = false;
	bool has_dmac_mangle = false, has_smac_mangle = false;
	bool is_ipv6 = false;
	bool rx_vlan = false, tx_vlan = false;
	u16 rx_vid = 0, tx_vid = 0;
	u8 tx_pcp = 0;
	u32 act_prio = 0;
	bool rx_pppoe = false, tx_pppoe = false;
	u16 rx_pppoe_sid = 0, tx_pppoe_sid = 0;
	u8 in_port = 0, out_port = 0;
	bool in_is_pon = false, out_is_pon = false, out_is_wifi = false;
	bool out_is_wifi_idm = false;
	u8 tcont_idx = 0;
	u16 gem_id = 0, eg_qid = 0;
	u32 wifi_txd1 = 0, wifi_txp_flags = 0, wifi_txp_dw9 = 0;
	bool snat_en = false, dnat_en = false;
	bool sport_en = false, dport_en = false;
	u32 orig_sip4 = 0, orig_dip4 = 0, new_sip4 = 0, new_dip4 = 0;
	u16 orig_sport = 0, orig_dport = 0, new_sport = 0, new_dport = 0;
	u8 in_l2_len, eg_l2_len = 0;
	u16 bucket;
	u32 dev_mtu, tuple_mtu, l3_mtu, flow_mtu;
	u32 row0[4], row1[4], row2[4], row3[4];
	int i, way, free_way = -1, ret;
	u16 flow_id;

	if (!READ_ONCE(offload->hw_ready) || !READ_ONCE(offload->enabled))
		return -EOPNOTSUPP;

	mutex_lock(&offload->lock);
	if (zx_np_flow_lookup_locked(offload, cls_flow->cookie)) {
		mutex_unlock(&offload->lock);
		return 0;
	}
	mutex_unlock(&offload->lock);

	if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_BASIC) ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS))
		return -EOPNOTSUPP;

	if (flow_rule_match_has_control_flags(rule, extack))
		return -EOPNOTSUPP;

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ENC_KEYID) ||
	    flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ENC_IPV4_ADDRS) ||
	    flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ENC_IPV6_ADDRS) ||
	    flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ENC_PORTS))
		return -EOPNOTSUPP;

	flow_rule_match_basic(rule, &basic);
	if (basic.mask->n_proto != htons(0xffff) ||
	    basic.mask->ip_proto != 0xffU)
		return -EOPNOTSUPP;

	if (basic.key->ip_proto != IPPROTO_TCP &&
	    basic.key->ip_proto != IPPROTO_UDP)
		return -EOPNOTSUPP;

	if (basic.key->n_proto == htons(ETH_P_IP)) {
		if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV4_ADDRS))
			return -EOPNOTSUPP;
		flow_rule_match_ipv4_addrs(rule, &v4);
		if (v4.mask->src != htonl(0xffffffffU) ||
		    v4.mask->dst != htonl(0xffffffffU))
			return -EOPNOTSUPP;
		memcpy(ip4_buf + 12, &v4.key->src, 4);
		memcpy(ip4_buf + 16, &v4.key->dst, 4);
		orig_sip4 = ntohl(v4.key->src);
		orig_dip4 = ntohl(v4.key->dst);
		new_sip4 = orig_sip4;
		new_dip4 = orig_dip4;
	} else if (basic.key->n_proto == htons(ETH_P_IPV6)) {
		if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV6_ADDRS))
			return -EOPNOTSUPP;
		flow_rule_match_ipv6_addrs(rule, &v6);
		if (!zx_np_ipv6_full_mask(&v6.mask->src) ||
		    !zx_np_ipv6_full_mask(&v6.mask->dst))
			return -EOPNOTSUPP;
		is_ipv6 = true;
	} else {
		return -EOPNOTSUPP;
	}

	flow_rule_match_ports(rule, &ports);
	if (ports.mask->src != htons(0xffff) ||
	    ports.mask->dst != htons(0xffff))
		return -EOPNOTSUPP;
	memcpy(l4_buf + 0, &ports.key->src, 2);
	memcpy(l4_buf + 2, &ports.key->dst, 2);
	orig_sport = ntohs(ports.key->src);
	orig_dport = ntohs(ports.key->dst);

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ETH_ADDRS)) {
		flow_rule_match_eth_addrs(rule, &eth_m);
		if (!is_zero_ether_addr(eth_m.mask->dst)) {
			has_eth_match = true;
			ether_addr_copy(match_dmac, eth_m.key->dst);
		}
	}

	tuple = (const struct flow_offload_tuple *)cls_flow->cookie;
	if (!tuple)
		return -EOPNOTSUPP;

	indev = dev_get_by_index(&init_net, tuple->iifidx);
	if (!indev)
		return -EOPNOTSUPP;

	ret = zx_np_map_port(eth, indev, &in_port, &in_is_pon, &in_miniolt_tpid);
	if (ret)
		goto out_put_in;

	bucket = is_ipv6 ?
		 zx_np_compute_bucket_v6(&v6.key->src, &v6.key->dst,
					 ports.key->src, ports.key->dst,
					 basic.key->ip_proto, in_port,
					 offload->bucket_bits) :
		 zx_np_compute_bucket_v4(v4.key->src, v4.key->dst,
					 ports.key->src, ports.key->dst,
					 basic.key->ip_proto, in_port,
					 offload->bucket_bits);

	if (!zx_np_bucket_has_free_way(offload, bucket) &&
	    (time_before(jiffies,
			 READ_ONCE(offload->bucket_evict_jiffies[bucket]) +
			 ZX_NP_EVICT_BUCKET_COOLDOWN) ||
	     !zx_np_challenger_qualified(tuple, basic.key->ip_proto))) {
		mutex_lock(&offload->lock);
		if (!zx_np_bucket_has_free_way(offload, bucket) &&
		    (time_before(jiffies,
				 offload->bucket_evict_jiffies[bucket] +
				 ZX_NP_EVICT_BUCKET_COOLDOWN) ||
		     !zx_np_challenger_qualified(tuple, basic.key->ip_proto))) {
			offload->hash_full++;
			offload->flows_failed++;
			mutex_unlock(&offload->lock);
			ret = -ENOSPC;
			goto out_put_in;
		}
		mutex_unlock(&offload->lock);
	}

	for (i = 0; i < tuple->encap_num; i++) {
		if (tuple->encap[i].proto == htons(ETH_P_PPP_SES)) {
			if (rx_pppoe) {
				ret = -EOPNOTSUPP;
				goto out_put_in;
			}
			rx_pppoe = true;
			rx_pppoe_sid = tuple->encap[i].id;
		} else if (tuple->encap[i].proto == htons(ETH_P_8021Q)) {
			if (tuple->in_vlan_ingress & BIT(i))
				continue;
			if (rx_vlan) {
				ret = -EOPNOTSUPP;
				goto out_put_in;
			}
			rx_vlan = true;
			rx_vid = tuple->encap[i].id & VLAN_VID_MASK;
		} else {
			ret = -EOPNOTSUPP;
			goto out_put_in;
		}
	}

	tx_vlan = rx_vlan;
	tx_vid = rx_vid;

	flow_action_for_each(i, act, &rule->action) {
		switch (act->id) {
		case FLOW_ACTION_MANGLE: {
			u32 off = act->mangle.offset;
			u32 *p;

			switch (act->mangle.htype) {
			case FLOW_ACT_MANGLE_HDR_TYPE_ETH:
				if (off > 12 || (off & 3U)) {
					ret = -EOPNOTSUPP;
					goto out_put_in;
				}
				p = (u32 *)(eth_buf + off);
				*p = (*p & act->mangle.mask) |
				     (act->mangle.val & ~act->mangle.mask);
				if (off < 6)
					has_dmac_mangle = true;
				if (off >= 4)
					has_smac_mangle = true;
				break;
			case FLOW_ACT_MANGLE_HDR_TYPE_IP4:
				if (is_ipv6 || (off != 12 && off != 16)) {
					ret = -EOPNOTSUPP;
					goto out_put_in;
				}
				p = (u32 *)(ip4_buf + off);
				*p = (*p & act->mangle.mask) |
				     (act->mangle.val & ~act->mangle.mask);
				if (off == 12)
					snat_en = true;
				else
					dnat_en = true;
				break;
			case FLOW_ACT_MANGLE_HDR_TYPE_TCP:
			case FLOW_ACT_MANGLE_HDR_TYPE_UDP:
				if (off != 0) {
					ret = -EOPNOTSUPP;
					goto out_put_in;
				}
				p = (u32 *)(l4_buf + 0);
				*p = (*p & act->mangle.mask) |
				     (act->mangle.val & ~act->mangle.mask);
				if ((act->mangle.mask &
				     (__force u32)htonl(0xffff0000U)) !=
				    (__force u32)htonl(0xffff0000U))
					sport_en = true;
				if ((act->mangle.mask &
				     (__force u32)htonl(0x0000ffffU)) !=
				    (__force u32)htonl(0x0000ffffU))
					dport_en = true;
				break;
			case FLOW_ACT_MANGLE_HDR_TYPE_IP6:
			default:
				ret = -EOPNOTSUPP;
				goto out_put_in;
			}
			break;
		}
		case FLOW_ACTION_VLAN_POP:
			if (!tx_vlan) {
				ret = -EOPNOTSUPP;
				goto out_put_in;
			}
			tx_vlan = false;
			tx_vid = 0;
			tx_pcp = 0;
			break;
		case FLOW_ACTION_VLAN_PUSH:
			if (tx_vlan || act->vlan.proto != htons(ETH_P_8021Q)) {
				ret = -EOPNOTSUPP;
				goto out_put_in;
			}
			tx_vlan = true;
			tx_vid = act->vlan.vid & VLAN_VID_MASK;
			tx_pcp = act->vlan.prio & 0x7U;
			break;
		case FLOW_ACTION_PPPOE_PUSH:
			if (rx_pppoe || tx_pppoe) {
				ret = -EOPNOTSUPP;
				goto out_put_in;
			}
			tx_pppoe = true;
			tx_pppoe_sid = act->pppoe.sid;
			break;
		case FLOW_ACTION_PRIORITY:
			act_prio = act->priority;
			break;
		case FLOW_ACTION_REDIRECT:
			outdev = act->dev;
			break;
		case FLOW_ACTION_CSUM:
			break;
		default:
			ret = -EOPNOTSUPP;
			goto out_put_in;
		}
	}

	if (!outdev || !has_dmac_mangle || !has_smac_mangle ||
	    is_zero_ether_addr(eth_buf + 0) ||
	    is_zero_ether_addr(eth_buf + 6)) {
		ret = -EOPNOTSUPP;
		goto out_put_in;
	}

	ret = zx_np_map_port(eth, outdev, &out_port, &out_is_pon,
			     &out_miniolt_tpid);
	if (ret) {
		if (!zx279132_woe_available()) {
			if (tx_vlan || tx_pppoe ||
			    !zx_np_is_wifi_netdev(outdev, NULL)) {
				ret = -EOPNOTSUPP;
				goto out_put_in;
			}
			out_is_wifi = true;
			out_is_wifi_idm = true;
		} else {
			ret = zx_np_map_wifi_egress(offload, outdev, eth_buf + 0,
						    &out_port, &eg_qid,
						    &wifi_txd1,
						    &wifi_txp_flags,
						    &wifi_txp_dw9);
			if (ret)
				goto out_put_in;
			out_is_wifi = true;
		}
	}

	if (!is_ipv6) {
		new_sip4 = ntohl(*(__be32 *)(ip4_buf + 12));
		new_dip4 = ntohl(*(__be32 *)(ip4_buf + 16));
		if (new_sip4 == orig_sip4)
			snat_en = false;
		if (new_dip4 == orig_dip4)
			dnat_en = false;
	}
	new_sport = ntohs(*(__be16 *)(l4_buf + 0));
	new_dport = ntohs(*(__be16 *)(l4_buf + 2));
	if (new_sport == orig_sport)
		sport_en = false;
	if (new_dport == orig_dport)
		dport_en = false;

	if (is_ipv6 && (sport_en || dport_en)) {
		ret = -EOPNOTSUPP;
		goto out_put_in;
	}
	if (out_is_wifi && tx_pppoe) {
		ret = -EOPNOTSUPP;
		goto out_put_in;
	}

	if (ctx->is_bridge) {
		if (snat_en || dnat_en || sport_en || dport_en ||
		    rx_pppoe || tx_pppoe) {
			ret = -EOPNOTSUPP;
			goto out_put_in;
		}
		if (!has_eth_match)
			ether_addr_copy(match_dmac, eth_buf + 0);
	} else if (!has_eth_match) {
		zx_np_resolve_rx_dmac(indev, rx_vlan, rx_vid, match_dmac);
	}
	if (is_zero_ether_addr(match_dmac)) {
		ret = -EOPNOTSUPP;
		goto out_put_in;
	}

	if (out_is_pon) {
		bool ok = false;
		u8 q = tx_vlan ? tx_pcp : (act_prio & 0x7U);

		rcu_read_lock();
		pon_ops = rcu_dereference(eth->pon_ops);
		if (pon_ops && pon_ops->lookup_offload_bearer)
			ok = pon_ops->lookup_offload_bearer(READ_ONCE(eth->pon_priv),
							    tx_vlan ? tx_vid : 0xffffU,
							    q, &tcont_idx,
							    &gem_id);
		rcu_read_unlock();
		if (!ok) {
			ret = -EOPNOTSUPP;
			goto out_put_in;
		}
		eg_qid = (((u16)tcont_idx & 0x3fU) << 3) | (q & 0x7U);
	} else if (!out_is_wifi) {
		gem_id = 0;
		eg_qid = (u16)(act_prio & 0x7U);
	}

	in_l2_len = ETH_HLEN + (in_miniolt_tpid ? 4U : 0U) +
		    (rx_vlan ? VLAN_HLEN : 0) +
		    (rx_pppoe ? PPPOE_SES_HLEN : 0);

	eg_l2_len = ETH_HLEN + (out_miniolt_tpid ? 4U : 0U) +
		    (tx_vlan ? VLAN_HLEN : 0) +
		    (tx_pppoe ? PPPOE_SES_HLEN : 0);

	dev_mtu = READ_ONCE(outdev->mtu);
	l3_mtu = (tx_pppoe && dev_mtu > 8U) ? (dev_mtu - 8U) : dev_mtu;
	tuple_mtu = tuple->mtu ? (u32)tuple->mtu : ZX_NP_FLOW_L3_MTU_MAX;
	flow_mtu = clamp_t(u32, min(l3_mtu, tuple_mtu), 576U,
			   ZX_NP_FLOW_L3_MTU_MAX);

	entry = kzalloc(sizeof(*entry), GFP_KERNEL);
	if (!entry) {
		ret = -ENOMEM;
		goto out_put_in;
	}

	mutex_lock(&offload->lock);

	if (!offload->hw_ready || !offload->enabled) {
		ret = -EOPNOTSUPP;
		goto out_unlock;
	}

	if (zx_np_flow_lookup_locked(offload, cls_flow->cookie)) {
		mutex_unlock(&offload->lock);
		kfree(entry);
		ret = 0;
		goto out_put_in;
	}

	for (way = 0; way < ZX_NP_FLOW_WAYS; way++) {
		u16 cand = (u16)((bucket << 3) | way);

		if (!test_bit(cand, offload->slot_used)) {
			free_way = way;
			break;
		}
	}
	if (free_way < 0 &&
	    !time_before(jiffies,
			 offload->bucket_evict_jiffies[bucket] +
			 ZX_NP_EVICT_BUCKET_COOLDOWN) &&
	    zx_np_challenger_qualified(tuple, basic.key->ip_proto)) {
		WRITE_ONCE(offload->bucket_evict_jiffies[bucket], jiffies);
		free_way = zx_np_evict_victim_locked(offload, bucket);
	}
	if (free_way < 0) {
		offload->hash_full++;
		ret = -ENOSPC;
		goto out_unlock;
	}

	flow_id = (u16)((bucket << 3) | free_way);

	ret = zx_np_acquire_mac_pair_locked(offload, match_dmac, eth_buf + 6,
					    &mac_pair_id);
	if (ret)
		goto out_unlock;
	mac_acquired = true;

	if (out_is_wifi_idm) {
		u8 wifi_slot = 0;

		ret = zx_np_acquire_wifi_slot_locked(offload, outdev,
						     &wifi_slot);
		if (ret)
			goto out_unlock;
		out_port = ZX_WIFI_SPORT_BASE + wifi_slot;
		eg_qid = ZX_WIFI_IDM_QID;
		gem_id = 0;
	}

	row0[0] = BIT(31) |
		  (is_ipv6 ? BIT(30) : 0U) |
		  (rx_vlan ? BIT(29) : 0U) |
		  (rx_pppoe ? BIT(28) : 0U) |
		  ((u32)basic.key->ip_proto << 16) |
		  ((u32)in_l2_len << 8) |
		  (in_port & 0x3fU);
	row0[1] = ((u32)(rx_vlan ? rx_vid : 0U) << 16) |
		  (u32)(rx_pppoe ? rx_pppoe_sid : 0U);
	row0[2] = ((u32)flow_mtu << 16) |
		  ((u32)eg_l2_len << 8) |
		  (tx_pppoe ? ZX_FLOW_F_TX_PPPOE : 0U) |
		  (snat_en ? ZX_FLOW_F_SNAT : 0U) |
		  (dnat_en ? ZX_FLOW_F_DNAT : 0U) |
		  (sport_en ? ZX_FLOW_F_SPORT_MANGLE : 0U) |
		  (dport_en ? ZX_FLOW_F_DPORT_MANGLE : 0U) |
		  (tx_vlan ? ZX_FLOW_F_TX_VLAN : 0U) |
		  (ctx->is_bridge ? ZX_FLOW_F_BRIDGE : 0U) |
		  (out_miniolt_tpid ? ZX_FLOW_F_TX_MINIOLT : 0U);
	row0[3] = ((u32)(out_is_wifi ? ((wifi_txp_dw9 >> 8) & 0x3ffU) : gem_id) << 16) |
		  (((u32)eg_qid & 0x1ffU) << 7) |
		  (out_port & 0x3fU);

	if (!is_ipv6) {
		row1[0] = orig_sip4;
		row1[1] = orig_dip4;
		row1[2] = ((u32)orig_sport << 16) | orig_dport;
		row1[3] = ((u32)new_sport << 16) | new_dport;

		row2[0] = new_sip4;
		row2[1] = new_dip4;
		row2[2] = 0;
		row2[3] = 0;

		row3[3] = 0;
	} else {
		for (i = 0; i < 4; i++) {
			row1[i] = ntohl(v6.key->src.s6_addr32[i]);
			row2[i] = ntohl(v6.key->dst.s6_addr32[i]);
		}
		row3[3] = ((u32)orig_sport << 16) | orig_dport;
	}

	row3[0] = get_unaligned_be32(eth_buf + 0); /* eg_dmac[0..3] */
	row3[1] = ((u32)get_unaligned_be16(eth_buf + 4) << 16) |
		  (tx_vlan ? (((u32)(tx_pcp & 0x7U) << 13) |
			      (tx_vid & VLAN_VID_MASK)) : 0U);
	row3[2] = ((u32)(out_is_wifi ? (wifi_txp_flags & 0xffffU) :
			 (tx_pppoe ? tx_pppoe_sid : 0U)) << 16) |
		  ((u32)(out_is_wifi ? (wifi_txp_dw9 & 0xffU) : 0U) << 8) |
		  (mac_pair_id & 0x3fU);

	{
		u32 rbase = zx_np_slot_eram_row(offload, flow_id);

		/* Write payload rows +1..+3 & zero STAT row before setting Row +0 valid=1 */
		ret = zx_np_eram_write_row(offload, rbase + 1U, row1[0], row1[1], row1[2], row1[3]) ?:
		      zx_np_eram_write_row(offload, rbase + 2U, row2[0], row2[1], row2[2], row2[3]) ?:
		      zx_np_eram_write_row(offload, rbase + 3U, row3[0], row3[1], row3[2], row3[3]) ?:
		      zx_np_eram_write_row(offload, ZX_NP_STAT_BASE_ROW + flow_id, 0, 0, 0, 0) ?:
		      zx_np_eram_write_row(offload, rbase + 0U, row0[0], row0[1], row0[2], row0[3]);
		if (ret)
			goto out_unlock;
	}

	set_bit(flow_id, offload->slot_used);
	offload->slots[flow_id] = entry;
	entry->cookie = cls_flow->cookie;
	entry->block = ctx->block;
	entry->flow_id = flow_id;
	entry->bucket = bucket;
	entry->way = (u8)free_way;
	entry->mac_pair_id = mac_pair_id;
	entry->is_ipv6 = is_ipv6;
	entry->is_bridge = ctx->is_bridge;
	entry->out_is_wifi = out_is_wifi;
	entry->rx_vlan = rx_vlan;
	entry->tx_vlan = tx_vlan;
	entry->rx_pppoe = rx_pppoe;
	entry->tx_pppoe = tx_pppoe;
	entry->ip_proto = basic.key->ip_proto;
	entry->in_port = in_port;
	entry->out_port = out_port;
	entry->tcont_idx = out_is_pon ? tcont_idx : 0;
	entry->gem_id = out_is_pon ? gem_id : 0;
	entry->rx_vid = rx_vid;
	entry->tx_vid = tx_vid;
	entry->tx_pcp = tx_pcp;
	entry->pppoe_sid = tx_pppoe ? tx_pppoe_sid : rx_pppoe_sid;
	entry->l3_mtu = (u16)flow_mtu;
	entry->in_ifindex = indev->ifindex;
	entry->out_ifindex = outdev->ifindex;
	entry->sport_be = ports.key->src;
	entry->dport_be = ports.key->dst;
	if (!is_ipv6) {
		entry->sip4_be = v4.key->src;
		entry->dip4_be = v4.key->dst;
	} else {
		entry->sip6 = v6.key->src;
		entry->dip6 = v6.key->dst;
	}
	entry->added_jiffies = jiffies;
	entry->active_jiffies = entry->added_jiffies;
	entry->last_used = entry->added_jiffies;
	if (out_is_wifi && !out_is_wifi_idm) {
		int wband = zx_np_wifi_port_to_band(eth, out_port);

		if (wband >= 0 && wband < ZX279132_WOE_NUM_ENGINES)
			strscpy(offload->wifi_port_name[wband], outdev->name,
				IFNAMSIZ);
	}

	hash_add(offload->flow_ht, &entry->hnode, entry->cookie);
	list_add_tail(&entry->list, &offload->flow_list);
	offload->flows_active++;
	offload->flows_added++;
	zx_np_sync_spa_locked(offload);

	mutex_unlock(&offload->lock);
	dev_put(indev);
	return 0;

out_unlock:
	if (mac_acquired)
		zx_np_release_mac_pair_locked(offload, mac_pair_id);
	offload->flows_failed++;
	mutex_unlock(&offload->lock);
	kfree(entry);
out_put_in:
	dev_put(indev);
	return ret;
}

static int zx_np_flow_destroy(struct zx279132_np_offload *offload,
			      struct flow_cls_offload *cls_flow)
{
	struct zx_np_flow_entry *entry;

	mutex_lock(&offload->lock);
	entry = zx_np_flow_lookup_locked(offload, cls_flow->cookie);
	if (!entry) {
		mutex_unlock(&offload->lock);
		return -ENOENT;
	}
	zx_np_flow_remove_locked(offload, entry);
	mutex_unlock(&offload->lock);
	return 0;
}

static int zx_np_flow_stats(struct zx279132_np_offload *offload,
			    struct flow_cls_offload *cls_flow)
{
	struct zx_np_flow_entry *entry;
	u64 pkts = 0, bytes = 0;
	u64 delta_pkts = 0, delta_bytes = 0;
	int ret;

	mutex_lock(&offload->lock);
	entry = zx_np_flow_lookup_locked(offload, cls_flow->cookie);
	if (!entry) {
		mutex_unlock(&offload->lock);
		return -ENOENT;
	}

	ret = zx_np_read_flow_stats(offload, entry->flow_id, &pkts, &bytes);
	if (!ret) {
		if (pkts >= entry->last_packets)
			delta_pkts = pkts - entry->last_packets;
		if (bytes >= entry->last_bytes)
			delta_bytes = bytes - entry->last_bytes;
		entry->last_packets = pkts;
		entry->last_bytes = bytes;
		entry->total_packets += delta_pkts;
		entry->total_bytes += delta_bytes;
		if (delta_pkts || delta_bytes) {
			entry->last_used = jiffies;
			entry->active_jiffies = entry->last_used;
			zx_np_account_port_stats(offload->eth, entry,
						 delta_pkts, delta_bytes);
		}
	}

	flow_stats_update(&cls_flow->stats, delta_bytes, delta_pkts, 0,
			  entry->last_used, FLOW_ACTION_HW_STATS_IMMEDIATE);
	mutex_unlock(&offload->lock);
	return 0;
}

static int zx_np_offload_block_cb(enum tc_setup_type type, void *type_data,
				  void *cb_priv)
{
	struct zx_np_block_ctx *ctx = cb_priv;
	struct zx279132_np_offload *offload = ctx ? ctx->eth->offload : NULL;
	struct flow_cls_offload *cls_flow = type_data;

	if (!offload || type != TC_SETUP_CLSFLOWER)
		return -EOPNOTSUPP;

	switch (cls_flow->command) {
	case FLOW_CLS_REPLACE:
		return zx_np_flow_replace(offload, ctx, cls_flow);
	case FLOW_CLS_DESTROY:
		return zx_np_flow_destroy(offload, cls_flow);
	case FLOW_CLS_STATS:
		return zx_np_flow_stats(offload, cls_flow);
	default:
		return -EOPNOTSUPP;
	}
}

static void zx_np_block_ctx_release(void *cb_priv)
{
	kfree(cb_priv);
}

static void zx_np_flush_block_locked(struct zx279132_np_offload *offload,
				     const void *block)
{
	struct zx_np_flow_entry *entry, *tmp;

	list_for_each_entry_safe(entry, tmp, &offload->flow_list, list) {
		if (entry->block == block)
			zx_np_flow_remove_locked(offload, entry);
	}
}

static int zx_np_setup_ft_block(struct zx279132_np_offload *offload,
				struct flow_block_offload *f,
				struct net_device *indr_dev,
				struct Qdisc *sch, void *data,
				void (*cleanup)(struct flow_block_cb *block_cb))
{
	struct zx279132_eth *eth = offload->eth;
	struct flow_block_cb *block_cb;
	struct zx_np_block_ctx *ctx;
	const struct nf_flowtable *ft;
	void *cb_ident = indr_dev ? (void *)indr_dev : (void *)eth;

	switch (f->command) {
	case FLOW_BLOCK_BIND:
		ft = container_of(f->block, struct nf_flowtable, flow_block);

		mutex_lock(&offload->lock);
		block_cb = flow_block_cb_lookup(f->block, zx_np_offload_block_cb,
						cb_ident);
		if (!block_cb) {
			ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
			if (!ctx) {
				mutex_unlock(&offload->lock);
				return -ENOMEM;
			}
			ctx->eth = eth;
			ctx->block = f->block;
			ctx->is_bridge = (ft->type &&
					  ft->type->family == NFPROTO_BRIDGE);

			if (indr_dev) {
				block_cb = flow_indr_block_cb_alloc(
						zx_np_offload_block_cb,
						cb_ident, ctx,
						zx_np_block_ctx_release, f,
						indr_dev, sch, data, offload,
						cleanup);
			} else {
				block_cb = flow_block_cb_alloc(
						zx_np_offload_block_cb,
						cb_ident, ctx,
						zx_np_block_ctx_release);
			}
			if (IS_ERR(block_cb)) {
				int err = PTR_ERR(block_cb);

				kfree(ctx);
				mutex_unlock(&offload->lock);
				return err;
			}
			flow_block_cb_add(block_cb, f);
			if (indr_dev)
				INIT_LIST_HEAD(&block_cb->driver_list);
			else
				list_add_tail(&block_cb->driver_list,
					      &offload->block_cb_list);
		} else {
			flow_block_cb_incref(block_cb);
		}
		mutex_unlock(&offload->lock);
		return 0;

	case FLOW_BLOCK_UNBIND:
		mutex_lock(&offload->lock);
		block_cb = flow_block_cb_lookup(f->block, zx_np_offload_block_cb,
						cb_ident);
		if (!block_cb) {
			mutex_unlock(&offload->lock);
			return -ENOENT;
		}
		if (flow_block_cb_decref(block_cb) == 0) {
			if (!indr_dev) {
				zx_np_flush_block_locked(offload, f->block);
				list_del(&block_cb->driver_list);
				flow_block_cb_remove(block_cb, f);
			} else {
				flow_indr_block_cb_remove(block_cb, f);
			}
		}
		mutex_unlock(&offload->lock);
		return 0;

	default:
		return -EOPNOTSUPP;
	}
}

int zx279132_eth_setup_tc(struct net_device *ndev, enum tc_setup_type type,
			  void *type_data)
{
	struct zx279132_eth *eth = zx279132_eth_get_singleton();
	struct zx279132_np_offload *offload = eth ? eth->offload : NULL;
	u8 dummy_port;

	if (!offload || !offload->hw_ready || type != TC_SETUP_FT)
		return -EOPNOTSUPP;

	if (zx_np_map_port(eth, ndev, &dummy_port, NULL, NULL))
		return -EOPNOTSUPP;

	return zx_np_setup_ft_block(offload, type_data, NULL, NULL, NULL, NULL);
}

static int zx_np_indr_setup_cb(struct net_device *ndev, struct Qdisc *sch,
			       void *cb_priv, enum tc_setup_type type,
			       void *type_data, void *data,
			       void (*cleanup)(struct flow_block_cb *block_cb))
{
	struct zx279132_np_offload *offload = cb_priv;
	u8 dummy_port;

	if (!ndev || !offload || !offload->hw_ready || type != TC_SETUP_FT)
		return -EOPNOTSUPP;

	/* Direct NP ports bind via zx279132_eth_setup_tc() */
	if (!zx_np_map_port(offload->eth, ndev, &dummy_port, NULL, NULL))
		return -EOPNOTSUPP;

	return zx_np_setup_ft_block(offload, type_data, ndev, sch, data,
				    cleanup);
}

void zx279132_np_offload_flush_all(struct zx279132_eth *eth)
{
	struct zx279132_np_offload *offload = eth ? eth->offload : NULL;

	if (!offload)
		return;

	mutex_lock(&offload->lock);
	zx_np_flush_all_locked(offload);
	mutex_unlock(&offload->lock);
}

void zx279132_np_offload_flush_port(struct zx279132_eth *eth, u8 np_port)
{
	struct zx279132_np_offload *offload = eth ? eth->offload : NULL;
	struct zx_np_flow_entry *entry, *tmp;

	if (!offload)
		return;

	mutex_lock(&offload->lock);
	list_for_each_entry_safe(entry, tmp, &offload->flow_list, list) {
		if (entry->out_port == np_port || entry->in_port == np_port)
			zx_np_flow_remove_locked(offload, entry);
	}
	mutex_unlock(&offload->lock);
}

struct dentry *zx279132_np_offload_get_dbg_dir(struct zx279132_eth *eth)
{
	return (eth && eth->offload) ? eth->offload->dbg_dir : NULL;
}

static bool zx_np_is_tracked_netdev(struct zx279132_eth *eth,
				    const struct net_device *dev)
{
	u8 port;

	if (!dev)
		return false;
	if (!zx_np_map_port(eth, dev, &port, NULL, NULL))
		return true;
	if (is_vlan_dev(dev))
		return !zx_np_map_port(eth, vlan_dev_real_dev(dev), &port, NULL,
				       NULL);
	if (netif_is_bridge_master(dev))
		return true;
	return false;
}

static int zx_np_netdev_event(struct notifier_block *nb, unsigned long event,
			      void *ptr)
{
	struct zx279132_np_offload *offload =
		container_of(nb, struct zx279132_np_offload, netdev_nb);
	struct net_device *ndev = netdev_notifier_info_to_dev(ptr);
	struct zx279132_eth *eth = offload->eth;

	switch (event) {
	case NETDEV_DOWN:
	case NETDEV_UNREGISTER:
	case NETDEV_CHANGEADDR:
	case NETDEV_CHANGEMTU:
	case NETDEV_CHANGEUPPER:
		if (zx_np_is_tracked_netdev(eth, ndev)) {
			zx279132_np_offload_flush_all(eth);
		} else if (ndev->type == ARPHRD_PPP &&
			   (event == NETDEV_DOWN ||
			    event == NETDEV_UNREGISTER)) {
			struct zx_np_flow_entry *entry, *tmp;

			mutex_lock(&offload->lock);
			list_for_each_entry_safe(entry, tmp,
						 &offload->flow_list, list) {
				if (entry->rx_pppoe || entry->tx_pppoe)
					zx_np_flow_remove_locked(offload,
								 entry);
			}
			mutex_unlock(&offload->lock);
		} else {
			struct zx_np_flow_entry *entry, *tmp;
			bool wifi_slot_freed = false;
			u32 s;

			mutex_lock(&offload->lock);
			list_for_each_entry_safe(entry, tmp,
						 &offload->flow_list, list) {
				if (entry->in_ifindex == ndev->ifindex ||
				    entry->out_ifindex == ndev->ifindex)
					zx_np_flow_remove_locked(offload,
								 entry);
			}
			if (event == NETDEV_UNREGISTER) {
				for (s = 0; s < ZX_WIFI_MAX_SLOTS; s++) {
					if (offload->wifi_slots[s].used &&
					    offload->wifi_slots[s].ifindex ==
					    ndev->ifindex) {
						offload->wifi_slots[s].used = false;
						zx279132_eth_set_wifi_dev(eth, (u8)s,
									  NULL, 0);
						wifi_slot_freed = true;
					}
				}
			}
			mutex_unlock(&offload->lock);
			if (wifi_slot_freed)
				synchronize_net();
		}
		break;
	}
	return NOTIFY_DONE;
}

/* ---------- DebugFS Interface ---------- */

static u64 zx_np_read_pps_u64(struct zx279132_eth *eth, u32 lo_off)
{
	u32 hi1, lo, hi2;

	hi1 = readl(eth->pps + lo_off + 4U);
	lo = readl(eth->pps + lo_off);
	hi2 = readl(eth->pps + lo_off + 4U);
	if (hi1 != hi2) {
		lo = readl(eth->pps + lo_off);
		hi1 = hi2;
	}
	return ((u64)hi1 << 32) | lo;
}

static int zx_np_offload_debugfs_show(struct seq_file *m, void *v)
{
	struct zx279132_np_offload *offload = m->private;
	struct zx279132_eth *eth = offload->eth;
	struct zx_np_flow_entry *entry;
	u64 tot_pkts, tot_bytes, up_pkts, up_bytes, dn_pkts, dn_bytes;
	u64 lan_pkts, lan_bytes;
	int i;

	mutex_lock(&offload->lock);
	tot_pkts = offload->retired_pkts_total;
	tot_bytes = offload->retired_bytes_total;
	up_pkts = offload->retired_pkts_up;
	up_bytes = offload->retired_bytes_up;
	dn_pkts = offload->retired_pkts_dn;
	dn_bytes = offload->retired_bytes_dn;
	lan_pkts = offload->retired_pkts_lan;
	lan_bytes = offload->retired_bytes_lan;
	memcpy(offload->snap_port_rx_bytes, offload->retired_port_rx_bytes,
	       sizeof(offload->snap_port_rx_bytes));
	memcpy(offload->snap_port_tx_bytes, offload->retired_port_tx_bytes,
	       sizeof(offload->snap_port_tx_bytes));

	list_for_each_entry(entry, &offload->flow_list, list) {
		u64 hw_pkts = entry->total_packets;
		u64 hw_bytes = entry->total_bytes;
		u64 pkts_now = 0, bytes_now = 0;

		if (!zx_np_read_flow_stats(offload, entry->flow_id,
					   &pkts_now, &bytes_now)) {
			if (pkts_now > entry->last_packets)
				hw_pkts += pkts_now - entry->last_packets;
			if (bytes_now > entry->last_bytes)
				hw_bytes += bytes_now - entry->last_bytes;
		}
		entry->snap_packets = hw_pkts;
		entry->snap_bytes = hw_bytes;

		tot_pkts += hw_pkts;
		tot_bytes += hw_bytes;
		if (entry->in_port == 0 && entry->out_port != 0) {
			dn_pkts += hw_pkts;
			dn_bytes += hw_bytes;
		} else if (entry->out_port == 0 && entry->in_port != 0) {
			up_pkts += hw_pkts;
			up_bytes += hw_bytes;
		} else {
			lan_pkts += hw_pkts;
			lan_bytes += hw_bytes;
		}
		if (entry->in_port < ZX_MAX_NP_PORTS)
			offload->snap_port_rx_bytes[entry->in_port] += hw_bytes;
		if (entry->out_port < ZX_MAX_NP_PORTS)
			offload->snap_port_tx_bytes[entry->out_port] += hw_bytes;
	}

	seq_printf(m,
		   "hw_ready: %u enabled: %u spa_active: %u ppu_prog_len: %u (PC 0x%04x..0x%04x)\n",
		   offload->hw_ready, offload->enabled, offload->spa_active,
		   offload->ppu_prog_len, ZX_PPU_PC_FAST_L3,
		   ZX_PPU_PC_FAST_L3 + offload->ppu_prog_len - 1U);
	seq_printf(m,
		   "flows_active: %u added: %llu deleted: %llu failed: %llu hash_full: %llu evicted: %llu flows_max: %u buckets: %u ways: %u\n",
		   offload->flows_active, offload->flows_added,
		   offload->flows_deleted, offload->flows_failed,
		   offload->hash_full, offload->flows_evicted,
		   offload->flows_max, offload->num_buckets, ZX_NP_FLOW_WAYS);
	seq_printf(m,
		   "hw_cnts: smct_c008=0x%08x sopc_343c4=0x%08x ppu_drop=%u ppu_cnt0=%u idm_rx_smct=%u uopc_nomci=%u smmu0_ikey=%u smmu0_stat_wt=0x%08x se_stat_vld=%u\n",
		   readl(eth->nppt + 0x0c008U),
		   readl(eth->nppt + 0x343c4U),
		   readl(eth->pps + 0x090180U),
		   readl(eth->pps + 0x09a0b8U),
		   readl(eth->nppt + NPPT_IDM_BASE + 0x208U),
		   readl(eth->nppt + 0x301dcU),
		   readl(eth->pps + SE_SMMU0_IKEY_CNT),
		   readl(eth->pps + SE_SMMU0_STAT_REQ),
		   readl(eth->pps + SE_STAT_KEY_VLD_CNT));
	seq_printf(m,
		   "hw_traffic: total_bytes=%llu total_pkts=%llu up_bytes=%llu up_pkts=%llu dn_bytes=%llu dn_pkts=%llu lan_bytes=%llu lan_pkts=%llu\n",
		   tot_bytes, tot_pkts, up_bytes, up_pkts,
		   dn_bytes, dn_pkts, lan_bytes, lan_pkts);
	seq_puts(m, "port_map: 0=pon0");
	for (i = 0; i < eth->nr_ports; i++) {
		struct zx279132_port *zp = eth->ports[i];

		if (zp && zp->ndev)
			seq_printf(m, " %u=%s", zp->np_port, zp->ndev->name);
	}
	if (zx279132_woe_available()) {
		for (i = 0; i < ZX279132_WOE_NUM_ENGINES; i++) {
			const char *wname = offload->wifi_port_name[i][0] ?
					    offload->wifi_port_name[i] :
					    (i == 0 ? "woe0" : "woe1");

			seq_printf(m, " %u=%s",
				   zx_np_wifi_band_port(eth, (u8)i), wname);
		}
	} else {
		for (i = 0; i < ZX_WIFI_MAX_SLOTS; i++) {
			if (offload->wifi_slots[i].used)
				seq_printf(m, " %u=%s",
					   ZX_WIFI_SPORT_BASE + i,
					   offload->wifi_slots[i].name);
		}
	}
	seq_putc(m, '\n');
	seq_printf(m, "port_hw_bytes: pon0_rx=%llu pon0_tx=%llu",
		   offload->snap_port_rx_bytes[0],
		   offload->snap_port_tx_bytes[0]);
	for (i = 0; i < eth->nr_ports; i++) {
		struct zx279132_port *zp = eth->ports[i];

		if (zp && zp->ndev && zp->np_port < ZX_MAX_NP_PORTS)
			seq_printf(m, " %s_rx=%llu %s_tx=%llu",
				   zp->ndev->name,
				   offload->snap_port_rx_bytes[zp->np_port],
				   zp->ndev->name,
				   offload->snap_port_tx_bytes[zp->np_port]);
	}
	if (zx279132_woe_available()) {
		for (i = 0; i < ZX279132_WOE_NUM_ENGINES; i++) {
			u32 p = zx_np_wifi_band_port(eth, (u8)i);

			seq_printf(m, " woe%d_rx=%llu woe%d_tx=%llu",
				   i, offload->snap_port_rx_bytes[p],
				   i, offload->snap_port_tx_bytes[p]);
		}
	} else {
		for (i = 0; i < ZX_WIFI_MAX_SLOTS; i++) {
			if (offload->wifi_slots[i].used) {
				u32 p = ZX_WIFI_SPORT_BASE + i;

				seq_printf(m, " %s_rx=%llu %s_tx=%llu",
					   offload->wifi_slots[i].name,
					   offload->snap_port_rx_bytes[p],
					   offload->wifi_slots[i].name,
					   offload->snap_port_tx_bytes[p]);
			}
		}
	}
	seq_putc(m, '\n');
	if (!zx279132_woe_available()) {
		seq_printf(m,
			   "idm_wifi: enabled=1 pool_pages=%u pkts=%llu bytes=%llu drops=%llu band0_pkts=%llu band0_bytes=%llu band1_pkts=%llu band1_bytes=%llu\n",
			   ZX_BP_NORM_CNT,
			   (u64)atomic64_read(&eth->wifi_fast_pkts),
			   (u64)atomic64_read(&eth->wifi_fast_bytes),
			   (u64)atomic64_read(&eth->wifi_fast_drops),
			   (u64)atomic64_read(&eth->wifi_band_pkts[0]),
			   (u64)atomic64_read(&eth->wifi_band_bytes[0]),
			   (u64)atomic64_read(&eth->wifi_band_pkts[1]),
			   (u64)atomic64_read(&eth->wifi_band_bytes[1]));
	}

	seq_printf(m,
		   "ppu_cluster: cores=%u clk_mhz=%u se_clk_mhz=500 en_mask=0x%02x busy_mask=0x%02x\n",
		   ZX_PPU_NUM_MES,
		   eth->is_zx279133 ? 1000U : 900U,
		   readl(eth->pps + ZX_PPU_ME_ENABLE_MASK) & 0xffU,
		   readl(eth->pps + ZX_PPU_ME_BUSY_MASK) & 0xffU);
	if (eth->is_zx279133)
		seq_printf(m, "chip201: present=%u soc_pcs_10g=%u\n",
			   eth->has_chip201 ? 1U : 0U,
			   (readl(eth->nppt + 0x0084) & BIT(0)) ? 1U : 0U);
	for (i = 0; i < ZX_PPU_NUM_MES; i++) {
		seq_printf(m,
			   "ppu_me%d: in_pkts=%llu out_pkts=%llu ikey_req=%llu hit_pkts=%llu\n",
			   i,
			   zx_np_read_pps_u64(eth, ZX_PPU_ME_MF_IN_SOP_LO((u32)i)),
			   zx_np_read_pps_u64(eth, ZX_PPU_ME_MF_OUT_SOP_LO((u32)i)),
			   zx_np_read_pps_u64(eth, ZX_PPU_ME_IKEY_REQ_LO((u32)i)),
			   zx_np_read_pps_u64(eth, ZX_PPU_ME_STAT_REQ_LO((u32)i)));
	}

	seq_puts(m, "active_flows:\n");
	list_for_each_entry(entry, &offload->flow_list, list) {
		u64 hw_pkts = entry->snap_packets;
		u64 hw_bytes = entry->snap_bytes;

		if (!entry->is_ipv6) {
			seq_printf(m,
				   "  id=%u(b%u:w%u) v4 %s in=%u out=%u %pI4:%u -> %pI4:%u vlan=%u/%u(p%u) pppoe=%u/%u:0x%04x tcont=%u gem=%u mtu=%u pkts=%llu bytes=%llu\n",
				   entry->flow_id, entry->bucket, entry->way,
				   entry->ip_proto == IPPROTO_TCP ? "TCP" : "UDP",
				   entry->in_port, entry->out_port,
				   &entry->sip4_be, ntohs(entry->sport_be),
				   &entry->dip4_be, ntohs(entry->dport_be),
				   entry->rx_vlan ? entry->rx_vid : 0,
				   entry->tx_vlan ? entry->tx_vid : 0,
				   entry->tx_pcp,
				   entry->rx_pppoe, entry->tx_pppoe,
				   entry->pppoe_sid,
				   entry->tcont_idx, entry->gem_id,
				   entry->l3_mtu, hw_pkts, hw_bytes);
		} else {
			seq_printf(m,
				   "  id=%u(b%u:w%u) v6 %s in=%u out=%u [%pI6c]:%u -> [%pI6c]:%u vlan=%u/%u(p%u) pppoe=%u/%u:0x%04x tcont=%u gem=%u mtu=%u pkts=%llu bytes=%llu\n",
				   entry->flow_id, entry->bucket, entry->way,
				   entry->ip_proto == IPPROTO_TCP ? "TCP" : "UDP",
				   entry->in_port, entry->out_port,
				   &entry->sip6, ntohs(entry->sport_be),
				   &entry->dip6, ntohs(entry->dport_be),
				   entry->rx_vlan ? entry->rx_vid : 0,
				   entry->tx_vlan ? entry->tx_vid : 0,
				   entry->tx_pcp,
				   entry->rx_pppoe, entry->tx_pppoe,
				   entry->pppoe_sid,
				   entry->tcont_idx, entry->gem_id,
				   entry->l3_mtu, hw_pkts, hw_bytes);
		}
	}
	mutex_unlock(&offload->lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zx_np_offload_debugfs);

static ssize_t zx_np_enable_read(struct file *file, char __user *ubuf,
				 size_t count, loff_t *ppos)
{
	struct zx279132_np_offload *offload = file->private_data;
	char buf[4];
	int len;

	mutex_lock(&offload->lock);
	len = scnprintf(buf, sizeof(buf), "%u\n", offload->enabled ? 1U : 0U);
	mutex_unlock(&offload->lock);
	return simple_read_from_buffer(ubuf, count, ppos, buf, len);
}

static ssize_t zx_np_enable_write(struct file *file, const char __user *ubuf,
				  size_t count, loff_t *ppos)
{
	struct zx279132_np_offload *offload = file->private_data;
	bool en;
	int ret;

	ret = kstrtobool_from_user(ubuf, count, &en);
	if (ret)
		return ret;

	mutex_lock(&offload->lock);
	if (en != offload->enabled) {
		offload->enabled = en;
		if (!en)
			zx_np_flush_all_locked(offload);
		zx_np_sync_spa_locked(offload);
	}
	mutex_unlock(&offload->lock);
	return count;
}

static const struct file_operations zx_np_enable_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = zx_np_enable_read,
	.write = zx_np_enable_write,
	.llseek = default_llseek,
};

/* ---------- Init & Exit ---------- */

int zx279132_np_offload_init(struct zx279132_eth *eth)
{
	struct zx279132_np_offload *offload;
	struct zx_ppu_asm *ppu_asm;
	int ret;

	offload = kzalloc(sizeof(*offload), GFP_KERNEL);
	if (!offload)
		return -ENOMEM;

	ppu_asm = kzalloc(sizeof(*ppu_asm), GFP_KERNEL);
	if (!ppu_asm) {
		kfree(offload);
		return -ENOMEM;
	}

	offload->eth = eth;
	if (eth->is_zx279133) {
		offload->num_buckets = ZX_NP_MAX_BUCKETS_133;
		offload->bucket_bits = 10U;
		offload->total_slots = ZX_NP_MAX_BUCKETS_133 * ZX_NP_FLOW_WAYS;
		offload->flows_max = offload->total_slots -
				     ZX_NP_133_MAC_RSV_BUCKETS;
		offload->eram_base_row = 0x0000U;
		offload->eram_sdt_depth = 0xa000U;
		offload->stat_depth_rows = offload->total_slots;
	} else {
		offload->num_buckets = ZX_NP_MAX_BUCKETS_132;
		offload->bucket_bits = 9U;
		offload->total_slots = ZX_NP_MAX_BUCKETS_132 * ZX_NP_FLOW_WAYS;
		offload->flows_max = offload->total_slots;
		offload->eram_base_row = ZX_NP_132_ERAM_BASE_ROW;
		offload->eram_sdt_depth = offload->total_slots * ZX_NP_FLOW_ROWS +
					  ZX_NP_MAC_PAIRS_MAX;
		offload->stat_depth_rows = offload->total_slots;
	}
	mutex_init(&offload->lock);
	spin_lock_init(&offload->se_lock);
	{
		unsigned long init_ev = jiffies - ZX_NP_EVICT_BUCKET_COOLDOWN;
		u32 b;

		for (b = 0; b < ZX_NP_MAX_BUCKETS_133; b++)
			offload->bucket_evict_jiffies[b] = init_ev;
	}
	hash_init(offload->flow_ht);
	INIT_LIST_HEAD(&offload->flow_list);
	INIT_LIST_HEAD(&offload->block_cb_list);
	offload->enabled = true;
	offload->woe_wcid_mode = 0U;
	offload->woe_txp_flags = 0x0080U;

	ret = zx_np_se_tables_init(offload);
	if (ret) {
		dev_err(eth->dev, "SE_SMMU0/SE_STAT init failed: %d\n", ret);
		goto err_free;
	}

	ret = zx_np_build_fast_l3_ppu(eth, ppu_asm);
	if (ret) {
		dev_err(eth->dev, "Fast-L3 PPU microcode assembly failed: %d\n",
			ret);
		goto err_free;
	}

	ret = zx279132_ppu_load_program(eth, ZX_PPU_PC_FAST_L3,
					ppu_asm->insns, ppu_asm->count);
	if (ret) {
		dev_err(eth->dev, "Fast-L3 PPU microcode load failed: %d\n",
			ret);
		goto err_free;
	}

	offload->ppu_prog_len = ppu_asm->count;
	offload->hw_ready = true;
	kfree(ppu_asm);

	offload->netdev_nb.notifier_call = zx_np_netdev_event;
	ret = register_netdevice_notifier(&offload->netdev_nb);
	if (ret) {
		offload->hw_ready = false;
		kfree(offload);
		return ret;
	}
	offload->nb_registered = true;

	ret = flow_indr_dev_register(zx_np_indr_setup_cb, offload);
	if (ret)
		dev_warn(eth->dev,
			 "flow_indr_dev_register failed (%d), direct ports only\n",
			 ret);
	else
		offload->indr_registered = true;

	offload->dbg_dir = debugfs_create_dir(eth->is_zx279133 ?
					      "zx279133-np" : "zx279132-np",
					      NULL);
	if (!IS_ERR_OR_NULL(offload->dbg_dir)) {
		offload->dbg_offload =
			debugfs_create_file("offload", 0444, offload->dbg_dir,
					    offload, &zx_np_offload_debugfs_fops);
		offload->dbg_enable =
			debugfs_create_file("enable", 0644, offload->dbg_dir,
					    offload, &zx_np_enable_fops);
		debugfs_create_u32("woe_wcid_mode", 0644, offload->dbg_dir,
				   &offload->woe_wcid_mode);
		debugfs_create_u32("woe_txp_flags", 0644, offload->dbg_dir,
				   &offload->woe_txp_flags);
	}

	eth->offload = offload;
	dev_info(eth->dev,
		 "ZX279132 NP hardware flow offload ready (ERAM %u flows = %ux%u, PPU PC=0x%04x..0x%04x, %u insns)\n",
		 offload->flows_max, offload->num_buckets, ZX_NP_FLOW_WAYS,
		 ZX_PPU_PC_FAST_L3,
		 ZX_PPU_PC_FAST_L3 + offload->ppu_prog_len - 1U,
		 offload->ppu_prog_len);
	return 0;

err_free:
	kfree(ppu_asm);
	kfree(offload);
	return ret;
}

void zx279132_np_offload_exit(struct zx279132_eth *eth)
{
	struct zx279132_np_offload *offload = eth ? eth->offload : NULL;

	if (!offload)
		return;

	eth->offload = NULL;
	if (offload->indr_registered) {
		flow_indr_dev_unregister(zx_np_indr_setup_cb, offload,
					 zx_np_block_ctx_release);
		offload->indr_registered = false;
	}
	if (offload->nb_registered) {
		unregister_netdevice_notifier(&offload->netdev_nb);
		offload->nb_registered = false;
	}

	mutex_lock(&offload->lock);
	offload->enabled = false;
	zx_np_flush_all_locked(offload);
	zx_np_sync_spa_locked(offload);
	offload->hw_ready = false;
	{
		u32 s;

		for (s = 0; s < ZX_WIFI_MAX_SLOTS; s++) {
			offload->wifi_slots[s].used = false;
			zx279132_eth_set_wifi_dev(eth, (u8)s, NULL, 0);
		}
	}
	mutex_unlock(&offload->lock);
	synchronize_net();

	debugfs_remove_recursive(offload->dbg_dir);
	kfree(offload);
}
