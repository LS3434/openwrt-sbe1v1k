// SPDX-License-Identifier: GPL-2.0
/*
 * qca8386.c - DSA driver for the Qualcomm QCA8386 ("Manhattan"/MHT) switch
 *
 * The QCA8386 integrates a qca8k-family L2 switch core, two SerDes/UNIPHY
 * instances, four QCA8084 2.5G EPHYs and an NSS clock controller in one
 * package, all reached over the SoC MDIO bus. On the Linksys SPNMX57
 * (IPQ5018) the SoC talks to the switch CPU port (port 0) over a forced
 * 2.5G SGMII+ link and the switch bridges internally to the four EPHYs
 * (MDIO 1..4).
 *
 * Forked from the mainline v6.18 qca8k driver (drivers/net/dsa/qca/qca8k-8xxx.c
 * + qca8k-common.c), dropping the internal MDIO-master / eth-mgmt paths: on this
 * chip the four EPHYs are driven by the QCA8084 package driver on the same SoC
 * mdio1 bus, not through the switch's own MDIO master.
 *
 * Confirmed on hardware: the 32-bit indirect MDIO access (page written to
 * pseudo-PHY 0x18 reg 0x0c - the defining delta from qca8k, which uses reg 0),
 * device id 0x17, and the CPU port linking to the SoC gmac1 conduit at 2.5G.
 * The switch-core register offsets are QCA8337/isisc-compatible.
 *
 * Note: the NSS clock controller and the PHY package share this indirect MDIO
 * window, so the page register must never be cached - see qca8386_set_page().
 *
 * With "qca,wan-ethernet" in the device tree, one user port is taken out of
 * DSA and passed through to the second SoC link behind switch port 5, see
 * "Separate WAN link" below.
 *
 * Copyright (c) 2015, 2019, The Linux Foundation. All rights reserved.
 * Copyright (c) 2016 John Crispin <john@phrozen.org>
 * Copyright (c) 2026 Luca C <clubdog123@gmail.com>
 */

#include <linux/module.h>
#include <linux/phy.h>
#include <linux/netdevice.h>
#include <linux/bitfield.h>
#include <linux/regmap.h>
#include <net/dsa.h>
#include <linux/of.h>
#include <linux/of_net.h>
#include <linux/of_mdio.h>
#include <linux/of_platform.h>
#include <linux/mdio.h>
#include <linux/phylink.h>
#include <linux/gpio/consumer.h>
#include <linux/clk.h>
#include <linux/reset.h>
#include <linux/delay.h>
#include <linux/if_bridge.h>
#include <linux/dsa/8021q.h>
#include <linux/if_vlan.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/workqueue.h>
#include <linux/math64.h>
#include <linux/rtnetlink.h>
#include <linux/pcs/pcs-qcom-ipq9574.h>

/* ---- QCA8386 identity + indirect-MDIO access ---------------------------- */

#define QCA8386_ID				0x17
/* The defining register-access delta from qca8k: page -> phy 0x18 reg 0x0c
 * (qca8k writes the page to reg 0), confirmed on the live bus.
 */
#define QCA8386_MDIO_PAGE_REG			0x0c

/* CPU port 0 + four user ports (1..4). qca8k has 7 (two CPU). */
#define QCA8386_NUM_PORTS			5
/* The switch core itself has seven ports; 5 and 6 are not DSA ports here. */
#define QCA8386_CORE_PORTS			7
#define QCA8386_CPU_PORT			0
/* Switch port behind the second SerDes (UNIPHY0), see qca8386_wan_setup() */
#define QCA8386_WAN_UPLINK_PORT			5

/* ---- Switch-core registers (QCA8337/isisc-family) ---------------------- */

#define QCA8386_REG_MASK_CTRL			0x000
#define   QCA8386_MASK_CTRL_REV_ID_MASK		GENMASK(7, 0)
#define   QCA8386_MASK_CTRL_REV_ID(x)		FIELD_GET(QCA8386_MASK_CTRL_REV_ID_MASK, x)
#define   QCA8386_MASK_CTRL_DEVICE_ID_MASK	GENMASK(15, 8)
#define   QCA8386_MASK_CTRL_DEVICE_ID(x)	FIELD_GET(QCA8386_MASK_CTRL_DEVICE_ID_MASK, x)

#define QCA8386_REG_PORT_STATUS(_i)		(0x07c + (_i) * 4)
#define   QCA8386_PORT_STATUS_SPEED		GENMASK(1, 0)
#define   QCA8386_PORT_STATUS_SPEED_10		0
#define   QCA8386_PORT_STATUS_SPEED_100		0x1
#define   QCA8386_PORT_STATUS_SPEED_1000	0x2
/* 2.5G is NOT a distinct code: the switch-core MAC reuses the 1000 code (2)
 * and the real rate comes from the SerDes. (SSDK: MHT_PORT_SPEED_2500M ==
 * MHT_PORT_SPEED_1000M == 2.)
 */
#define   QCA8386_PORT_STATUS_SPEED_2500	QCA8386_PORT_STATUS_SPEED_1000
#define   QCA8386_PORT_STATUS_TXMAC		BIT(2)
#define   QCA8386_PORT_STATUS_RXMAC		BIT(3)
#define   QCA8386_PORT_STATUS_TXFLOW		BIT(4)
#define   QCA8386_PORT_STATUS_RXFLOW		BIT(5)
#define   QCA8386_PORT_STATUS_DUPLEX		BIT(6)
#define   QCA8386_PORT_STATUS_LINK_AUTO		BIT(9)

#define QCA8386_REG_PORT_HDR_CTRL(_i)		(0x9c + (_i) * 4)
#define   QCA8386_PORT_HDR_CTRL_RX_MASK		GENMASK(3, 2)
#define   QCA8386_PORT_HDR_CTRL_TX_MASK		GENMASK(1, 0)
#define   QCA8386_PORT_HDR_CTRL_NONE		0
#define   QCA8386_PORT_HDR_CTRL_ALL		2

#define QCA8386_REG_MAX_FRAME_SIZE		0x078
#define   QCA8386_MAX_FRAME_SIZE_MTU		GENMASK(13, 0)

/* QinQ (S-VLAN) mode, isisc-family register layout: SERVICE_TAG
 * STAG_MODE makes the VLAN lookup use the S-VID, TPID is the S-TPID.
 * PORT_VLAN_CTRL1 COREP_EN makes a port a core port, on which a tag with
 * the S-TPID is the S-tag; on an edge port (COREP_EN clear) every frame
 * is untagged for the S-VLAN and gets the port's default S-VID, and a
 * customer tag stays part of the frame. TLS_EN (transparent LAN service)
 * makes a port pass frames as they are, PROP_EN is VLAN propagation
 * (C-tag fields carried into the S-tag).
 */
#define QCA8386_REG_SERVICE_TAG			0x048
#define   QCA8386_SERVICE_TAG_STAG_MODE		BIT(17)
#define   QCA8386_SERVICE_TAG_TPID		GENMASK(15, 0)
#define QCA8386_REG_PORT_VLAN_CTRL1(_i)		(0x424 + (_i) * 8)
#define   QCA8386_PORT_VLAN_CTRL1_COREP_EN	BIT(9)
#define   QCA8386_PORT_VLAN_CTRL1_TLS_EN	BIT(7)
#define   QCA8386_PORT_VLAN_CTRL1_PROP_EN	BIT(6)

#define QCA8386_REG_GLOBAL_FW_CTRL0		0x620
#define   QCA8386_GLOBAL_FW_CTRL0_CPU_PORT_EN	BIT(10)

#define QCA8386_REG_GLOBAL_FW_CTRL1		0x624
#define   QCA8386_FW_CTRL1_IGMP_DP_MASK		GENMASK(30, 24)
#define   QCA8386_FW_CTRL1_BC_DP_MASK		GENMASK(22, 16)
#define   QCA8386_FW_CTRL1_MC_DP_MASK		GENMASK(14, 8)
#define   QCA8386_FW_CTRL1_UC_DP_MASK		GENMASK(6, 0)

#define QCA8386_PORT_LOOKUP_CTRL(_i)		(0x660 + (_i) * 0xc)
#define   QCA8386_PORT_LOOKUP_MEMBER		GENMASK(6, 0)
#define   QCA8386_PORT_LOOKUP_STATE_MASK	GENMASK(18, 16)
#define   QCA8386_PORT_LOOKUP_STATE(x)		FIELD_PREP(QCA8386_PORT_LOOKUP_STATE_MASK, x)
#define   QCA8386_PORT_LOOKUP_STATE_DISABLED	QCA8386_PORT_LOOKUP_STATE(0x0)
#define   QCA8386_PORT_LOOKUP_STATE_BLOCKING	QCA8386_PORT_LOOKUP_STATE(0x1)
#define   QCA8386_PORT_LOOKUP_STATE_LISTENING	QCA8386_PORT_LOOKUP_STATE(0x2)
#define   QCA8386_PORT_LOOKUP_STATE_LEARNING	QCA8386_PORT_LOOKUP_STATE(0x3)
#define   QCA8386_PORT_LOOKUP_STATE_FORWARD	QCA8386_PORT_LOOKUP_STATE(0x4)
#define   QCA8386_PORT_LOOKUP_LEARN		BIT(20)
#define   QCA8386_PORT_LOOKUP_VLAN_MODE_MASK	GENMASK(9, 8)
#define   QCA8386_PORT_LOOKUP_VLAN_MODE_NONE	FIELD_PREP(QCA8386_PORT_LOOKUP_VLAN_MODE_MASK, 0x0)
#define   QCA8386_PORT_LOOKUP_VLAN_MODE_SECURE	FIELD_PREP(QCA8386_PORT_LOOKUP_VLAN_MODE_MASK, 0x3)

#define QCA8386_PORT_VID_DEF			1
#define QCA8386_REG_PORT_VLAN_CTRL0(_i)		(0x420 + (_i) * 8)
#define   QCA8386_PORT_VLAN_CVID(x)		FIELD_PREP(GENMASK(27, 16), x)
#define   QCA8386_PORT_VLAN_SVID(x)		FIELD_PREP(GENMASK(11, 0), x)
#define QCA8386_EGRESS_VLAN(x)			(0x0c70 + (4 * ((x) / 2)))
#define   QCA8386_EGREES_VLAN_PORT_SHIFT(_i)	(16 * ((_i) % 2))
#define   QCA8386_EGREES_VLAN_PORT_MASK(_i)	(GENMASK(11, 0) << QCA8386_EGREES_VLAN_PORT_SHIFT(_i))
#define   QCA8386_EGREES_VLAN_PORT(_i, x)	((x) << QCA8386_EGREES_VLAN_PORT_SHIFT(_i))

/* VLAN table (VTU), same layout as qca8k (QCA8337). FUNC0 holds the entry,
 * FUNC1 the command. FUNC0 has a 2-bit egress mode for each of the seven
 * switch-core ports, whether or not DSA uses the port.
 */
#define QCA8386_REG_VTU_FUNC0			0x610
#define   QCA8386_VTU_FUNC0_VALID		BIT(20)
#define   QCA8386_VTU_FUNC0_IVL_EN		BIT(19)
#define   QCA8386_VTU_FUNC0_EG_MODE_PORT_SHIFT(_i)	(4 + (_i) * 2)
#define   QCA8386_VTU_FUNC0_EG_MODE_PORT_MASK(_i)	\
		(GENMASK(1, 0) << QCA8386_VTU_FUNC0_EG_MODE_PORT_SHIFT(_i))
#define   QCA8386_VTU_FUNC0_EG_MODE_PORT(_i, x)	\
		((x) << QCA8386_VTU_FUNC0_EG_MODE_PORT_SHIFT(_i))
#define   QCA8386_VTU_EG_MODE_UNMOD		0x0
#define   QCA8386_VTU_EG_MODE_UNTAG		0x1
#define   QCA8386_VTU_EG_MODE_TAG		0x2
#define   QCA8386_VTU_EG_MODE_NOT		0x3
#define QCA8386_REG_VTU_FUNC1			0x614
#define   QCA8386_VTU_FUNC1_BUSY		BIT(31)
#define   QCA8386_VTU_FUNC1_VID_MASK		GENMASK(27, 16)
#define   QCA8386_VTU_FUNC1_FULL		BIT(4)
#define QCA8386_VTU_PORTS			7
#define QCA8386_BUSY_WAIT_TIMEOUT_MS		2000

enum qca8386_vlan_cmd {
	QCA8386_VLAN_FLUSH = 1,
	QCA8386_VLAN_LOAD = 2,
	QCA8386_VLAN_PURGE = 3,
	QCA8386_VLAN_REMOVE_PORT = 4,
	QCA8386_VLAN_NEXT = 5,
	QCA8386_VLAN_READ = 6,
};

#define QCA8386_REG_MODULE_EN			0x030
#define   QCA8386_MODULE_EN_MIB			BIT(0)
#define QCA8386_REG_MIB				0x034
#define   QCA8386_MIB_CPU_KEEP			BIT(20)

/* Per-port MIB counters, same layout as the QCA8337 (isisc) */
#define QCA8386_PORT_MIB_COUNTER(_i)		(0x1000 + (_i) * 0x100)

/* Upper bound of the switch-core register window. */
#define QCA8386_MAX_REGISTER			0x16ac

struct qca8386_info {
	u8 id;
	const char *name;
};

/* The switch core plus MAC0..MAC5 TX/RX, in the order the vendor SSDK pulses
 * them in qca_mht_switch_reset().
 */
#define QCA8386_NUM_RESETS	13

static const char * const qca8386_reset_names[QCA8386_NUM_RESETS] = {
	"switch_core",
	"mac0_tx", "mac0_rx",
	"mac1_tx", "mac1_rx",
	"mac2_tx", "mac2_rx",
	"mac3_tx", "mac3_rx",
	"mac4_tx", "mac4_rx",
	"mac5_tx", "mac5_rx",
};

/* Four datapath clocks per port, in DT order: tx, rx, then the two that feed
 * the port's line side (SerDes on the CPU port, internal GEPHY on the user
 * ports). Port N's tx clock is index N * QCA8386_CLKS_PER_PORT.
 */
#define QCA8386_CLKS_PER_PORT	4
#define QCA8386_NUM_CLKS	(QCA8386_NUM_PORTS * QCA8386_CLKS_PER_PORT)

static const char * const qca8386_clk_names[QCA8386_NUM_CLKS] = {
	"mac0_tx", "mac0_rx", "mac0_tx_srds1", "mac0_rx_srds1",
	"mac1_tx", "mac1_rx", "mac1_gephy_tx", "mac1_gephy_rx",
	"mac2_tx", "mac2_rx", "mac2_gephy_tx", "mac2_gephy_rx",
	"mac3_tx", "mac3_rx", "mac3_gephy_tx", "mac3_gephy_rx",
	"mac4_tx", "mac4_rx", "mac4_gephy_tx", "mac4_gephy_rx",
};

/* The same for port 5, only used with a separate WAN link */
static const char * const qca8386_wan_clk_names[QCA8386_CLKS_PER_PORT] = {
	"mac5_tx", "mac5_rx", "mac5_tx_srds0", "mac5_rx_srds0",
};

/* Datapath clock rates, from the vendor's UQXGMII_SPEED_*_CLK defines. */
#define QCA8386_CLK_RATE_2500M	312500000UL
#define QCA8386_CLK_RATE_1000M	125000000UL
#define QCA8386_CLK_RATE_100M	25000000UL
#define QCA8386_CLK_RATE_10M	2500000UL

struct qca8386_mib_desc {
	unsigned int size;	/* in 32-bit registers */
	unsigned int offset;
	const char *name;
};

#define MIB_DESC(_s, _o, _n) { .size = (_s), .offset = (_o), .name = (_n) }

static const struct qca8386_mib_desc qca8386_mib[] = {
	MIB_DESC(1, 0x00, "RxBroad"),
	MIB_DESC(1, 0x04, "RxPause"),
	MIB_DESC(1, 0x08, "RxMulti"),
	MIB_DESC(1, 0x0c, "RxFcsErr"),
	MIB_DESC(1, 0x10, "RxAlignErr"),
	MIB_DESC(1, 0x14, "RxRunt"),
	MIB_DESC(1, 0x18, "RxFragment"),
	MIB_DESC(1, 0x1c, "Rx64Byte"),
	MIB_DESC(1, 0x20, "Rx128Byte"),
	MIB_DESC(1, 0x24, "Rx256Byte"),
	MIB_DESC(1, 0x28, "Rx512Byte"),
	MIB_DESC(1, 0x2c, "Rx1024Byte"),
	MIB_DESC(1, 0x30, "Rx1518Byte"),
	MIB_DESC(1, 0x34, "RxMaxByte"),
	MIB_DESC(1, 0x38, "RxTooLong"),
	MIB_DESC(2, 0x3c, "RxGoodByte"),
	MIB_DESC(2, 0x44, "RxBadByte"),
	MIB_DESC(1, 0x4c, "RxOverFlow"),
	MIB_DESC(1, 0x50, "Filtered"),
	MIB_DESC(1, 0x54, "TxBroad"),
	MIB_DESC(1, 0x58, "TxPause"),
	MIB_DESC(1, 0x5c, "TxMulti"),
	MIB_DESC(1, 0x60, "TxUnderRun"),
	MIB_DESC(1, 0x64, "Tx64Byte"),
	MIB_DESC(1, 0x68, "Tx128Byte"),
	MIB_DESC(1, 0x6c, "Tx256Byte"),
	MIB_DESC(1, 0x70, "Tx512Byte"),
	MIB_DESC(1, 0x74, "Tx1024Byte"),
	MIB_DESC(1, 0x78, "Tx1518Byte"),
	MIB_DESC(1, 0x7c, "TxMaxByte"),
	MIB_DESC(1, 0x80, "TxOverSize"),
	MIB_DESC(2, 0x84, "TxByte"),
	MIB_DESC(1, 0x8c, "TxCollision"),
	MIB_DESC(1, 0x90, "TxAbortCol"),
	MIB_DESC(1, 0x94, "TxMultiCol"),
	MIB_DESC(1, 0x98, "TxSingleCol"),
	MIB_DESC(1, 0x9c, "TxExcDefer"),
	MIB_DESC(1, 0xa0, "TxDefer"),
	MIB_DESC(1, 0xa4, "TxLateCol"),
	MIB_DESC(1, 0xa8, "RxUnicast"),
	MIB_DESC(1, 0xac, "TxUnicast"),
};

/* Counters the QinQ self-check compares, see qca8386_qinq_selfcheck_step(). */
struct qca8386_selfcheck_sample {
	u64 p0_rx;		/* port 0 RxUnicast + RxBroad + RxMulti */
	u64 p0_filtered;	/* port 0 Filtered */
	u64 wan_rx;		/* wan port RxUnicast + RxBroad + RxMulti */
	u64 wan_bytes;		/* wan port RxGoodByte (includes the FCS) */
	u64 nd_packets;		/* wan netdevice rx_packets */
	u64 nd_bytes;		/* wan netdevice rx_bytes */
	u64 nd_otherhost;	/* wan netdevice rx_otherhost_dropped */
};

/* Counters of a user port for its netdevice, see qca8386_stats_work(). */
enum {
	QCA8386_STAT_RX_BYTES,
	QCA8386_STAT_TX_BYTES,
	QCA8386_STAT_RX_UNICAST,
	QCA8386_STAT_RX_MULTI,
	QCA8386_STAT_RX_BROAD,
	QCA8386_STAT_RX_FCS_ERR,
	QCA8386_STAT_TX_UNICAST,
	QCA8386_STAT_TX_MULTI,
	QCA8386_STAT_TX_BROAD,
	QCA8386_NUM_STATS
};

struct qca8386_port_stats {
	u32 last[QCA8386_NUM_STATS];	/* register values of the last read */
	u64 sum[QCA8386_NUM_STATS];
};

struct qca8386_priv {
	struct device *dev;
	struct mii_bus *bus;
	struct regmap *regmap;
	struct dsa_switch *ds;
	const struct qca8386_info *info;

	struct reset_control_bulk_data resets[QCA8386_NUM_RESETS];
	struct clk_bulk_data clks[QCA8386_NUM_CLKS];

	struct mutex reg_mutex;

	/* CPU-port clock retime, deferred until UNIPHY1 runs; see
	 * qca8386_cpu_port_clk_sync(). Protected by cpu_clk_lock.
	 */
	struct mutex cpu_clk_lock;
	bool uniphy1_up;
	int cpu_clk_speed;

	/* DSA_TAG_PROTO_QCA (default) or DSA_TAG_PROTO_VSC73XX_8021Q */
	enum dsa_tag_protocol tag_proto;
	/* GLOBAL_FW_CTRL1 as set up for the QCA tagger, restored on switch back */
	u32 fw_ctrl1_qca;
	/* MAX_FRAME_SIZE as set up for the QCA tagger, restored on switch back */
	u32 max_frame_qca;
	/* QinQ mode under tag_8021q, see qca8386_qinq_apply(): whether it is
	 * on, and SERVICE_TAG and PORT_VLAN_CTRL1 as they were before it.
	 */
	bool qinq_on, qinq_vid0, qinq_trans;
	u32 qinq_svc_tag, qinq_vlan_trans;
	u32 qinq_vlan1[QCA8386_NUM_PORTS];
	char qinq_state[128];
	/* CPU port receive check after the conduit comes up, see
	 * qca8386_cpu_rx_check_work().
	 */
	struct notifier_block conduit_nb;
	struct delayed_work cpu_rx_work;
	u64 cpu_rx_fcs0, cpu_rx_good0;
	unsigned long cpu_rx_t0;
	unsigned int cpu_rx_step;
	unsigned int cpu_rx_resets;
	char cpu_rx_state[192];
	/* QinQ self-check (log only), see qca8386_qinq_selfcheck_step(). */
	struct qca8386_selfcheck_sample sc0;
	bool sc_have0;
	unsigned int sc_t0;
	char sc_state[256];
	/* Separate WAN link, see qca8386_wan_setup(). wan_np is the SoC MAC
	 * behind port 5, NULL without one. The rest is protected by the RTNL.
	 */
	struct device_node *wan_np;
	u32 wan_port;
	struct clk_bulk_data wan_clks[QCA8386_CLKS_PER_PORT];
	struct notifier_block wan_nb;
	bool wan_clk_set, wan_up;
	int wan_speed;
	/* Port counters: a bit per user port with a link, and per port read
	 * by the last run of the work. stats_lock protects the sums.
	 */
	struct delayed_work stats_work;
	unsigned long stats_link, stats_polled;
	spinlock_t stats_lock;
	struct qca8386_port_stats stats[QCA8386_NUM_PORTS];
	struct dentry *dbg_dir;
	u8 switch_id;
	u8 switch_revision;
};

/* ---- 32-bit indirect MDIO ------------------------------------------------
 *
 * The QCA8386 is addressed like the rest of the QCA8084 package, NOT like the
 * QCA8337 this driver was forked from. For a switch-core byte offset:
 *
 *   page    = (offset >> 8) & 0xffff  -> pseudo-PHY 0x18, reg 0x0c
 *   phy_id  = 0x10 | ((offset >> 5) & 0x7)
 *   reg     =  offset       & 0x1f    -> low 16 bits
 *   reg | QCA8386_MII_REG_UPPER_16    -> high 16 bits
 *
 * qca8k halves the offset when computing the register and puts the upper half
 * at reg + 1; both are wrong here. See __qca8084_mii_read()/__qca8084_set_page()
 * in drivers/net/phy/qcom/qca808x.c, which drive this same chip.
 *
 * Getting this wrong is silent and very misleading: offset 0 decodes
 * identically under both schemes, so MASK_CTRL reads back a perfectly correct
 * chip ID while every other register reads 0 - and a write puts the low half
 * and then the high half into the *same* register, so the high half clobbers
 * the low one and nothing ever sticks.
 */

#define QCA8386_MII_REG_UPPER_16	BIT(1)

static void
qca8386_split_addr(u32 regaddr, u16 *r1, u16 *r2, u16 *page)
{
	*r1 = regaddr & 0x1f;
	*r2 = (regaddr >> 5) & 0x7;
	*page = (regaddr >> 8) & 0xffff;
}

static int
qca8386_mii_write_lo(struct mii_bus *bus, int phy_id, u32 regnum, u32 val)
{
	int ret;
	u16 lo;

	lo = val & 0xffff;
	ret = bus->write(bus, phy_id, regnum, lo);
	if (ret < 0)
		dev_err_ratelimited(&bus->dev,
				    "failed to write qca8386 32bit lo register\n");

	return ret;
}

static int
qca8386_mii_write_hi(struct mii_bus *bus, int phy_id, u32 regnum, u32 val)
{
	int ret;
	u16 hi;

	hi = (u16)(val >> 16);
	ret = bus->write(bus, phy_id, regnum, hi);
	if (ret < 0)
		dev_err_ratelimited(&bus->dev,
				    "failed to write qca8386 32bit hi register\n");

	return ret;
}

static int
qca8386_mii_read_lo(struct mii_bus *bus, int phy_id, u32 regnum, u32 *val)
{
	int ret;

	ret = bus->read(bus, phy_id, regnum);
	if (ret < 0)
		goto err;

	*val = ret & 0xffff;
	return 0;

err:
	dev_err_ratelimited(&bus->dev,
			    "failed to read qca8386 32bit lo register\n");
	*val = 0;

	return ret;
}

static int
qca8386_mii_read_hi(struct mii_bus *bus, int phy_id, u32 regnum, u32 *val)
{
	int ret;

	ret = bus->read(bus, phy_id, regnum);
	if (ret < 0)
		goto err;

	*val = ret << 16;
	return 0;

err:
	dev_err_ratelimited(&bus->dev,
			    "failed to read qca8386 32bit hi register\n");
	*val = 0;

	return ret;
}

static int
qca8386_mii_read32(struct mii_bus *bus, int phy_id, u32 regnum, u32 *val)
{
	u32 hi, lo;
	int ret;

	*val = 0;

	ret = qca8386_mii_read_lo(bus, phy_id, regnum, &lo);
	if (ret < 0)
		goto err;

	ret = qca8386_mii_read_hi(bus, phy_id,
				  regnum | QCA8386_MII_REG_UPPER_16, &hi);
	if (ret < 0)
		goto err;

	*val = lo | hi;

err:
	return ret;
}

static void
qca8386_mii_write32(struct mii_bus *bus, int phy_id, u32 regnum, u32 val)
{
	if (qca8386_mii_write_lo(bus, phy_id, regnum, val) < 0)
		return;

	qca8386_mii_write_hi(bus, phy_id,
			     regnum | QCA8386_MII_REG_UPPER_16, val);
}

static int
qca8386_set_page(struct qca8386_priv *priv, u16 page)
{
	struct mii_bus *bus = priv->bus;
	int ret;

	/* Always write the page - do NOT cache it.
	 *
	 * qca8k caches the current page to save an MDIO write, which is safe
	 * there because the switch owns its bus. Here the QCA8386's internal
	 * NSS clock controller (nsscc-qca8k) and the QCA8084 PHY package sit
	 * behind the SAME indirect window and write this very page register
	 * without updating our cache. A cached page therefore goes stale the
	 * moment nsscc touches the bus, and the next access would skip the
	 * page write and read/write the WRONG page.
	 */
	/* THE defining QCA8386 delta: page register is 0x0c, not 0. */
	ret = bus->write(bus, 0x18, QCA8386_MDIO_PAGE_REG, page);
	if (ret < 0) {
		dev_err_ratelimited(&bus->dev,
				    "failed to set qca8386 page\n");
		return ret;
	}

	usleep_range(1000, 2000);
	return 0;
}

static int
qca8386_read_mii(struct qca8386_priv *priv, u32 reg, u32 *val)
{
	struct mii_bus *bus = priv->bus;
	u16 r1, r2, page;
	int ret;

	qca8386_split_addr(reg, &r1, &r2, &page);

	mutex_lock_nested(&bus->mdio_lock, MDIO_MUTEX_NESTED);

	ret = qca8386_set_page(priv, page);
	if (ret < 0)
		goto exit;

	ret = qca8386_mii_read32(bus, 0x10 | r2, r1, val);

exit:
	mutex_unlock(&bus->mdio_lock);
	return ret;
}

static int
qca8386_write_mii(struct qca8386_priv *priv, u32 reg, u32 val)
{
	struct mii_bus *bus = priv->bus;
	u16 r1, r2, page;
	int ret;

	qca8386_split_addr(reg, &r1, &r2, &page);

	mutex_lock_nested(&bus->mdio_lock, MDIO_MUTEX_NESTED);

	ret = qca8386_set_page(priv, page);
	if (ret < 0)
		goto exit;

	qca8386_mii_write32(bus, 0x10 | r2, r1, val);

exit:
	mutex_unlock(&bus->mdio_lock);
	return ret;
}

static int
qca8386_regmap_update_bits_mii(struct qca8386_priv *priv, u32 reg,
			       u32 mask, u32 write_val)
{
	struct mii_bus *bus = priv->bus;
	u16 r1, r2, page;
	u32 val;
	int ret;

	qca8386_split_addr(reg, &r1, &r2, &page);

	mutex_lock_nested(&bus->mdio_lock, MDIO_MUTEX_NESTED);

	ret = qca8386_set_page(priv, page);
	if (ret < 0)
		goto exit;

	ret = qca8386_mii_read32(bus, 0x10 | r2, r1, &val);
	if (ret < 0)
		goto exit;

	val &= ~mask;
	val |= write_val;
	qca8386_mii_write32(bus, 0x10 | r2, r1, val);

exit:
	mutex_unlock(&bus->mdio_lock);

	return ret;
}

static int
qca8386_bulk_read(void *ctx, const void *reg_buf, size_t reg_len,
		  void *val_buf, size_t val_len)
{
	int i, count = val_len / sizeof(u32), ret;
	struct qca8386_priv *priv = ctx;
	u32 reg = *(u16 *)reg_buf;

	for (i = 0; i < count; i++, reg += sizeof(u32)) {
		ret = qca8386_read_mii(priv, reg, val_buf + i);
		if (ret < 0)
			return ret;
	}

	return 0;
}

static int
qca8386_bulk_gather_write(void *ctx, const void *reg_buf, size_t reg_len,
			  const void *val_buf, size_t val_len)
{
	int i, count = val_len / sizeof(u32), ret;
	struct qca8386_priv *priv = ctx;
	u32 reg = *(u16 *)reg_buf;
	u32 *val = (u32 *)val_buf;

	for (i = 0; i < count; i++, reg += sizeof(u32), val++) {
		ret = qca8386_write_mii(priv, reg, *val);
		if (ret < 0)
			return ret;
	}

	return 0;
}

static int
qca8386_bulk_write(void *ctx, const void *data, size_t bytes)
{
	return qca8386_bulk_gather_write(ctx, data, sizeof(u16),
					data + sizeof(u16), bytes - sizeof(u16));
}

static int
qca8386_regmap_update_bits(void *ctx, u32 reg, u32 mask, u32 write_val)
{
	struct qca8386_priv *priv = ctx;

	return qca8386_regmap_update_bits_mii(priv, reg, mask, write_val);
}

static const struct regmap_config qca8386_regmap_config = {
	.reg_bits = 16,
	.val_bits = 32,
	.reg_stride = 4,
	.max_register = QCA8386_MAX_REGISTER,
	.read = qca8386_bulk_read,
	.write = qca8386_bulk_write,
	.reg_update_bits = qca8386_regmap_update_bits,
	.disable_locking = true, /* locking handled by the read/write helpers */
	.cache_type = REGCACHE_NONE,
	.max_raw_read = 32,
	/* ATU regs suffer from a bug where some data is not correctly written;
	 * disable bulk write to correctly write ATU entries.
	 */
	.use_single_write = true,
};

/* ---- register helpers -------------------------------------------------- */

static int qca8386_read(struct qca8386_priv *priv, u32 reg, u32 *val)
{
	return regmap_read(priv->regmap, reg, val);
}

static int qca8386_write(struct qca8386_priv *priv, u32 reg, u32 val)
{
	return regmap_write(priv->regmap, reg, val);
}

static int qca8386_rmw(struct qca8386_priv *priv, u32 reg, u32 mask, u32 write_val)
{
	return regmap_update_bits(priv->regmap, reg, mask, write_val);
}

static int qca8386_read_switch_id(struct qca8386_priv *priv)
{
	u32 val;
	u8 id;
	int ret;

	if (!priv->info)
		return -ENODEV;

	ret = qca8386_read(priv, QCA8386_REG_MASK_CTRL, &val);
	if (ret < 0)
		return -ENODEV;

	id = QCA8386_MASK_CTRL_DEVICE_ID(val);
	if (id != priv->info->id) {
		dev_err(priv->dev,
			"Switch id detected %x but expected %x\n",
			id, priv->info->id);
		return -ENODEV;
	}

	priv->switch_id = id;
	priv->switch_revision = QCA8386_MASK_CTRL_REV_ID(val);

	dev_info(priv->dev, "%s: detected QCA8386 (id 0x%02x rev 0x%02x)\n",
		 priv->info->name, priv->switch_id, priv->switch_revision);

	return 0;
}

/* Retime a port's MAC datapath clocks for the negotiated link speed. The
 * vendor does this in mht_port_speed_clock_set() on every link change; the
 * RCGs pick their own parent from the requested rate, so we only ever set a
 * rate and never a parent.
 */
static void qca8386_port_clk_rate_set(struct qca8386_priv *priv, int port,
				      int speed)
{
	int idx = port * QCA8386_CLKS_PER_PORT;
	unsigned long rate;
	int ret;

	switch (speed) {
	case SPEED_2500:
		rate = QCA8386_CLK_RATE_2500M;
		break;
	case SPEED_1000:
		rate = QCA8386_CLK_RATE_1000M;
		break;
	case SPEED_100:
		rate = QCA8386_CLK_RATE_100M;
		break;
	case SPEED_10:
		rate = QCA8386_CLK_RATE_10M;
		break;
	default:
		return;
	}

	/* tx then rx - the DT order the clk_names table encodes. */
	ret = clk_set_rate(priv->clks[idx].clk, rate);
	if (ret)
		dev_warn(priv->dev, "port %d: tx clock -> %lu Hz failed: %d\n",
			 port, rate, ret);

	ret = clk_set_rate(priv->clks[idx + 1].clk, rate);
	if (ret)
		dev_warn(priv->dev, "port %d: rx clock -> %lu Hz failed: %d\n",
			 port, rate, ret);
}

/* The CPU port's tx clock (nss_cc_mac0_tx_clk_src) is re-parented from XO
 * onto UNIPHY1_TX at 2.5G, and an RCG cannot complete a source switch while
 * the new source is dead. UNIPHY1 is only brought up by the QCA8084 package
 * config_init (patch 0461), which runs when the user-port PHYs attach. DSA
 * resolves the CPU port's fixed link before it creates the user ports, so
 * retiming in its mac_link_up() trips "rcg didn't update its configuration"
 * in update_config(); the hardware then finishes the switch on its own once
 * UNIPHY1 starts.
 *
 * So the CPU port only records the speed until the first user port is
 * enabled. DSA calls port_enable() for a user port from ndo_open, after
 * phylink connected its PHY, i.e. after the package config_init. Nothing can
 * cross the CPU port before a user port is open, so no frame is lost.
 */
static void qca8386_cpu_port_clk_sync(struct qca8386_priv *priv, int speed,
				      bool uniphy1_up)
{
	mutex_lock(&priv->cpu_clk_lock);

	if (speed)
		priv->cpu_clk_speed = speed;
	if (uniphy1_up)
		priv->uniphy1_up = true;

	if (priv->uniphy1_up && priv->cpu_clk_speed) {
		qca8386_port_clk_rate_set(priv, QCA8386_CPU_PORT,
					  priv->cpu_clk_speed);
		priv->cpu_clk_speed = 0;
	}

	mutex_unlock(&priv->cpu_clk_lock);
}

static void qca8386_port_set_status(struct qca8386_priv *priv, int port, int enable)
{
	u32 mask = QCA8386_PORT_STATUS_TXMAC | QCA8386_PORT_STATUS_RXMAC;

	if (enable)
		qca8386_rmw(priv, QCA8386_REG_PORT_STATUS(port), 0, mask);
	else
		qca8386_rmw(priv, QCA8386_REG_PORT_STATUS(port), mask, 0);
}

/* ---- VLAN table --------------------------------------------------------
 *
 * Adapted from the mainline qca8k driver (drivers/net/dsa/qca/qca8k-common.c:
 * qca8k_busy_wait(), qca8k_vlan_access(), qca8k_vlan_add(), qca8k_vlan_del()
 * and the PVID part of qca8k_port_vlan_add()). Differences: a VID whose READ
 * comes back invalid starts as "no port is a member" instead of whatever
 * FUNC0 held, deleting from an invalid VID is a no-op, and the last-member
 * check covers the seven switch-core ports.
 *
 * Only tag_8021q uses this table (see the tag_8021q ops below). The bridge
 * VLAN ops (port_vlan_add/del/filtering) are deliberately not implemented:
 * DSA would call them on every bridge join even with the QCA tagger, and
 * this driver does not touch the VLAN table in that mode.
 *
 * Callers must not hold the MDIO bus lock: every register access takes it.
 * A whole VTU sequence runs under priv->reg_mutex.
 */

static int qca8386_busy_wait(struct qca8386_priv *priv, u32 reg, u32 mask)
{
	u32 val;

	return regmap_read_poll_timeout(priv->regmap, reg, val, !(val & mask), 0,
					QCA8386_BUSY_WAIT_TIMEOUT_MS * USEC_PER_MSEC);
}

static int qca8386_vlan_access(struct qca8386_priv *priv,
			       enum qca8386_vlan_cmd cmd, u16 vid)
{
	u32 reg;
	int ret;

	/* Set the command and VLAN index */
	reg = QCA8386_VTU_FUNC1_BUSY;
	reg |= cmd;
	reg |= FIELD_PREP(QCA8386_VTU_FUNC1_VID_MASK, vid);

	/* Write the function register triggering the table access */
	ret = qca8386_write(priv, QCA8386_REG_VTU_FUNC1, reg);
	if (ret)
		return ret;

	/* wait for completion */
	ret = qca8386_busy_wait(priv, QCA8386_REG_VTU_FUNC1, QCA8386_VTU_FUNC1_BUSY);
	if (ret)
		return ret;

	/* Check for table full violation when adding an entry */
	if (cmd == QCA8386_VLAN_LOAD) {
		ret = qca8386_read(priv, QCA8386_REG_VTU_FUNC1, &reg);
		if (ret < 0)
			return ret;
		if (reg & QCA8386_VTU_FUNC1_FULL)
			return -ENOMEM;
	}

	return 0;
}

static int qca8386_vlan_add(struct qca8386_priv *priv, u8 port, u16 vid,
			    bool untagged)
{
	u32 reg;
	int ret, i;

	/* VLAN 0 is treated as untagged while preserving the tag on egress. */
	if (vid == 0)
		return 0;

	mutex_lock(&priv->reg_mutex);
	ret = qca8386_vlan_access(priv, QCA8386_VLAN_READ, vid);
	if (ret < 0)
		goto out;

	ret = qca8386_read(priv, QCA8386_REG_VTU_FUNC0, &reg);
	if (ret < 0)
		goto out;

	if (!(reg & QCA8386_VTU_FUNC0_VALID)) {
		reg = 0;
		for (i = 0; i < QCA8386_VTU_PORTS; i++)
			reg |= QCA8386_VTU_FUNC0_EG_MODE_PORT(i, QCA8386_VTU_EG_MODE_NOT);
	}

	reg |= QCA8386_VTU_FUNC0_VALID | QCA8386_VTU_FUNC0_IVL_EN;
	reg &= ~QCA8386_VTU_FUNC0_EG_MODE_PORT_MASK(port);
	reg |= QCA8386_VTU_FUNC0_EG_MODE_PORT(port, untagged ?
					      QCA8386_VTU_EG_MODE_UNTAG :
					      QCA8386_VTU_EG_MODE_TAG);

	ret = qca8386_write(priv, QCA8386_REG_VTU_FUNC0, reg);
	if (ret)
		goto out;
	ret = qca8386_vlan_access(priv, QCA8386_VLAN_LOAD, vid);

out:
	mutex_unlock(&priv->reg_mutex);

	return ret;
}

static int qca8386_vlan_del(struct qca8386_priv *priv, u8 port, u16 vid)
{
	u32 reg, mask;
	int ret, i;
	bool del;

	if (vid == 0)
		return 0;

	mutex_lock(&priv->reg_mutex);
	ret = qca8386_vlan_access(priv, QCA8386_VLAN_READ, vid);
	if (ret < 0)
		goto out;

	ret = qca8386_read(priv, QCA8386_REG_VTU_FUNC0, &reg);
	if (ret < 0)
		goto out;

	if (!(reg & QCA8386_VTU_FUNC0_VALID))
		goto out;

	reg &= ~QCA8386_VTU_FUNC0_EG_MODE_PORT_MASK(port);
	reg |= QCA8386_VTU_FUNC0_EG_MODE_PORT(port, QCA8386_VTU_EG_MODE_NOT);

	/* Check if we're the last member to be removed */
	del = true;
	for (i = 0; i < QCA8386_VTU_PORTS; i++) {
		mask = QCA8386_VTU_FUNC0_EG_MODE_PORT(i, QCA8386_VTU_EG_MODE_NOT);

		if ((reg & mask) != mask) {
			del = false;
			break;
		}
	}

	if (del) {
		ret = qca8386_vlan_access(priv, QCA8386_VLAN_PURGE, vid);
	} else {
		ret = qca8386_write(priv, QCA8386_REG_VTU_FUNC0, reg);
		if (ret)
			goto out;
		ret = qca8386_vlan_access(priv, QCA8386_VLAN_LOAD, vid);
	}

out:
	mutex_unlock(&priv->reg_mutex);

	return ret;
}

/* Port default VID: ingress CVID/SVID and the default egress VID. */
static int qca8386_port_pvid_set(struct qca8386_priv *priv, int port, u16 vid)
{
	int ret;

	ret = qca8386_rmw(priv, QCA8386_EGRESS_VLAN(port),
			  QCA8386_EGREES_VLAN_PORT_MASK(port),
			  QCA8386_EGREES_VLAN_PORT(port, vid));
	if (ret)
		return ret;

	return qca8386_write(priv, QCA8386_REG_PORT_VLAN_CTRL0(port),
			     QCA8386_PORT_VLAN_CVID(vid) |
			     QCA8386_PORT_VLAN_SVID(vid));
}

/* tag_8021q VLANs. DSA calls these only while tag_8021q is registered on
 * this switch (ds->tag_8021q_ctx set), i.e. never with the QCA tagger.
 * User ports get the VID untagged and as PVID, the CPU port tagged.
 */
static int qca8386_tag_8021q_vlan_add(struct dsa_switch *ds, int port, u16 vid,
				      u16 flags)
{
	bool untagged = flags & BRIDGE_VLAN_INFO_UNTAGGED;
	bool pvid = flags & BRIDGE_VLAN_INFO_PVID;
	struct qca8386_priv *priv = ds->priv;
	int ret;

	ret = qca8386_vlan_add(priv, port, vid, untagged);
	if (ret) {
		dev_err(priv->dev, "failed to add VID %u to port %d: %d\n",
			vid, port, ret);
		return ret;
	}

	if (pvid)
		ret = qca8386_port_pvid_set(priv, port, vid);

	return ret;
}

static int qca8386_tag_8021q_vlan_del(struct dsa_switch *ds, int port, u16 vid)
{
	struct qca8386_priv *priv = ds->priv;
	int ret;

	ret = qca8386_vlan_del(priv, port, vid);
	if (ret)
		dev_err(priv->dev, "failed to delete VID %u from port %d: %d\n",
			vid, port, ret);

	return ret;
}

/* ---- Separate WAN link ---------------------------------------------------
 *
 * Boards like the Cudy WR11000 have a second 2.5G link between the switch
 * (port 5, SerDes UNIPHY0) and the SoC. With "qca,wan-ethernet" pointing to
 * the SoC MAC on that link, the user port "qca,wan-port" is not a DSA port.
 * The switch passes every frame between it and port 5 unchanged, without a
 * tag of its own, so for the SoC this MAC is a plain WAN port:
 *
 *	wan jack - PHY - switch port 1 <-> switch port 5 - SoC MAC
 *
 * The two ports are members of each other only, look up no VLAN and do not
 * learn. The SoC MAC owns the PHY of the jack ("phy-handle"), so link state
 * and ethtool work as usual. The link to the SoC always runs at 2.5G. The
 * switch buffers for slower speeds and sends pause frames to the SoC. This
 * driver follows the SoC MAC's netdevice to set the MAC of the jack.
 */

/* Default VID of both ports: not used by tag_8021q for one switch, and not
 * QCA8386_PORT_VID_DEF, to keep their lookups apart from the DSA ports.
 */
#define QCA8386_WAN_VID				4094

static u32 qca8386_wan_ports(struct qca8386_priv *priv)
{
	return priv->wan_np ? BIT(priv->wan_port) | BIT(QCA8386_WAN_UPLINK_PORT) : 0;
}

static bool qca8386_is_wan_port(struct qca8386_priv *priv, int port)
{
	return qca8386_wan_ports(priv) & BIT(port);
}

static int qca8386_wan_port_setup(struct qca8386_priv *priv, int port, int peer)
{
	int ret;

	qca8386_port_set_status(priv, port, 0);

	ret = qca8386_rmw(priv, QCA8386_REG_PORT_HDR_CTRL(port),
			  QCA8386_PORT_HDR_CTRL_RX_MASK | QCA8386_PORT_HDR_CTRL_TX_MASK, 0);
	ret = ret ?: qca8386_rmw(priv, QCA8386_EGRESS_VLAN(port),
				 QCA8386_EGREES_VLAN_PORT_MASK(port),
				 QCA8386_EGREES_VLAN_PORT(port, QCA8386_WAN_VID));
	ret = ret ?: qca8386_write(priv, QCA8386_REG_PORT_VLAN_CTRL0(port),
				   QCA8386_PORT_VLAN_CVID(QCA8386_WAN_VID) |
				   QCA8386_PORT_VLAN_SVID(QCA8386_WAN_VID));
	/* Edge port with TLS, as qca8386_qinq_on() sets the user ports: VLAN
	 * tags from the provider stay part of the frame.
	 */
	ret = ret ?: qca8386_rmw(priv, QCA8386_REG_PORT_VLAN_CTRL1(port),
				 QCA8386_PORT_VLAN_CTRL1_COREP_EN |
				 QCA8386_PORT_VLAN_CTRL1_TLS_EN |
				 QCA8386_PORT_VLAN_CTRL1_PROP_EN,
				 QCA8386_PORT_VLAN_CTRL1_TLS_EN);
	ret = ret ?: qca8386_rmw(priv, QCA8386_PORT_LOOKUP_CTRL(port),
				 QCA8386_PORT_LOOKUP_MEMBER |
				 QCA8386_PORT_LOOKUP_VLAN_MODE_MASK |
				 QCA8386_PORT_LOOKUP_STATE_MASK |
				 QCA8386_PORT_LOOKUP_LEARN,
				 BIT(peer) | QCA8386_PORT_LOOKUP_VLAN_MODE_NONE |
				 QCA8386_PORT_LOOKUP_STATE_FORWARD);

	return ret;
}

static int qca8386_wan_setup(struct qca8386_priv *priv)
{
	int ret;

	if (!priv->wan_np)
		return 0;

	if (!dsa_is_unused_port(priv->ds, priv->wan_port)) {
		dev_err(priv->dev, "port %u has its own SoC link and must not be a DSA port\n",
			priv->wan_port);
		return -EINVAL;
	}

	ret = qca8386_wan_port_setup(priv, priv->wan_port, QCA8386_WAN_UPLINK_PORT);
	ret = ret ?: qca8386_wan_port_setup(priv, QCA8386_WAN_UPLINK_PORT, priv->wan_port);
	ret = ret ?: clk_bulk_prepare_enable(QCA8386_CLKS_PER_PORT, priv->wan_clks);
	if (ret)
		return ret;

	dev_info(priv->dev, "port %u has its own SoC link (%pOF) through port %d\n",
		 priv->wan_port, priv->wan_np, QCA8386_WAN_UPLINK_PORT);

	return 0;
}

static void qca8386_wan_teardown(struct qca8386_priv *priv)
{
	if (priv->wan_np)
		clk_bulk_disable_unprepare(QCA8386_CLKS_PER_PORT, priv->wan_clks);
}

/* The clocks of port 5 can only move to UNIPHY0 when it is running, so this
 * waits until the SoC MAC has a link: its PHY is attached by then, and the
 * QCA8084 package init has brought UNIPHY0 up.
 */
static int qca8386_wan_uplink_clk_set(struct qca8386_priv *priv)
{
	struct clk_bulk_data *clks = priv->wan_clks;
	int i, ret;

	if (priv->wan_clk_set)
		return 0;

	for (i = 0; i < 2; i++) {
		/* The SerDes side can also be clocked from port 4, for the
		 * mode in which PHY 4 bypasses the switch. Use port 5.
		 */
		ret = clk_set_parent(clk_get_parent(clks[i + 2].clk),
				     clk_get_parent(clks[i].clk));
		ret = ret ?: clk_set_rate(clks[i].clk, QCA8386_CLK_RATE_2500M);
		if (ret) {
			dev_err(priv->dev, "port %d: setting clock %s failed: %d\n",
				QCA8386_WAN_UPLINK_PORT, clks[i].id, ret);
			return ret;
		}
	}
	priv->wan_clk_set = true;

	return 0;
}

/* Follow the link of the jack, as the SoC MAC's netdevice reports it. */
static void qca8386_wan_link_sync(struct qca8386_priv *priv, struct net_device *dev)
{
	struct phy_device *phydev = dev->phydev;
	bool tx_pause = false, rx_pause = false;
	int speed = 0, duplex = 0;
	bool up = false;
	u32 reg;

	ASSERT_RTNL();

	if (phydev && netif_running(dev) && netif_carrier_ok(dev)) {
		mutex_lock(&phydev->lock);
		up = phydev->link;
		speed = phydev->speed;
		duplex = phydev->duplex;
		if (duplex == DUPLEX_FULL)
			phy_get_pause(phydev, &tx_pause, &rx_pause);
		mutex_unlock(&phydev->lock);
	}

	if (!up || qca8386_wan_uplink_clk_set(priv)) {
		qca8386_port_set_status(priv, priv->wan_port, 0);
		qca8386_port_set_status(priv, QCA8386_WAN_UPLINK_PORT, 0);
		priv->wan_up = false;
		return;
	}

	switch (speed) {
	case SPEED_2500:
	case SPEED_1000:
		reg = QCA8386_PORT_STATUS_SPEED_1000;
		break;
	case SPEED_100:
		reg = QCA8386_PORT_STATUS_SPEED_100;
		break;
	default:
		reg = QCA8386_PORT_STATUS_SPEED_10;
		break;
	}
	if (duplex == DUPLEX_FULL)
		reg |= QCA8386_PORT_STATUS_DUPLEX;
	if (tx_pause)
		reg |= QCA8386_PORT_STATUS_TXFLOW;
	if (rx_pause)
		reg |= QCA8386_PORT_STATUS_RXFLOW;

	/* Stop the MAC while its clocks change */
	qca8386_port_set_status(priv, priv->wan_port, 0);
	qca8386_port_clk_rate_set(priv, priv->wan_port, speed);
	qca8386_write(priv, QCA8386_REG_PORT_STATUS(priv->wan_port),
		      reg | QCA8386_PORT_STATUS_TXMAC | QCA8386_PORT_STATUS_RXMAC);

	/* Fixed 2.5G link with flow control, as on the CPU port */
	qca8386_write(priv, QCA8386_REG_PORT_STATUS(QCA8386_WAN_UPLINK_PORT),
		      QCA8386_PORT_STATUS_SPEED_2500 | QCA8386_PORT_STATUS_DUPLEX |
		      QCA8386_PORT_STATUS_TXFLOW | QCA8386_PORT_STATUS_RXFLOW |
		      QCA8386_PORT_STATUS_TXMAC | QCA8386_PORT_STATUS_RXMAC);
	priv->wan_up = true;
	priv->wan_speed = speed;
}

static int qca8386_wan_event(struct notifier_block *nb, unsigned long event, void *ptr)
{
	struct qca8386_priv *priv = container_of(nb, struct qca8386_priv, wan_nb);
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);

	if (dev->dev.of_node != priv->wan_np)
		return NOTIFY_DONE;

	switch (event) {
	case NETDEV_UP:
	case NETDEV_CHANGE:
	case NETDEV_DOWN:
		qca8386_wan_link_sync(priv, dev);
		break;
	}

	return NOTIFY_DONE;
}

static void qca8386_wan_np_put(void *np)
{
	of_node_put(np);
}

static int qca8386_wan_probe(struct qca8386_priv *priv)
{
	struct device_node *np;
	int i, ret;

	np = of_parse_phandle(priv->dev->of_node, "qca,wan-ethernet", 0);
	if (!np)
		return 0;

	ret = devm_add_action_or_reset(priv->dev, qca8386_wan_np_put, np);
	if (ret)
		return ret;

	ret = of_property_read_u32(priv->dev->of_node, "qca,wan-port", &priv->wan_port);
	if (ret || priv->wan_port == QCA8386_CPU_PORT ||
	    priv->wan_port >= QCA8386_NUM_PORTS)
		return dev_err_probe(priv->dev, -EINVAL, "missing or invalid qca,wan-port\n");

	for (i = 0; i < QCA8386_CLKS_PER_PORT; i++)
		priv->wan_clks[i].id = qca8386_wan_clk_names[i];

	ret = devm_clk_bulk_get(priv->dev, QCA8386_CLKS_PER_PORT, priv->wan_clks);
	if (ret)
		return dev_err_probe(priv->dev, ret, "failed to get the port 5 clocks\n");

	priv->wan_np = np;

	return 0;
}

/* ---- DSA / phylink ops ------------------------------------------------- */

static enum dsa_tag_protocol
qca8386_get_tag_protocol(struct dsa_switch *ds, int port,
			 enum dsa_tag_protocol mp)
{
	struct qca8386_priv *priv = ds->priv;

	return priv->tag_proto;
}

/* ---- tagger switch: QCA header <-> tag_8021q ----------------------------
 *
 * The default stays the QCA header tagger; nothing below runs unless user
 * space writes "vsc73xx-8021q" to /sys/class/net/<conduit>/dsa/tagging
 * (DSA allows that only while the conduit and every user port are down).
 *
 * With tag_8021q the switch tags every frame towards the CPU with the PVID
 * of its ingress port (a per-port VID from tag_8021q, or the bridge VID for
 * ports in a VLAN-unaware bridge), and the CPU sends with the VID of the
 * target port. The switch therefore needs: the VLAN table filled by
 * tag_8021q, 802.1Q lookup in secure mode on every port so the VID decides
 * the destination, and no QCA header on the CPU port.
 *
 * Changing the tagger while a port is bridged is refused: the ports would
 * keep a VID the new tagger does not send with. VLAN-aware bridges are not
 * supported with tag_8021q.
 */

static int qca8386_cpu_hdr_set(struct qca8386_priv *priv, u32 mode)
{
	return qca8386_rmw(priv, QCA8386_REG_PORT_HDR_CTRL(QCA8386_CPU_PORT),
			   QCA8386_PORT_HDR_CTRL_RX_MASK | QCA8386_PORT_HDR_CTRL_TX_MASK,
			   FIELD_PREP(QCA8386_PORT_HDR_CTRL_RX_MASK, mode) |
			   FIELD_PREP(QCA8386_PORT_HDR_CTRL_TX_MASK, mode));
}

static int qca8386_lookup_vlan_mode_set(struct qca8386_priv *priv, u32 mode)
{
	struct dsa_port *dp;
	int ret;

	dsa_switch_for_each_available_port(dp, priv->ds) {
		ret = qca8386_rmw(priv, QCA8386_PORT_LOOKUP_CTRL(dp->index),
				  QCA8386_PORT_LOOKUP_VLAN_MODE_MASK, mode);
		if (ret)
			return ret;
	}

	return 0;
}

/* ---- QinQ mode under tag_8021q (tagged WAN) ------------------------------
 *
 * In the C-VLAN mode the lookup (secure 802.1Q mode, see above) takes the
 * VID of a tagged frame from its own tag. A frame from the WAN with a
 * customer tag (an ISP VLAN, wan.N) then has a VID tag_8021q never puts in
 * the VLAN table and is dropped at the WAN port (MIB "Filtered").
 *
 * QinQ mode: S-TPID 0x8100, the CPU port a core port, the user ports edge
 * ports. The lookup uses the S-VID: on an edge port the port's default
 * S-VID (the tag_8021q PVID, written as S-VID and C-VID by
 * qca8386_port_pvid_set()), on the core port the VID of the tag the CPU
 * and the PPE send (TPID 0x8100 = S-TPID), the same VIDs as before.
 *
 * What the switch does with the C-tag (measured on the BE6500):
 * - an edge port without TLS classifies an untagged frame as C-tagged
 *   with its default C-VID, and the core port sends it to the CPU with
 *   both tags, [S PVID][C PVID]; the tagger removes one. With TLS
 *   (transparent LAN service) the edge port takes every frame as it is:
 *   no C-tag is made up, a customer tag stays part of the frame, so the
 *   CPU gets [S PVID] or [S PVID][C customer];
 * - on the core port, without VLAN propagation and without TLS, frames
 *   from the CPU are filtered (their C-VID is the port default, 1, which
 *   is in no VLAN entry); with propagation they pass.
 * VLAN propagation on an edge port would carry customer C-tag fields
 * into the S-tag.
 *
 * On by default (qca8386.qinq=1, qinq_opts 0x21: TLS on the user ports
 * and the VLAN_TRANS egress filter bypass); qca8386.qinq=0 restores the
 * C-VLAN mode at run time. Both parameters are applied when written. Every register is read
 * back; on a failed write or a value that does not read back the switch
 * is put back into the C-VLAN mode with a warning.
 */
#define QCA8386_QINQ_USER_TLS		BIT(0)	/* TLS on the user ports */
#define QCA8386_QINQ_USER_PROP		BIT(1)	/* keep propagation on the user ports */
#define QCA8386_QINQ_CPU_TLS		BIT(2)	/* TLS on the CPU port */
#define QCA8386_QINQ_CPU_NOPROP		BIT(3)	/* propagation off on the CPU port */
#define QCA8386_QINQ_VID0		BIT(4)	/* VLAN entry VID 0, DSA ports unmodified */
#define QCA8386_QINQ_EG_BYPASS		BIT(5)	/* VLAN_TRANS egress filter bypass */
#define QCA8386_QINQ_OPTS		GENMASK(5, 0)

/* In the QinQ mode a user (edge) port sends only frames with its own
 * default S-VID: the CPU's frames to a bridged LAN port with the port's
 * standalone VID (software flowtable) are filtered at the CPU port
 * (measured). VLAN_TRANS (global) bit 1, the egress translation
 * filter bypass of the isisc layout, lifts this check (measured:
 * standalone-VID frames delivered, no Filtered).
 */
#define QCA8386_REG_VLAN_TRANS			0x418
#define   QCA8386_VLAN_TRANS_EG_FLTR_BYPASS	BIT(1)

static unsigned int qca8386_qinq = 1;
static unsigned int qca8386_qinq_opts = QCA8386_QINQ_USER_TLS | QCA8386_QINQ_EG_BYPASS;
/* qca8386.qinq_selfcheck, see qca8386_qinq_selfcheck_step() */
static unsigned int qca8386_qinq_selfcheck = 1;
static struct qca8386_priv *qca8386_qinq_priv;

static int qca8386_qinq_frame_size(struct qca8386_priv *priv, unsigned int tags)
{
	return qca8386_rmw(priv, QCA8386_REG_MAX_FRAME_SIZE, QCA8386_MAX_FRAME_SIZE_MTU,
			   FIELD_GET(QCA8386_MAX_FRAME_SIZE_MTU, priv->max_frame_qca) +
			   tags * VLAN_HLEN);
}

/* VLAN entry VID 0 with every DSA port "unmodified", or none. */
static int qca8386_qinq_vid0(struct qca8386_priv *priv, bool add)
{
	struct dsa_port *dp;
	u32 reg = 0, val;
	int ret, i;

	for (i = 0; i < QCA8386_VTU_PORTS; i++)
		reg |= QCA8386_VTU_FUNC0_EG_MODE_PORT(i, QCA8386_VTU_EG_MODE_NOT);
	dsa_switch_for_each_available_port(dp, priv->ds) {
		reg &= ~QCA8386_VTU_FUNC0_EG_MODE_PORT_MASK(dp->index);
		reg |= QCA8386_VTU_FUNC0_EG_MODE_PORT(dp->index, QCA8386_VTU_EG_MODE_UNMOD);
	}
	reg |= QCA8386_VTU_FUNC0_VALID | QCA8386_VTU_FUNC0_IVL_EN;

	mutex_lock(&priv->reg_mutex);
	if (!add) {
		ret = qca8386_vlan_access(priv, QCA8386_VLAN_PURGE, 0);
		goto out;
	}

	ret = qca8386_write(priv, QCA8386_REG_VTU_FUNC0, reg);
	ret = ret ?: qca8386_vlan_access(priv, QCA8386_VLAN_LOAD, 0);
	ret = ret ?: qca8386_vlan_access(priv, QCA8386_VLAN_READ, 0);
	ret = ret ?: qca8386_read(priv, QCA8386_REG_VTU_FUNC0, &val);
	if (!ret && val != reg) {
		dev_warn(priv->dev, "QinQ: VLAN 0 entry reads 0x%08x, wrote 0x%08x\n",
			 val, reg);
		ret = -EIO;
	}
out:
	mutex_unlock(&priv->reg_mutex);

	return ret;
}

/* Undo qca8386_qinq_on(), whether it completed or not. */
static int qca8386_qinq_off(struct qca8386_priv *priv)
{
	struct dsa_port *dp;
	int ret, err;

	if (!priv->qinq_on)
		return 0;

	err = qca8386_write(priv, QCA8386_REG_SERVICE_TAG, priv->qinq_svc_tag);
	dsa_switch_for_each_available_port(dp, priv->ds) {
		ret = qca8386_write(priv, QCA8386_REG_PORT_VLAN_CTRL1(dp->index),
				    priv->qinq_vlan1[dp->index]);
		err = err ?: ret;
	}
	if (priv->qinq_vid0) {
		ret = qca8386_qinq_vid0(priv, false);
		err = err ?: ret;
		priv->qinq_vid0 = false;
	}
	if (priv->qinq_trans) {
		ret = qca8386_write(priv, QCA8386_REG_VLAN_TRANS, priv->qinq_vlan_trans);
		err = err ?: ret;
		priv->qinq_trans = false;
	}
	ret = qca8386_qinq_frame_size(priv, 1);
	err = err ?: ret;

	priv->qinq_on = false;

	return err;
}

static int qca8386_qinq_write_check(struct qca8386_priv *priv, u32 reg, u32 want)
{
	u32 val;
	int ret;

	ret = qca8386_write(priv, reg, want);
	if (ret)
		return ret;

	ret = qca8386_read(priv, reg, &val);
	if (ret)
		return ret;

	if (val != want) {
		dev_warn(priv->dev, "QinQ: register 0x%03x reads 0x%08x, wrote 0x%08x\n",
			 reg, val, want);
		return -EIO;
	}

	return 0;
}

static int qca8386_qinq_on(struct qca8386_priv *priv, unsigned int opts, u32 *where)
{
	struct dsa_port *dp;
	u32 want, val;
	int ret;

	*where = QCA8386_REG_SERVICE_TAG;
	ret = qca8386_read(priv, QCA8386_REG_SERVICE_TAG, &priv->qinq_svc_tag);
	if (ret)
		return ret;

	dsa_switch_for_each_available_port(dp, priv->ds) {
		*where = QCA8386_REG_PORT_VLAN_CTRL1(dp->index);
		ret = qca8386_read(priv, QCA8386_REG_PORT_VLAN_CTRL1(dp->index),
				   &priv->qinq_vlan1[dp->index]);
		if (ret)
			return ret;
	}

	/* From here on qca8386_qinq_off() puts everything back. */
	priv->qinq_on = true;

	/* A customer tag adds a second tag on the CPU port. */
	*where = QCA8386_REG_MAX_FRAME_SIZE;
	ret = qca8386_qinq_frame_size(priv, 2);
	ret = ret ?: qca8386_read(priv, QCA8386_REG_MAX_FRAME_SIZE, &val);
	if (ret)
		return ret;
	if (FIELD_GET(QCA8386_MAX_FRAME_SIZE_MTU, val) !=
	    FIELD_GET(QCA8386_MAX_FRAME_SIZE_MTU, priv->max_frame_qca) + 2 * VLAN_HLEN)
		return -EIO;

	if (opts & QCA8386_QINQ_VID0) {
		*where = QCA8386_REG_VTU_FUNC0;
		priv->qinq_vid0 = true;
		ret = qca8386_qinq_vid0(priv, true);
		if (ret)
			return ret;
	}

	dsa_switch_for_each_available_port(dp, priv->ds) {
		bool cpu = dsa_port_is_cpu(dp);
		bool tls = opts & (cpu ? QCA8386_QINQ_CPU_TLS : QCA8386_QINQ_USER_TLS);
		bool prop = cpu ? !(opts & QCA8386_QINQ_CPU_NOPROP) :
				  !!(opts & QCA8386_QINQ_USER_PROP);

		want = priv->qinq_vlan1[dp->index] &
		       ~(QCA8386_PORT_VLAN_CTRL1_COREP_EN | QCA8386_PORT_VLAN_CTRL1_TLS_EN);
		if (cpu)
			want |= QCA8386_PORT_VLAN_CTRL1_COREP_EN;
		if (tls)
			want |= QCA8386_PORT_VLAN_CTRL1_TLS_EN;
		/* Propagation: as the chip has it, or off. */
		if (!prop)
			want &= ~QCA8386_PORT_VLAN_CTRL1_PROP_EN;
		*where = QCA8386_REG_PORT_VLAN_CTRL1(dp->index);
		ret = qca8386_qinq_write_check(priv, *where, want);
		if (ret)
			return ret;
	}

	if (opts & QCA8386_QINQ_EG_BYPASS) {
		*where = QCA8386_REG_VLAN_TRANS;
		ret = qca8386_read(priv, QCA8386_REG_VLAN_TRANS, &priv->qinq_vlan_trans);
		if (ret)
			return ret;
		priv->qinq_trans = true;
		ret = qca8386_qinq_write_check(priv, QCA8386_REG_VLAN_TRANS,
					       priv->qinq_vlan_trans |
					       QCA8386_VLAN_TRANS_EG_FLTR_BYPASS);
		if (ret)
			return ret;
	}

	/* The mode switch itself last, with the S-TPID in the same write. */
	want = priv->qinq_svc_tag & ~(QCA8386_SERVICE_TAG_STAG_MODE | QCA8386_SERVICE_TAG_TPID);
	want |= QCA8386_SERVICE_TAG_STAG_MODE |
		FIELD_PREP(QCA8386_SERVICE_TAG_TPID, ETH_P_8021Q);
	*where = QCA8386_REG_SERVICE_TAG;

	ret = qca8386_qinq_write_check(priv, QCA8386_REG_SERVICE_TAG, want);
	if (ret)
		return ret;

	return 0;
}

/* Set what qca8386.qinq and qca8386.qinq_opts ask for. Only while
 * tag_8021q is in use; never fails the caller: on error the switch stays
 * in the C-VLAN mode.
 */
static void qca8386_qinq_apply(struct qca8386_priv *priv, unsigned int mode,
			       unsigned int opts)
{
	u32 where = 0;
	int ret, err;

	ret = qca8386_qinq_off(priv);
	if (ret) {
		dev_warn(priv->dev, "QinQ: restoring the C-VLAN mode failed: %d\n", ret);
		snprintf(priv->qinq_state, sizeof(priv->qinq_state),
			 "unknown: restoring the C-VLAN mode failed (%d)", ret);
		return;
	}

	if (!mode) {
		snprintf(priv->qinq_state, sizeof(priv->qinq_state),
			 "off (qinq=0): C-VLAN mode, tagged WAN receive not possible");
		dev_info(priv->dev, "QinQ mode off\n");
		return;
	}

	ret = qca8386_qinq_on(priv, opts, &where);
	if (ret) {
		err = qca8386_qinq_off(priv);
		dev_warn(priv->dev,
			 "QinQ mode not set (register 0x%03x: %d)%s; staying in the C-VLAN mode, a tagged WAN (wan.N) receives nothing\n",
			 where, ret, err ? ", and restoring failed" : "");
		snprintf(priv->qinq_state, sizeof(priv->qinq_state),
			 "off: setting register 0x%03x failed (%d)%s", where, ret,
			 err ? ", restore failed" : "");
		return;
	}

	snprintf(priv->qinq_state, sizeof(priv->qinq_state),
		 "on (qinq=1 qinq_opts=0x%02x): S-TPID 0x8100, port 0 core, user ports edge",
		 opts);
	dev_info(priv->dev, "QinQ mode on: S-TPID 0x8100, port 0 core, user ports edge, opts 0x%02x\n",
		 opts);
}

static int qca8386_qinq_param_set(const char *val, const struct kernel_param *kp)
{
	unsigned int *store = kp->arg, max, v;
	struct qca8386_priv *priv;
	int ret;

	ret = kstrtouint(val, 0, &v);
	if (ret)
		return ret;
	max = store == &qca8386_qinq ? 1 : QCA8386_QINQ_OPTS;
	if (v > max)
		return -EINVAL;

	/* On the kernel command line, before the switch exists. */
	if (!READ_ONCE(qca8386_qinq_priv)) {
		WRITE_ONCE(*store, v);
		return 0;
	}

	/* The tagger changes under RTNL too. */
	rtnl_lock();
	WRITE_ONCE(*store, v);
	priv = qca8386_qinq_priv;
	if (priv && priv->tag_proto == DSA_TAG_PROTO_VSC73XX_8021Q)
		qca8386_qinq_apply(priv, qca8386_qinq, qca8386_qinq_opts);
	rtnl_unlock();

	return 0;
}

static int qca8386_qinq_param_get(char *buf, const struct kernel_param *kp)
{
	unsigned int v = *(unsigned int *)kp->arg;

	return sysfs_emit(buf, kp->arg == &qca8386_qinq ? "%u\n" : "0x%02x\n", v);
}

static const struct kernel_param_ops qca8386_qinq_ops = {
	.set = qca8386_qinq_param_set,
	.get = qca8386_qinq_param_get,
};
module_param_cb(qinq, &qca8386_qinq_ops, &qca8386_qinq, 0644);
MODULE_PARM_DESC(qinq,
		 "Under tag_8021q: 1 QinQ mode for a tagged WAN (default), 0 C-VLAN mode; applied when written");
module_param_cb(qinq_opts, &qca8386_qinq_ops, &qca8386_qinq_opts, 0644);
MODULE_PARM_DESC(qinq_opts,
		 "QinQ register choices: 0x01 TLS on user ports, 0x02 keep propagation on user ports, 0x04 TLS on the CPU port, 0x08 propagation off on the CPU port, 0x10 VLAN 0 entry, 0x20 VLAN_TRANS egress filter bypass (default 0x21); applied when written");

static int qca8386_tag_8021q_enable(struct qca8386_priv *priv)
{
	struct dsa_switch *ds = priv->ds;
	struct dsa_port *dp;
	u32 ports, val;
	int ret;

	/* Without bridge numbers DSA gives every bridge num 0, and tag_8021q
	 * then uses VID 3072 for it, which decodes as "port 0" (the CPU port)
	 * on receive. tag_8021q has VIDs for up to seven VLAN-unaware
	 * bridges. Only set while tag_8021q is in use: the QCA tagger keeps
	 * the old numbering. No port is bridged here (checked by the caller),
	 * so no bridge has a number yet.
	 */
	ds->max_num_bridges = DSA_TAG_8021Q_MAX_NUM_BRIDGES;

	ret = dsa_tag_8021q_register(ds, htons(ETH_P_8021Q));
	if (ret) {
		ds->max_num_bridges = 0;
		return ret;
	}

	ret = qca8386_lookup_vlan_mode_set(priv, QCA8386_PORT_LOOKUP_VLAN_MODE_SECURE);
	if (ret)
		goto err_lookup;

	ret = qca8386_cpu_hdr_set(priv, QCA8386_PORT_HDR_CTRL_NONE);
	if (ret)
		goto err_lookup;

	/* setup() floods unknown unicast/multicast and broadcast to the CPU
	 * port only. That is enough with the QCA header, where the CPU names
	 * the egress ports of every frame it sends. With tag_8021q a frame
	 * from the CPU goes through the normal lookup, so a broadcast (DHCP,
	 * ARP) or a frame to a not yet learned address from the CPU port
	 * could only flood back to the CPU port and was dropped. Flood to
	 * every DSA port; the VLAN table (secure mode) and the port lookup
	 * member masks still bound each flood to the ports of its VID.
	 * IGMP/MLD stay CPU only.
	 */
	ret = qca8386_read(priv, QCA8386_REG_GLOBAL_FW_CTRL1, &priv->fw_ctrl1_qca);
	if (ret)
		goto err_hdr;

	ports = 0;
	dsa_switch_for_each_available_port(dp, ds)
		ports |= BIT(dp->index);
	ports |= qca8386_wan_ports(priv);

	val = priv->fw_ctrl1_qca;
	val &= ~(QCA8386_FW_CTRL1_BC_DP_MASK | QCA8386_FW_CTRL1_MC_DP_MASK |
		 QCA8386_FW_CTRL1_UC_DP_MASK);
	val |= FIELD_PREP(QCA8386_FW_CTRL1_BC_DP_MASK, ports) |
	       FIELD_PREP(QCA8386_FW_CTRL1_MC_DP_MASK, ports) |
	       FIELD_PREP(QCA8386_FW_CTRL1_UC_DP_MASK, ports);
	ret = qca8386_write(priv, QCA8386_REG_GLOBAL_FW_CTRL1, val);
	if (ret)
		goto err_hdr;

	/* Every frame on the CPU port now carries a 4-byte 802.1Q tag, so a
	 * full-size frame is 1522 bytes there. Whether the switch adds room
	 * for a tag to MAX_FRAME_SIZE (0x5ee = 1518 out of reset) is not
	 * known; raise the limit by VLAN_HLEN. It only ever grows.
	 */
	ret = qca8386_read(priv, QCA8386_REG_MAX_FRAME_SIZE, &priv->max_frame_qca);
	if (ret)
		goto err_flood;

	ret = qca8386_rmw(priv, QCA8386_REG_MAX_FRAME_SIZE, QCA8386_MAX_FRAME_SIZE_MTU,
			  FIELD_GET(QCA8386_MAX_FRAME_SIZE_MTU, priv->max_frame_qca) + VLAN_HLEN);
	if (ret)
		goto err_flood;

	/* Last, and never a reason to refuse tag_8021q: a failure leaves the
	 * C-VLAN mode set up above.
	 */
	qca8386_qinq_apply(priv, READ_ONCE(qca8386_qinq), READ_ONCE(qca8386_qinq_opts));

	return 0;

err_flood:
	qca8386_write(priv, QCA8386_REG_GLOBAL_FW_CTRL1, priv->fw_ctrl1_qca);
err_hdr:
	qca8386_cpu_hdr_set(priv, QCA8386_PORT_HDR_CTRL_ALL);
err_lookup:
	qca8386_lookup_vlan_mode_set(priv, QCA8386_PORT_LOOKUP_VLAN_MODE_NONE);
	dsa_tag_8021q_unregister(ds);
	ds->max_num_bridges = 0;
	return ret;
}

static void qca8386_tag_8021q_disable(struct qca8386_priv *priv)
{
	struct dsa_switch *ds = priv->ds;
	struct dsa_port *dp;
	int ret;

	ret = qca8386_qinq_off(priv);
	priv->qinq_state[0] = '\0';
	ret |= qca8386_write(priv, QCA8386_REG_MAX_FRAME_SIZE, priv->max_frame_qca);
	ret |= qca8386_write(priv, QCA8386_REG_GLOBAL_FW_CTRL1, priv->fw_ctrl1_qca);
	ret |= qca8386_cpu_hdr_set(priv, QCA8386_PORT_HDR_CTRL_ALL);
	ret |= qca8386_lookup_vlan_mode_set(priv, QCA8386_PORT_LOOKUP_VLAN_MODE_NONE);

	dsa_tag_8021q_unregister(ds);
	ds->max_num_bridges = 0;

	/* Back to the PVID setup() gives every user port. */
	dsa_switch_for_each_user_port(dp, ds)
		ret |= qca8386_port_pvid_set(priv, dp->index, QCA8386_PORT_VID_DEF);

	mutex_lock(&priv->reg_mutex);
	ret |= qca8386_vlan_access(priv, QCA8386_VLAN_FLUSH, 0);
	mutex_unlock(&priv->reg_mutex);

	if (ret)
		dev_err(priv->dev, "restoring the QCA tagger setup failed\n");
}

static int qca8386_change_tag_protocol(struct dsa_switch *ds,
				       enum dsa_tag_protocol proto)
{
	struct qca8386_priv *priv = ds->priv;
	struct dsa_port *dp;
	int ret;

	if (proto != DSA_TAG_PROTO_QCA && proto != DSA_TAG_PROTO_VSC73XX_8021Q)
		return -EPROTONOSUPPORT;

	if (proto == priv->tag_proto)
		return 0;

	dsa_switch_for_each_user_port(dp, ds) {
		if (dsa_port_bridge_dev_get(dp)) {
			dev_err(priv->dev,
				"port %d is bridged: take it out of the bridge before changing the tagger\n",
				dp->index);
			return -EBUSY;
		}
	}

	if (proto == DSA_TAG_PROTO_VSC73XX_8021Q) {
		ret = qca8386_tag_8021q_enable(priv);
		if (ret) {
			dev_err(priv->dev, "switching to tag_8021q failed: %d\n", ret);
			return ret;
		}
	} else {
		qca8386_tag_8021q_disable(priv);
	}

	priv->tag_proto = proto;
	dev_info(priv->dev, "tagger: %s\n",
		 proto == DSA_TAG_PROTO_QCA ? "qca" : "vsc73xx-8021q");

	return 0;
}

/* ---- port counters of the netdevices -------------------------------------
 *
 * Frames forwarded by the PPE or by the switch itself never reach the CPU, so
 * the software counters of a user port miss them. Take the counters of the
 * switch instead. ndo_get_stats64() must not sleep and MDIO does, so a work
 * reads them once a second for the ports with a link, and once more after the
 * link went down.
 *
 * Only the low word of the byte counters is read: the two words cannot be read
 * at once. It wraps after 13 s at 2.5 Gbit/s.
 */
static const u8 qca8386_stat_regs[QCA8386_NUM_STATS] = {
	[QCA8386_STAT_RX_BYTES]		= 0x3c,
	[QCA8386_STAT_TX_BYTES]		= 0x84,
	[QCA8386_STAT_RX_UNICAST]	= 0xa8,
	[QCA8386_STAT_RX_MULTI]		= 0x08,
	[QCA8386_STAT_RX_BROAD]		= 0x00,
	[QCA8386_STAT_RX_FCS_ERR]	= 0x0c,
	[QCA8386_STAT_TX_UNICAST]	= 0xac,
	[QCA8386_STAT_TX_MULTI]		= 0x5c,
	[QCA8386_STAT_TX_BROAD]		= 0x54,
};

static void qca8386_stats_update(struct qca8386_priv *priv, int port, bool count)
{
	struct qca8386_port_stats *st = &priv->stats[port];
	u32 val[QCA8386_NUM_STATS];
	int i;

	for (i = 0; i < QCA8386_NUM_STATS; i++)
		if (qca8386_read(priv, QCA8386_PORT_MIB_COUNTER(port) + qca8386_stat_regs[i],
				 &val[i]))
			return;

	spin_lock_bh(&priv->stats_lock);
	for (i = 0; i < QCA8386_NUM_STATS; i++) {
		if (count)
			st->sum[i] += (u32)(val[i] - st->last[i]);
		st->last[i] = val[i];
	}
	spin_unlock_bh(&priv->stats_lock);
}

static void qca8386_stats_work(struct work_struct *work)
{
	struct qca8386_priv *priv = container_of(to_delayed_work(work), struct qca8386_priv,
						 stats_work);
	unsigned long link = READ_ONCE(priv->stats_link);
	unsigned long ports = link | priv->stats_polled;
	int port;

	for_each_set_bit(port, &ports, QCA8386_NUM_PORTS)
		qca8386_stats_update(priv, port, true);
	priv->stats_polled = link;

	schedule_delayed_work(&priv->stats_work, HZ);
}

static void qca8386_get_stats64(struct dsa_switch *ds, int port,
				struct rtnl_link_stats64 *s)
{
	struct qca8386_priv *priv = ds->priv;
	u64 c[QCA8386_NUM_STATS];

	spin_lock_bh(&priv->stats_lock);
	memcpy(c, priv->stats[port].sum, sizeof(c));
	spin_unlock_bh(&priv->stats_lock);

	s->multicast = c[QCA8386_STAT_RX_MULTI];
	s->rx_packets = c[QCA8386_STAT_RX_UNICAST] + c[QCA8386_STAT_RX_MULTI] +
			c[QCA8386_STAT_RX_BROAD];
	s->tx_packets = c[QCA8386_STAT_TX_UNICAST] + c[QCA8386_STAT_TX_MULTI] +
			c[QCA8386_STAT_TX_BROAD];
	/* The switch counts the FCS, netdevices do not */
	s->rx_bytes = c[QCA8386_STAT_RX_BYTES] -
		      min(c[QCA8386_STAT_RX_BYTES], s->rx_packets * ETH_FCS_LEN);
	s->tx_bytes = c[QCA8386_STAT_TX_BYTES] -
		      min(c[QCA8386_STAT_TX_BYTES], s->tx_packets * ETH_FCS_LEN);
	s->rx_crc_errors = c[QCA8386_STAT_RX_FCS_ERR];
	s->rx_errors = s->rx_crc_errors;
}

static int qca8386_setup(struct dsa_switch *ds)
{
	struct qca8386_priv *priv = ds->priv;
	struct dsa_port *dp;
	u32 val, flood;
	int ret, i;

	/* Everything below this point is a write into the switch core, and the
	 * core is still held in reset at this stage: its registers read back 0
	 * and writes are silently dropped (the MDIO window itself works - the
	 * chip ID register reads correctly). The vendor SSDK pulses the switch
	 * core and every MAC reset in qca_mht_switch_reset(), immediately after
	 * the SerDes/interface-mode init and immediately before
	 * qca_switch_init(). Same sequence, same place.
	 */
	ret = reset_control_bulk_reset(QCA8386_NUM_RESETS, priv->resets);
	if (ret) {
		dev_err(priv->dev, "failed to reset switch core: %d\n", ret);
		return ret;
	}

	/* The core needs a moment before it answers on the register bus. */
	usleep_range(1000, 2000);

	/* Ungate the datapath. Nothing else in the tree consumes these, so
	 * without this clk_disable_unused() switches them off again shortly
	 * after boot and no frame ever moves.
	 */
	ret = clk_bulk_prepare_enable(QCA8386_NUM_CLKS, priv->clks);
	if (ret) {
		dev_err(priv->dev, "failed to enable port clocks: %d\n", ret);
		return ret;
	}

	/* Enable the CPU port. */
	ret = qca8386_rmw(priv, QCA8386_REG_GLOBAL_FW_CTRL0,
			  QCA8386_GLOBAL_FW_CTRL0_CPU_PORT_EN,
			  QCA8386_GLOBAL_FW_CTRL0_CPU_PORT_EN);
	if (ret)
		goto err_clk_disable;

	/* QCA header mode (tx+rx) on the CPU port so DSA tagging works. */
	ret = qca8386_rmw(priv, QCA8386_REG_PORT_HDR_CTRL(QCA8386_CPU_PORT),
			  QCA8386_PORT_HDR_CTRL_RX_MASK | QCA8386_PORT_HDR_CTRL_TX_MASK,
			  FIELD_PREP(QCA8386_PORT_HDR_CTRL_RX_MASK, QCA8386_PORT_HDR_CTRL_ALL) |
			  FIELD_PREP(QCA8386_PORT_HDR_CTRL_TX_MASK, QCA8386_PORT_HDR_CTRL_ALL));
	if (ret)
		goto err_clk_disable;

	/* Start from a clean slate: no port forwards anywhere, and every user
	 * port's MAC is off until DSA enables it.
	 */
	dsa_switch_for_each_port(dp, ds) {
		ret = qca8386_rmw(priv, QCA8386_PORT_LOOKUP_CTRL(dp->index),
				  QCA8386_PORT_LOOKUP_MEMBER, 0);
		if (ret)
			goto err_clk_disable;
	}

	dsa_switch_for_each_user_port(dp, ds)
		qca8386_port_set_status(priv, dp->index, 0);

	/* Port 6 of the switch core is not used, and port 5 (the second SoC
	 * uplink) only with a separate WAN link. Out of reset
	 * port 5 is in forwarding state with learning on and every other port
	 * in its member mask. Take them out of the fabric: no members, STP
	 * state disabled, no learning, MAC off.
	 */
	for (i = QCA8386_NUM_PORTS; i < QCA8386_CORE_PORTS; i++) {
		if (qca8386_is_wan_port(priv, i))
			continue;

		ret = qca8386_rmw(priv, QCA8386_PORT_LOOKUP_CTRL(i),
				  QCA8386_PORT_LOOKUP_MEMBER |
				  QCA8386_PORT_LOOKUP_STATE_MASK |
				  QCA8386_PORT_LOOKUP_LEARN,
				  QCA8386_PORT_LOOKUP_STATE_DISABLED);
		if (ret)
			goto err_clk_disable;

		qca8386_port_set_status(priv, i, 0);
	}

	/* Flood unknown unicast/multicast/broadcast/IGMP to the CPU port, and
	 * between the two ports of a separate WAN link.
	 */
	flood = dsa_cpu_ports(ds) | qca8386_wan_ports(priv);
	ret = qca8386_write(priv, QCA8386_REG_GLOBAL_FW_CTRL1,
			    FIELD_PREP(QCA8386_FW_CTRL1_IGMP_DP_MASK, flood) |
			    FIELD_PREP(QCA8386_FW_CTRL1_BC_DP_MASK, flood) |
			    FIELD_PREP(QCA8386_FW_CTRL1_MC_DP_MASK, flood) |
			    FIELD_PREP(QCA8386_FW_CTRL1_UC_DP_MASK, flood));
	if (ret)
		goto err_clk_disable;

	/* Standalone user ports: each one talks only to the CPU port, and the
	 * CPU port is a member of each of them. Also give every port a default
	 * egress VID so port-based VLAN behaves.
	 */
	dsa_switch_for_each_user_port(dp, ds) {
		u8 port = dp->index, cpu_port = dp->cpu_dp->index;

		ret = qca8386_rmw(priv, QCA8386_PORT_LOOKUP_CTRL(port),
				  QCA8386_PORT_LOOKUP_MEMBER, BIT(cpu_port));
		if (ret)
			goto err_clk_disable;

		ret = qca8386_rmw(priv, QCA8386_PORT_LOOKUP_CTRL(cpu_port),
				  BIT(port), BIT(port));
		if (ret)
			goto err_clk_disable;

		ret = qca8386_rmw(priv, QCA8386_EGRESS_VLAN(port),
				  QCA8386_EGREES_VLAN_PORT_MASK(port),
				  QCA8386_EGREES_VLAN_PORT(port, QCA8386_PORT_VID_DEF));
		if (ret)
			goto err_clk_disable;

		ret = qca8386_write(priv, QCA8386_REG_PORT_VLAN_CTRL0(port),
				    QCA8386_PORT_VLAN_CVID(QCA8386_PORT_VID_DEF) |
				    QCA8386_PORT_VLAN_SVID(QCA8386_PORT_VID_DEF));
		if (ret)
			goto err_clk_disable;
	}

	ret = qca8386_wan_setup(priv);
	if (ret)
		goto err_clk_disable;

	/* MIB counters for ethtool -S and the netdevices, kept across CPU
	 * reads. A failure here does not stop the switch.
	 */
	ret = qca8386_rmw(priv, QCA8386_REG_MIB, QCA8386_MIB_CPU_KEEP,
			  QCA8386_MIB_CPU_KEEP);
	if (!ret)
		ret = qca8386_rmw(priv, QCA8386_REG_MODULE_EN,
				  QCA8386_MODULE_EN_MIB, QCA8386_MODULE_EN_MIB);
	if (ret)
		dev_warn(priv->dev, "failed to enable MIB counters: %d\n", ret);

	/* Read one of the registers we just wrote straight back. Before the
	 * switch-core reset this read returned 0 no matter what we wrote, so it
	 * is the cheapest proof in dmesg that the core is actually alive.
	 */
	ret = qca8386_read(priv, QCA8386_REG_GLOBAL_FW_CTRL0, &val);
	if (ret)
		goto err_wan;

	dev_info(priv->dev,
		 "qca8386 setup complete (CPU port + %d user ports), FW_CTRL0=0x%08x\n",
		 QCA8386_NUM_PORTS - 1, val);

	if (!val)
		dev_warn(priv->dev,
			 "switch core still reads back zero - core may be held in reset\n");

	dsa_switch_for_each_user_port(dp, ds)
		qca8386_stats_update(priv, dp->index, false);
	schedule_delayed_work(&priv->stats_work, HZ);

	return 0;

err_wan:
	qca8386_wan_teardown(priv);
err_clk_disable:
	clk_bulk_disable_unprepare(QCA8386_NUM_CLKS, priv->clks);

	return ret;
}

/* Bridge offload.
 *
 * Without this the switch never learns that lan1..lanN are bridged: setup()
 * leaves every user port a member of the CPU port only, so LAN-to-LAN frames
 * are punted to the CPU, bridged in software and punted back - crossing the
 * 2.5G conduit twice and capping port-to-port throughput at whatever the A53
 * can forward. Joining the ports in the switch's own port-member mask keeps
 * that traffic entirely inside the switch fabric.
 */
static int qca8386_update_port_member(struct qca8386_priv *priv, int port,
				      const struct net_device *bridge_dev,
				      bool join)
{
	struct dsa_port *dp = dsa_to_port(priv->ds, port), *other_dp;
	u32 port_mask = BIT(dp->cpu_dp->index);
	int i, ret;

	for (i = 0; i < QCA8386_NUM_PORTS; i++) {
		if (i == port || dsa_is_cpu_port(priv->ds, i))
			continue;

		other_dp = dsa_to_port(priv->ds, i);
		if (!dsa_port_offloads_bridge_dev(other_dp, bridge_dev))
			continue;

		/* add/remove this port to/from the other port's member mask */
		if (join) {
			port_mask |= BIT(i);
			ret = qca8386_rmw(priv, QCA8386_PORT_LOOKUP_CTRL(i),
					  BIT(port), BIT(port));
		} else {
			ret = qca8386_rmw(priv, QCA8386_PORT_LOOKUP_CTRL(i),
					  BIT(port), 0);
		}
		if (ret)
			return ret;
	}

	/* and all the other bridged ports into this port's member mask */
	return qca8386_rmw(priv, QCA8386_PORT_LOOKUP_CTRL(port),
			   QCA8386_PORT_LOOKUP_MEMBER, port_mask);
}

static int qca8386_port_bridge_join(struct dsa_switch *ds, int port,
				    struct dsa_bridge bridge,
				    bool *tx_fwd_offload,
				    struct netlink_ext_ack *extack)
{
	struct qca8386_priv *priv = ds->priv;
	u16 vid;
	int ret;

	if (priv->tag_proto != DSA_TAG_PROTO_VSC73XX_8021Q)
		return qca8386_update_port_member(priv, port, bridge.dev, true);

	if (br_vlan_enabled(bridge.dev)) {
		NL_SET_ERR_MSG_MOD(extack,
				   "VLAN-aware bridging is not supported with tag_8021q");
		return -EOPNOTSUPP;
	}

	ret = dsa_tag_8021q_bridge_join(ds, port, bridge, tx_fwd_offload, extack);
	if (ret)
		return ret;

	/* dsa_tag_8021q_bridge_join() took the port's standalone VID out of
	 * the VLAN table. Frames the CPU sends to this one port without the
	 * bridge (no offload_fwd_mark: the netfilter flowtable towards a LAN
	 * client, link-local frames) are still tagged with it, and the
	 * secure 802.1Q lookup would drop them. Keep it: port untagged, CPU
	 * tagged. The PVID stays the bridge VID, so receive is unchanged, and
	 * no other port is a member, so it cannot leak. On leave tag_8021q
	 * adds the standalone VID back itself.
	 */
	vid = dsa_tag_8021q_standalone_vid(dsa_to_port(ds, port));
	ret = qca8386_vlan_add(priv, port, vid, true);
	if (!ret)
		ret = qca8386_vlan_add(priv, QCA8386_CPU_PORT, vid, false);
	if (ret)
		goto err_leave;

	ret = qca8386_update_port_member(priv, port, bridge.dev, true);
	if (ret)
		goto err_leave;

	return 0;

err_leave:
	dsa_tag_8021q_bridge_leave(ds, port, bridge);
	return ret;
}

static void qca8386_port_bridge_leave(struct dsa_switch *ds, int port,
				      struct dsa_bridge bridge)
{
	struct qca8386_priv *priv = ds->priv;
	int ret;

	ret = qca8386_update_port_member(priv, port, bridge.dev, false);
	if (ret)
		dev_err(priv->dev,
			"failed to update port member on bridge leave: %d\n",
			ret);

	if (priv->tag_proto == DSA_TAG_PROTO_VSC73XX_8021Q)
		dsa_tag_8021q_bridge_leave(ds, port, bridge);
}

static void qca8386_phylink_get_caps(struct dsa_switch *ds, int port,
				     struct phylink_config *config)
{
	switch (port) {
	case QCA8386_CPU_PORT: /* SoC uplink: forced 2.5G SGMII+ */
		__set_bit(PHY_INTERFACE_MODE_SGMII, config->supported_interfaces);
		__set_bit(PHY_INTERFACE_MODE_2500BASEX, config->supported_interfaces);
		break;
	case 1:
	case 2:
	case 3:
	case 4: /* user ports face external QCA8084 EPHYs */
		__set_bit(PHY_INTERFACE_MODE_SGMII, config->supported_interfaces);
		__set_bit(PHY_INTERFACE_MODE_2500BASEX, config->supported_interfaces);
		break;
	default:
		dev_warn(ds->dev, "invalid port %d\n", port);
		return;
	}

	config->mac_capabilities = MAC_ASYM_PAUSE | MAC_SYM_PAUSE |
				   MAC_10 | MAC_100 | MAC_1000FD | MAC_2500FD;
}

static void
qca8386_phylink_mac_config(struct phylink_config *config, unsigned int mode,
			   const struct phylink_link_state *state)
{
	/* The CPU-port SerDes is configured by the QCA8084 package driver. */
}

static void
qca8386_phylink_mac_link_down(struct phylink_config *config, unsigned int mode,
			      phy_interface_t interface)
{
	struct dsa_port *dp = dsa_phylink_to_port(config);
	struct qca8386_priv *priv = dp->ds->priv;

	qca8386_port_set_status(priv, dp->index, 0);
	clear_bit(dp->index, &priv->stats_link);
}

static void
qca8386_phylink_mac_link_up(struct phylink_config *config,
			    struct phy_device *phydev, unsigned int mode,
			    phy_interface_t interface, int speed, int duplex,
			    bool tx_pause, bool rx_pause)
{
	struct dsa_port *dp = dsa_phylink_to_port(config);
	struct qca8386_priv *priv = dp->ds->priv;
	int port = dp->index;
	u32 reg;

	/* Retime the datapath before the MAC is allowed to pass traffic. The
	 * CPU port may have to wait for UNIPHY1, see qca8386_cpu_port_clk_sync().
	 */
	if (dsa_port_is_cpu(dp))
		qca8386_cpu_port_clk_sync(priv, speed, false);
	else
		qca8386_port_clk_rate_set(priv, port, speed);

	if (phylink_autoneg_inband(mode)) {
		reg = QCA8386_PORT_STATUS_LINK_AUTO;
	} else {
		switch (speed) {
		case SPEED_10:
			reg = QCA8386_PORT_STATUS_SPEED_10;
			break;
		case SPEED_100:
			reg = QCA8386_PORT_STATUS_SPEED_100;
			break;
		case SPEED_1000:
			reg = QCA8386_PORT_STATUS_SPEED_1000;
			break;
		case SPEED_2500:
			/* switch-core MAC reuses the 1000 code; rate is set by
			 * the SerDes.
			 */
			reg = QCA8386_PORT_STATUS_SPEED_2500;
			break;
		default:
			reg = QCA8386_PORT_STATUS_LINK_AUTO;
			break;
		}

		if (duplex == DUPLEX_FULL)
			reg |= QCA8386_PORT_STATUS_DUPLEX;

		if (rx_pause || dsa_port_is_cpu(dp))
			reg |= QCA8386_PORT_STATUS_RXFLOW;

		if (tx_pause || dsa_port_is_cpu(dp))
			reg |= QCA8386_PORT_STATUS_TXFLOW;
	}

	reg |= QCA8386_PORT_STATUS_TXMAC | QCA8386_PORT_STATUS_RXMAC;

	if (dsa_port_is_user(dp))
		set_bit(port, &priv->stats_link);

	qca8386_write(priv, QCA8386_REG_PORT_STATUS(port), reg);
}

static const struct phylink_mac_ops qca8386_phylink_mac_ops = {
	.mac_config	= qca8386_phylink_mac_config,
	.mac_link_down	= qca8386_phylink_mac_link_down,
	.mac_link_up	= qca8386_phylink_mac_link_up,
};

static int qca8386_port_enable(struct dsa_switch *ds, int port,
			       struct phy_device *phy)
{
	/* A user port being opened means its PHY is attached and the package
	 * config_init has brought UNIPHY1 up: apply a deferred CPU retime.
	 */
	if (dsa_is_user_port(ds, port))
		qca8386_cpu_port_clk_sync(ds->priv, 0, true);

	qca8386_port_set_status(ds->priv, port, 1);

	return 0;
}

static void qca8386_port_disable(struct dsa_switch *ds, int port)
{
	/* DSA disables every port it does not use */
	if (qca8386_is_wan_port(ds->priv, port))
		return;

	qca8386_port_set_status(ds->priv, port, 0);
}

/* DSA drives even a standalone user port to BR_STATE_FORWARDING on link-up
 * through this op. Without it PORT_LOOKUP_STATE never leaves its reset value
 * and the user ports stay silent even though their membership is set.
 */
static void qca8386_port_stp_state_set(struct dsa_switch *ds, int port, u8 state)
{
	struct qca8386_priv *priv = ds->priv;
	u32 stp_state;

	if (qca8386_is_wan_port(priv, port))
		return;

	switch (state) {
	case BR_STATE_DISABLED:
		stp_state = QCA8386_PORT_LOOKUP_STATE_DISABLED;
		break;
	case BR_STATE_BLOCKING:
		stp_state = QCA8386_PORT_LOOKUP_STATE_BLOCKING;
		break;
	case BR_STATE_LISTENING:
		stp_state = QCA8386_PORT_LOOKUP_STATE_LISTENING;
		break;
	case BR_STATE_LEARNING:
		stp_state = QCA8386_PORT_LOOKUP_STATE_LEARNING;
		break;
	case BR_STATE_FORWARDING:
	default:
		stp_state = QCA8386_PORT_LOOKUP_STATE_FORWARD;
		break;
	}

	qca8386_rmw(priv, QCA8386_PORT_LOOKUP_CTRL(port),
		    QCA8386_PORT_LOOKUP_STATE_MASK, stp_state);
}

static void qca8386_teardown(struct dsa_switch *ds)
{
	struct qca8386_priv *priv = ds->priv;

	cancel_delayed_work_sync(&priv->stats_work);

	if (ds->tag_8021q_ctx) {
		rtnl_lock();
		dsa_tag_8021q_unregister(ds);
		rtnl_unlock();
	}

	qca8386_wan_teardown(priv);
	clk_bulk_disable_unprepare(QCA8386_NUM_CLKS, priv->clks);
}

static void qca8386_get_strings(struct dsa_switch *ds, int port,
				u32 stringset, uint8_t *data)
{
	int i;

	if (stringset != ETH_SS_STATS)
		return;

	for (i = 0; i < ARRAY_SIZE(qca8386_mib); i++)
		ethtool_puts(&data, qca8386_mib[i].name);
}

static void qca8386_get_ethtool_stats(struct dsa_switch *ds, int port,
				      uint64_t *data)
{
	struct qca8386_priv *priv = ds->priv;
	const struct qca8386_mib_desc *mib;
	u32 reg, val, hi;
	int i;

	for (i = 0; i < ARRAY_SIZE(qca8386_mib); i++) {
		mib = &qca8386_mib[i];
		reg = QCA8386_PORT_MIB_COUNTER(port) + mib->offset;

		if (qca8386_read(priv, reg, &val))
			continue;

		data[i] = val;
		if (mib->size == 2 && !qca8386_read(priv, reg + 4, &hi))
			data[i] |= (u64)hi << 32;
	}
}

static int qca8386_get_sset_count(struct dsa_switch *ds, int port, int sset)
{
	if (sset != ETH_SS_STATS)
		return 0;

	return ARRAY_SIZE(qca8386_mib);
}

static const struct dsa_switch_ops qca8386_switch_ops = {
	.get_tag_protocol	= qca8386_get_tag_protocol,
	.change_tag_protocol	= qca8386_change_tag_protocol,
	.setup			= qca8386_setup,
	.teardown		= qca8386_teardown,
	.phylink_get_caps	= qca8386_phylink_get_caps,
	.port_enable		= qca8386_port_enable,
	.port_disable		= qca8386_port_disable,
	.port_stp_state_set	= qca8386_port_stp_state_set,
	.port_bridge_join	= qca8386_port_bridge_join,
	.port_bridge_leave	= qca8386_port_bridge_leave,
	.get_strings		= qca8386_get_strings,
	.get_ethtool_stats	= qca8386_get_ethtool_stats,
	.get_sset_count		= qca8386_get_sset_count,
	.get_stats64		= qca8386_get_stats64,
	.tag_8021q_vlan_add	= qca8386_tag_8021q_vlan_add,
	.tag_8021q_vlan_del	= qca8386_tag_8021q_vlan_del,
};

/* ---- debugfs (experimental, read only) ---------------------------------
 *
 * /sys/kernel/debug/qca8386/ports: per switch-core port PORT_STATUS,
 * PORT_HDR_CTRL, PORT_VLAN_CTRL0/1 and PORT_LOOKUP_CTRL, plus a few globals.
 * /sys/kernel/debug/qca8386/vtu: the valid VLAN table entries.
 *
 * Neither file changes the switch configuration. The VTU walk does issue
 * VTU "get next" commands, which overwrite VTU_FUNC0/FUNC1 (the scratch
 * registers of the table access); it runs under reg_mutex like every other
 * VTU sequence, so it cannot interleave with an add or delete.
 */

static int qca8386_dbg_ports_show(struct seq_file *s, void *unused)
{
	static const u32 glob[] = { 0x030, 0x048, 0x078, 0x418, 0x620, 0x624, 0x0c70, 0x0c74,
				    0x0c78, 0x0c7c };
	static const char * const glob_name[] = { "MODULE_EN", "SERVICE_TAG", "MAX_FRAME",
		"VLAN_TRANS", "FW_CTRL0",
		"FW_CTRL1", "EGRESS_VLAN01", "EGRESS_VLAN23", "EGRESS_VLAN45", "EGRESS_VLAN6" };
	struct qca8386_priv *priv = s->private;
	u32 st, hdr, v0, v1, lk, val;
	int i, ret = 0;

	mutex_lock(&priv->reg_mutex);
	seq_printf(s, "cpu_rx_check %s\n", priv->cpu_rx_state[0] ? priv->cpu_rx_state :
		   "not run (conduit not up yet)");
	seq_printf(s, "tagger %s\n", priv->tag_proto == DSA_TAG_PROTO_QCA ?
		   "qca" : "vsc73xx-8021q");
	seq_printf(s, "qinq %s\n", priv->qinq_state[0] ? priv->qinq_state :
		   "off (QCA tagger)");
	seq_printf(s, "qinq_selfcheck %s\n", priv->sc_state[0] ? priv->sc_state :
		   (READ_ONCE(qca8386_qinq_selfcheck) ? "not run yet" : "off (qinq_selfcheck=0)"));
	if (!priv->wan_np)
		seq_puts(s, "wan_link shared with the CPU port\n");
	else if (READ_ONCE(priv->wan_up))
		seq_printf(s, "wan_link port %u through port %d, up at %d Mbit/s\n",
			   priv->wan_port, QCA8386_WAN_UPLINK_PORT, READ_ONCE(priv->wan_speed));
	else
		seq_printf(s, "wan_link port %u through port %d, down\n",
			   priv->wan_port, QCA8386_WAN_UPLINK_PORT);
	seq_puts(s, "port status     hdr_ctrl   vlan_ctrl0 vlan_ctrl1 lookup\n");
	for (i = 0; i < QCA8386_CORE_PORTS; i++) {
		ret = qca8386_read(priv, QCA8386_REG_PORT_STATUS(i), &st);
		ret = ret ?: qca8386_read(priv, QCA8386_REG_PORT_HDR_CTRL(i), &hdr);
		ret = ret ?: qca8386_read(priv, QCA8386_REG_PORT_VLAN_CTRL0(i), &v0);
		ret = ret ?: qca8386_read(priv, QCA8386_REG_PORT_VLAN_CTRL0(i) + 4, &v1);
		ret = ret ?: qca8386_read(priv, QCA8386_PORT_LOOKUP_CTRL(i), &lk);
		if (ret)
			break;
		seq_printf(s, "%d    0x%08x 0x%08x 0x%08x 0x%08x 0x%08x\n",
			   i, st, hdr, v0, v1, lk);
	}
	for (i = 0; !ret && i < ARRAY_SIZE(glob); i++) {
		ret = qca8386_read(priv, glob[i], &val);
		if (!ret)
			seq_printf(s, "0x%04x %-13s 0x%08x\n", glob[i], glob_name[i], val);
	}
	mutex_unlock(&priv->reg_mutex);

	return ret;
}
DEFINE_SHOW_ATTRIBUTE(qca8386_dbg_ports);

static int qca8386_dbg_vtu_show(struct seq_file *s, void *unused)
{
	static const char mode[] = { 'm', 'u', 't', '-' };
	struct qca8386_priv *priv = s->private;
	u32 f0, f1, nvid;
	u16 vid = 0;
	int n, i, ret = 0;

	seq_puts(s, "vid  ivl ports 0..6 (u untagged, t tagged, m unmodified, - not member)\n");

	mutex_lock(&priv->reg_mutex);
	for (n = 0; n < 4096; n++) {
		ret = qca8386_vlan_access(priv, QCA8386_VLAN_NEXT, vid);
		ret = ret ?: qca8386_read(priv, QCA8386_REG_VTU_FUNC0, &f0);
		ret = ret ?: qca8386_read(priv, QCA8386_REG_VTU_FUNC1, &f1);
		if (ret)
			break;

		nvid = FIELD_GET(QCA8386_VTU_FUNC1_VID_MASK, f1);
		if (!(f0 & QCA8386_VTU_FUNC0_VALID) || nvid <= vid)
			break;

		seq_printf(s, "%4u %u   ", nvid, !!(f0 & QCA8386_VTU_FUNC0_IVL_EN));
		for (i = 0; i < QCA8386_VTU_PORTS; i++)
			seq_putc(s, mode[(f0 >> QCA8386_VTU_FUNC0_EG_MODE_PORT_SHIFT(i)) & 3]);
		seq_printf(s, "  (func0 0x%08x)\n", f0);
		vid = nvid;
	}
	mutex_unlock(&priv->reg_mutex);

	seq_printf(s, "entries %d\n", n);

	return ret;
}
DEFINE_SHOW_ATTRIBUTE(qca8386_dbg_vtu);

static void qca8386_debugfs_init(struct qca8386_priv *priv)
{
	priv->dbg_dir = debugfs_create_dir("qca8386", NULL);
	debugfs_create_file("ports", 0400, priv->dbg_dir, priv, &qca8386_dbg_ports_fops);
	debugfs_create_file("vtu", 0400, priv->dbg_dir, priv, &qca8386_dbg_vtu_fops);
}

/* ---- CPU port receive check ----------------------------------------------
 *
 * Some boots come up with every frame from the SoC to the switch failing
 * the switch's FCS check on the CPU port (MIB RxFcsErr grows), while the
 * other direction works; the next boot is fine. A reset of the SoC PCS
 * adapter of the conduit's port ends it. Read the CPU port counters when
 * the conduit comes up and 5 s and 30 s later. Any FCS error counted in
 * between is a failure: reset the SoC PCS adapter (through the qcom_ppe
 * EDMA driver, if loaded) and check again 5 s later, at most
 * QCA8386_CPU_RX_RESETS times; then only warn. Everything goes to the
 * kernel log and to debugfs (qca8386/ports, shown by be6500-offload-status).
 */
#define QCA8386_MIB_RX_FCS_ERR		0x0c
#define QCA8386_MIB_RX_GOOD_BYTE	0x3c
#define QCA8386_CPU_RX_RESETS		3
#define QCA8386_CPU_RX_FIRST		5
#define QCA8386_CPU_RX_LAST		30
#define QCA8386_CPU_RX_RECHECK		5

/* ---- QinQ self-check, log only -------------------------------------------
 *
 * Two QinQ faults seen while bringing the mode up leave the registers
 * right and the traffic wrong: frames from the SoC filtered on the CPU
 * port (port 0 Filtered grows with what the SoC sends), and frames from
 * the WAN reaching the SoC with an extra tag. Between the two
 * cpu_rx_check reads after the FCS check passed (normally +5 s and
 * +30 s after the conduit came up, past the few Filtered frames of the
 * boot itself) compare:
 * - port 0 Filtered against the frames port 0 received from the SoC;
 * - frames from the WAN that still carry a tag after the tagger: the
 *   stack finds no VLAN upper for it, marks the frame for another host
 *   and IPv4/IPv6 drop it with rx_otherhost_dropped of the wan
 *   netdevice, against that netdevice's rx_packets. ARP is dropped
 *   without that count, so a quarter of the frames is the mark. The
 *   wan port's RxGoodByte (on the wire, with FCS) against the
 *   netdevice's rx_bytes (4 bytes per frame normally, 0 with an extra
 *   tag) is only shown while every frame reaches the netdevice: frames
 *   forwarded by hardware flows never do.
 * One kernel log line and a debugfs line (qca8386/ports, qinq_selfcheck).
 * Nothing is changed (qinq_selfcheck=1); acting on it is left for later.
 */
#define QCA8386_MIB_RX_BROAD		0x00
#define QCA8386_MIB_RX_MULTI		0x08
#define QCA8386_MIB_FILTERED		0x50
#define QCA8386_MIB_RX_UNICAST		0xa8
#define QCA8386_SC_MIN_FRAMES		20


static int qca8386_selfcheck_param_set(const char *val, const struct kernel_param *kp)
{
	unsigned int v;
	int ret;

	ret = kstrtouint(val, 0, &v);
	if (ret)
		return ret;
	/* 2 (act on a fault) is reserved: not implemented. */
	if (v > 1)
		return -EINVAL;
	WRITE_ONCE(qca8386_qinq_selfcheck, v);
	return 0;
}

static const struct kernel_param_ops qca8386_selfcheck_ops = {
	.set = qca8386_selfcheck_param_set,
	.get = param_get_uint,
};
module_param_cb(qinq_selfcheck, &qca8386_selfcheck_ops, &qca8386_qinq_selfcheck, 0644);
MODULE_PARM_DESC(qinq_selfcheck,
		 "QinQ self-check after the conduit comes up: 1 log only (default), 0 off; read at the next conduit up");

static int qca8386_mib_read32(struct qca8386_priv *priv, int port, u32 off, u64 *val)
{
	u32 lo;
	int ret;

	ret = qca8386_read(priv, QCA8386_PORT_MIB_COUNTER(port) + off, &lo);
	if (!ret)
		*val = lo;
	return ret;
}

static struct dsa_port *qca8386_selfcheck_wan(struct qca8386_priv *priv)
{
	struct dsa_port *dp;

	dsa_switch_for_each_user_port(dp, priv->ds)
		if (dp->name && !strcmp(dp->name, "wan"))
			return dp;
	return NULL;
}

static int qca8386_selfcheck_read(struct qca8386_priv *priv,
				  struct qca8386_selfcheck_sample *s)
{
	struct rtnl_link_stats64 st, sw = {};
	struct dsa_port *wan;
	u64 a, b, c, lo, hi;
	int ret;

	memset(s, 0, sizeof(*s));
	ret = qca8386_mib_read32(priv, QCA8386_CPU_PORT, QCA8386_MIB_RX_UNICAST, &a);
	ret = ret ?: qca8386_mib_read32(priv, QCA8386_CPU_PORT, QCA8386_MIB_RX_BROAD, &b);
	ret = ret ?: qca8386_mib_read32(priv, QCA8386_CPU_PORT, QCA8386_MIB_RX_MULTI, &c);
	ret = ret ?: qca8386_mib_read32(priv, QCA8386_CPU_PORT, QCA8386_MIB_FILTERED,
					&s->p0_filtered);
	if (ret)
		return ret;
	s->p0_rx = a + b + c;

	rtnl_lock();
	wan = qca8386_selfcheck_wan(priv);
	if (!wan || !wan->user) {
		rtnl_unlock();
		return -ENODEV;
	}
	ret = qca8386_mib_read32(priv, wan->index, QCA8386_MIB_RX_UNICAST, &a);
	ret = ret ?: qca8386_mib_read32(priv, wan->index, QCA8386_MIB_RX_BROAD, &b);
	ret = ret ?: qca8386_mib_read32(priv, wan->index, QCA8386_MIB_RX_MULTI, &c);
	ret = ret ?: qca8386_mib_read32(priv, wan->index, QCA8386_MIB_RX_GOOD_BYTE, &lo);
	ret = ret ?: qca8386_mib_read32(priv, wan->index, QCA8386_MIB_RX_GOOD_BYTE + 4, &hi);
	if (!ret) {
		dev_get_stats(wan->user, &st);
		/* What the CPU received, not the counters of the switch */
		dev_get_tstats64(wan->user, &sw);
		s->nd_packets = sw.rx_packets;
		s->nd_bytes = sw.rx_bytes;
		s->nd_otherhost = st.rx_otherhost_dropped;
	}
	rtnl_unlock();
	if (ret)
		return ret;

	s->wan_rx = a + b + c;
	s->wan_bytes = (hi << 32) | lo;
	return 0;
}

/* Called from the CPU port receive check each time the FCS check passed:
 * the first call takes the baseline, a call at or after
 * QCA8386_CPU_RX_LAST gives the verdict.
 */
static void qca8386_qinq_selfcheck_step(struct qca8386_priv *priv, unsigned int t)
{
	struct qca8386_selfcheck_sample s, *s0 = &priv->sc0;
	u64 rx, filt, frames, mib_b, nd_b, nd_f, oh;
	const char *tx_v, *rx_v;
	s64 per_frame_x10, pf;
	char bytes[48];
	int ret;

	if (!READ_ONCE(qca8386_qinq_selfcheck))
		return;

	if (priv->wan_np) {
		snprintf(priv->sc_state, sizeof(priv->sc_state), "not needed, separate WAN link");
		return;
	}

	ret = qca8386_selfcheck_read(priv, &s);
	if (ret) {
		snprintf(priv->sc_state, sizeof(priv->sc_state), "read failed (%d)", ret);
		priv->sc_have0 = false;
		return;
	}

	if (!priv->sc_have0) {
		*s0 = s;
		priv->sc_have0 = true;
		priv->sc_t0 = t;
		snprintf(priv->sc_state, sizeof(priv->sc_state), "counting from %us", t);
		return;
	}
	if (t < QCA8386_CPU_RX_LAST)
		return;

	rx = s.p0_rx - s0->p0_rx;
	filt = s.p0_filtered - s0->p0_filtered;
	frames = s.wan_rx - s0->wan_rx;
	mib_b = s.wan_bytes - s0->wan_bytes;
	nd_b = s.nd_bytes - s0->nd_bytes;
	nd_f = s.nd_packets - s0->nd_packets;
	oh = s.nd_otherhost - s0->nd_otherhost;

	if (rx < QCA8386_SC_MIN_FRAMES)
		tx_v = "too-few-frames";
	else if (filt >= QCA8386_SC_MIN_FRAMES && filt * 2 >= rx)
		tx_v = "tx-filtered";
	else
		tx_v = "ok";

	if (nd_f < QCA8386_SC_MIN_FRAMES)
		rx_v = "too-few-frames";
	else if (oh >= QCA8386_SC_MIN_FRAMES && oh * 4 >= nd_f)
		rx_v = "rx-stray-tag";
	else
		rx_v = "ok";

	/* Bytes per frame only when the frame counts agree (no hardware
	 * flow took frames past the netdevice).
	 */
	if (frames >= QCA8386_SC_MIN_FRAMES && frames <= nd_f + 2 && nd_f <= frames + 2) {
		per_frame_x10 = div64_s64(((s64)mib_b - (s64)nd_b) * 10, (s64)frames);
		pf = per_frame_x10 < 0 ? -per_frame_x10 : per_frame_x10;
		snprintf(bytes, sizeof(bytes), "%s%lld.%lld B/frame",
			 per_frame_x10 < 0 ? "-" : "", pf / 10, pf % 10);
	} else {
		strscpy(bytes, "bytes n/a", sizeof(bytes));
	}

	snprintf(priv->sc_state, sizeof(priv->sc_state),
		 "%s/%s %us..%us: p0 rx %llu filtered %llu; wan netdev %llu frames, stray-tag drops %llu; mib %llu frames %llu B, netdev %llu B, %s (%s)",
		 tx_v, rx_v, priv->sc_t0, t, rx, filt, nd_f, oh, frames, mib_b,
		 nd_b, bytes, priv->qinq_on ? "qinq on" : "qinq off");
	dev_info(priv->dev,
		 "QinQ self-check (log only) %us..%us: tx %s, rx %s: p0 rx %llu filtered %llu; wan netdev %llu frames, stray-tag drops %llu; mib %llu frames %llu B, netdev %llu B, %s (%s)\n",
		 priv->sc_t0, t, tx_v, rx_v, rx, filt, nd_f, oh, frames, mib_b,
		 nd_b, bytes, priv->qinq_on ? "qinq on" : "qinq off");
	priv->sc_have0 = false;
}

static int qca8386_cpu_rx_read(struct qca8386_priv *priv, u64 *fcs, u64 *good)
{
	u32 base = QCA8386_PORT_MIB_COUNTER(QCA8386_CPU_PORT), lo, hi;
	int ret;

	ret = qca8386_read(priv, base + QCA8386_MIB_RX_FCS_ERR, &lo);
	if (ret)
		return ret;
	*fcs = lo;

	ret = qca8386_read(priv, base + QCA8386_MIB_RX_GOOD_BYTE, &lo);
	ret = ret ?: qca8386_read(priv, base + QCA8386_MIB_RX_GOOD_BYTE + 4, &hi);
	if (ret)
		return ret;
	*good = ((u64)hi << 32) | lo;

	return 0;
}

/* Reset the SoC PCS adapter behind the CPU port's conduit. */
static int qca8386_cpu_rx_reset_soc(struct qca8386_priv *priv)
{
	int (*reset)(struct net_device *netdev);
	struct net_device *conduit = NULL;
	struct dsa_port *cpu_dp;
	int ret;

	reset = symbol_get(edma_port_pcs_adapter_reset);
	if (!reset)
		return -ENOENT;

	rtnl_lock();
	cpu_dp = dsa_to_port(priv->ds, QCA8386_CPU_PORT);
	if (cpu_dp && cpu_dp->conduit) {
		conduit = cpu_dp->conduit;
		dev_hold(conduit);
	}
	rtnl_unlock();

	ret = conduit ? reset(conduit) : -ENODEV;
	if (conduit)
		dev_put(conduit);
	symbol_put(edma_port_pcs_adapter_reset);

	return ret;
}

static void qca8386_cpu_rx_check_work(struct work_struct *work)
{
	struct qca8386_priv *priv = container_of(to_delayed_work(work), struct qca8386_priv,
						 cpu_rx_work);
	unsigned int t = jiffies_to_msecs(jiffies - priv->cpu_rx_t0) / 1000;
	u64 fcs, good, dfcs, dgood;
	unsigned int next = 0;
	int ret;

	if (qca8386_cpu_rx_read(priv, &fcs, &good)) {
		snprintf(priv->cpu_rx_state, sizeof(priv->cpu_rx_state),
			 "read failed");
		return;
	}

	if (priv->cpu_rx_step == 0) {
		priv->cpu_rx_fcs0 = fcs;
		priv->cpu_rx_good0 = good;
		priv->cpu_rx_step = 1;
		snprintf(priv->cpu_rx_state, sizeof(priv->cpu_rx_state),
			 "checking (conduit up)");
		schedule_delayed_work(&priv->cpu_rx_work, QCA8386_CPU_RX_FIRST * HZ);
		return;
	}

	dfcs = fcs - priv->cpu_rx_fcs0;
	dgood = good - priv->cpu_rx_good0;

	if (dfcs) {
		if (priv->cpu_rx_resets >= QCA8386_CPU_RX_RESETS) {
			snprintf(priv->cpu_rx_state, sizeof(priv->cpu_rx_state),
				 "FAILED at %us: RxFcsErr +%llu, RxGoodByte +%llu after %u SoC PCS adapter resets: reboot",
				 t, dfcs, dgood, priv->cpu_rx_resets);
			dev_err(priv->dev, "CPU port receive: RxFcsErr +%llu, RxGoodByte +%llu %us after the conduit came up, still after %u SoC PCS adapter resets: frames from the SoC are corrupted, a reboot is needed\n",
				dfcs, dgood, t, priv->cpu_rx_resets);
			return;
		}

		priv->cpu_rx_resets++;
		ret = qca8386_cpu_rx_reset_soc(priv);
		dev_warn(priv->dev, "CPU port receive: RxFcsErr +%llu, RxGoodByte +%llu %us after the conduit came up: SoC PCS adapter reset %u/%u (%d)\n",
			 dfcs, dgood, t, priv->cpu_rx_resets, QCA8386_CPU_RX_RESETS, ret);
		snprintf(priv->cpu_rx_state, sizeof(priv->cpu_rx_state),
			 "FAILED at %us: RxFcsErr +%llu, RxGoodByte +%llu; SoC PCS adapter reset %u/%u (%d), checking again",
			 t, dfcs, dgood, priv->cpu_rx_resets, QCA8386_CPU_RX_RESETS, ret);

		/* Count again from after the reset */
		if (!qca8386_cpu_rx_read(priv, &fcs, &good)) {
			priv->cpu_rx_fcs0 = fcs;
			priv->cpu_rx_good0 = good;
		}
		schedule_delayed_work(&priv->cpu_rx_work, QCA8386_CPU_RX_RECHECK * HZ);
		return;
	}

	if (priv->cpu_rx_resets)
		dev_info(priv->dev, "CPU port receive: RxFcsErr +0, RxGoodByte +%llu %us after the conduit came up, after SoC PCS adapter reset %u/%u\n",
			 dgood, t, priv->cpu_rx_resets, QCA8386_CPU_RX_RESETS);
	qca8386_qinq_selfcheck_step(priv, t);
	snprintf(priv->cpu_rx_state, sizeof(priv->cpu_rx_state),
		 "%s at %us: RxFcsErr +0, RxGoodByte +%llu%s",
		 dgood ? "ok" : "no frames from the SoC yet", t, dgood,
		 priv->cpu_rx_resets ? " (after a SoC PCS adapter reset)" : "");

	if (t < QCA8386_CPU_RX_LAST)
		next = QCA8386_CPU_RX_LAST - t;
	if (next)
		schedule_delayed_work(&priv->cpu_rx_work, next * HZ);
}

static int qca8386_conduit_event(struct notifier_block *nb, unsigned long event, void *ptr)
{
	struct qca8386_priv *priv = container_of(nb, struct qca8386_priv, conduit_nb);
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);
	struct dsa_port *cpu_dp;

	if (event != NETDEV_UP || !priv->ds->setup)
		return NOTIFY_DONE;

	cpu_dp = dsa_to_port(priv->ds, QCA8386_CPU_PORT);
	if (!cpu_dp || cpu_dp->conduit != dev)
		return NOTIFY_DONE;

	priv->cpu_rx_step = 0;
	priv->cpu_rx_resets = 0;
	priv->cpu_rx_t0 = jiffies;
	priv->sc_have0 = false;
	mod_delayed_work(system_wq, &priv->cpu_rx_work, 0);

	return NOTIFY_DONE;
}

/* ---- probe / remove ---------------------------------------------------- */

static int qca8386_sw_probe(struct mdio_device *mdiodev)
{
	struct qca8386_priv *priv;
	int ret, i;

	priv = devm_kzalloc(&mdiodev->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = &mdiodev->dev;
	priv->bus = mdiodev->bus;
	priv->info = of_device_get_match_data(priv->dev);
	if (!priv->info)
		return -EINVAL;

	/* Claimed here rather than in setup() so that we defer cleanly if the
	 * nsscc clock/reset provider has not probed yet.
	 */
	for (i = 0; i < QCA8386_NUM_RESETS; i++)
		priv->resets[i].id = qca8386_reset_names[i];

	ret = devm_reset_control_bulk_get_exclusive(priv->dev, QCA8386_NUM_RESETS,
						    priv->resets);
	if (ret)
		return dev_err_probe(priv->dev, ret,
				     "failed to get switch core/MAC resets\n");

	for (i = 0; i < QCA8386_NUM_CLKS; i++)
		priv->clks[i].id = qca8386_clk_names[i];

	ret = devm_clk_bulk_get(priv->dev, QCA8386_NUM_CLKS, priv->clks);
	if (ret)
		return dev_err_probe(priv->dev, ret,
				     "failed to get port datapath clocks\n");

	ret = qca8386_wan_probe(priv);
	if (ret)
		return ret;

	/* The QCA8386 package reset (tlmm gpio24) is driven by the nsscc node
	 * (qcom,qca8084-nsscc), which owns it exclusively and pulses it in its
	 * own probe. We must NOT request it here as well - the second
	 * devm_gpiod_get() would fail with -EBUSY and take this driver down.
	 */

	priv->regmap = devm_regmap_init(priv->dev, NULL, priv,
					&qca8386_regmap_config);
	if (IS_ERR(priv->regmap)) {
		dev_err(priv->dev, "regmap initialization failed\n");
		return PTR_ERR(priv->regmap);
	}

	mutex_init(&priv->reg_mutex);
	mutex_init(&priv->cpu_clk_lock);
	spin_lock_init(&priv->stats_lock);
	INIT_DELAYED_WORK(&priv->stats_work, qca8386_stats_work);
	priv->tag_proto = DSA_TAG_PROTO_QCA;

	ret = qca8386_read_switch_id(priv);
	if (ret)
		return ret;

	priv->ds = devm_kzalloc(priv->dev, sizeof(*priv->ds), GFP_KERNEL);
	if (!priv->ds)
		return -ENOMEM;

	priv->ds->dev = priv->dev;
	priv->ds->num_ports = QCA8386_NUM_PORTS;
	priv->ds->priv = priv;
	priv->ds->ops = &qca8386_switch_ops;
	priv->ds->phylink_mac_ops = &qca8386_phylink_mac_ops;

	dev_set_drvdata(priv->dev, priv);

	/* For qca8386.qinq written at run time (one switch per board). */
	WRITE_ONCE(qca8386_qinq_priv, priv);

	ret = dsa_register_switch(priv->ds);
	if (ret) {
		WRITE_ONCE(qca8386_qinq_priv, NULL);
		return ret;
	}

	qca8386_debugfs_init(priv);

	INIT_DELAYED_WORK(&priv->cpu_rx_work, qca8386_cpu_rx_check_work);
	priv->conduit_nb.notifier_call = qca8386_conduit_event;
	if (register_netdevice_notifier(&priv->conduit_nb))
		priv->conduit_nb.notifier_call = NULL;

	if (priv->wan_np) {
		/* Reports a netdevice that is already up, too */
		priv->wan_nb.notifier_call = qca8386_wan_event;
		if (register_netdevice_notifier(&priv->wan_nb)) {
			priv->wan_nb.notifier_call = NULL;
			dev_err(priv->dev, "cannot follow the WAN link, it stays down\n");
		}
	}

	return 0;
}

static void qca8386_sw_remove(struct mdio_device *mdiodev)
{
	struct qca8386_priv *priv = dev_get_drvdata(&mdiodev->dev);
	int i;

	if (!priv)
		return;

	if (priv->wan_nb.notifier_call)
		unregister_netdevice_notifier(&priv->wan_nb);
	if (priv->conduit_nb.notifier_call)
		unregister_netdevice_notifier(&priv->conduit_nb);
	cancel_delayed_work_sync(&priv->cpu_rx_work);
	debugfs_remove_recursive(priv->dbg_dir);

	rtnl_lock();
	WRITE_ONCE(qca8386_qinq_priv, NULL);
	rtnl_unlock();

	for (i = 0; i < QCA8386_NUM_PORTS; i++)
		qca8386_port_set_status(priv, i, 0);
	if (priv->wan_np)
		qca8386_port_set_status(priv, QCA8386_WAN_UPLINK_PORT, 0);

	dsa_unregister_switch(priv->ds);
}

static void qca8386_sw_shutdown(struct mdio_device *mdiodev)
{
	struct qca8386_priv *priv = dev_get_drvdata(&mdiodev->dev);

	if (!priv)
		return;

	cancel_delayed_work_sync(&priv->stats_work);
	dsa_switch_shutdown(priv->ds);

	dev_set_drvdata(&mdiodev->dev, NULL);
}

static const struct qca8386_info qca8386 = {
	.id = QCA8386_ID,
	.name = "qca8386",
};

static const struct of_device_id qca8386_of_match[] = {
	{ .compatible = "qca,qca8386", .data = &qca8386 },
	{ /* sentinel */ },
};
MODULE_DEVICE_TABLE(of, qca8386_of_match);

static struct mdio_driver qca8386_driver = {
	.probe = qca8386_sw_probe,
	.remove = qca8386_sw_remove,
	.shutdown = qca8386_sw_shutdown,
	.mdiodrv.driver = {
		.name = "qca8386",
		.of_match_table = qca8386_of_match,
	},
};

mdio_module_driver(qca8386_driver);

MODULE_AUTHOR("Luca C <clubdog123@gmail.com>");
MODULE_DESCRIPTION("Driver for QCA8386 ethernet switch");
MODULE_LICENSE("GPL");
