// SPDX-License-Identifier: GPL-2.0-only
/*
 * Extend a firmware-configured Arm SMMU with extra pass-through streams.
 *
 * Bring-up aid, not a replacement for the arm-smmu driver. Some Qualcomm
 * Windows-on-Arm firmware hands over with the apps SMMU enabled, unmatched
 * streams set to fault, and stream-match entries only for the devices the
 * firmware itself used (USB, PCIe, display), each routed to a context bank
 * with translation disabled. A device without an entry cannot do DMA: its
 * first access faults and the hypervisor resets the machine.
 *
 * Until the real SMMU driver works on such a machine, this driver adds
 * entries of the same kind for the stream IDs listed in the device tree:
 *
 *	smmu-passthrough@15000000 {
 *		compatible = "linux,qcom-fw-smmu-passthrough";
 *		reg = <0 0x15000000 0 0x2000>;
 *		qcom,streams = <SID MASK CBNDX>, ...;
 *	};
 *
 * CBNDX must name a context bank the firmware already left in bypass
 * (SCTLR.M clear); that is checked. Nothing is touched if the SMMU is not
 * in the expected state. Must not be used together with the arm-smmu
 * driver on the same SMMU.
 */
#include <linux/bitfield.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>

#define GR0_sCR0		0x000
#define  sCR0_CLIENTPD		BIT(0)
#define GR0_ID0			0x020
#define  ID0_NUMSMRG		GENMASK(7, 0)
#define  ID0_SMS		BIT(27)
#define GR0_ID1			0x024
#define  ID1_NUMCB		GENMASK(7, 0)
#define  ID1_NUMPAGENDXB	GENMASK(30, 28)
#define  ID1_PAGESIZE		BIT(31)
#define GR0_SMR(n)		(0x800 + ((n) << 2))
#define  SMR_VALID		BIT(31)
#define  SMR_MASK		GENMASK(30, 16)
#define  SMR_ID			GENMASK(14, 0)
#define GR0_S2CR(n)		(0xc00 + ((n) << 2))
#define  S2CR_TYPE		GENMASK(17, 16)
#define  S2CR_CBNDX		GENMASK(7, 0)
#define CB_SCTLR		0x0
#define  SCTLR_M		BIT(0)

static bool fw_smmu_cb_is_bypass(struct device *dev, phys_addr_t base,
				 u32 id1, u32 cbndx)
{
	unsigned int pgshift = (id1 & ID1_PAGESIZE) ? 16 : 12;
	unsigned int numpage = 1 << (FIELD_GET(ID1_NUMPAGENDXB, id1) + 1);
	phys_addr_t cb = base + ((phys_addr_t)(numpage + cbndx) << pgshift);
	void __iomem *p;
	u32 sctlr;

	if (cbndx >= FIELD_GET(ID1_NUMCB, id1))
		return false;

	p = ioremap(cb, 4);
	if (!p)
		return false;
	sctlr = readl_relaxed(p + CB_SCTLR);
	iounmap(p);

	if (sctlr & SCTLR_M) {
		dev_err(dev, "context bank %u translates (SCTLR %#x), not using it\n",
			cbndx, sctlr);
		return false;
	}
	return true;
}

static int fw_smmu_passthrough_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct resource res;
	void __iomem *gr0;
	u32 cr0, id0, id1, nsmrg;
	int count, i, ret, added = 0;

	ret = of_address_to_resource(np, 0, &res);
	if (ret)
		return ret;

	/* Deliberately not requested: the (disabled) arm-smmu node owns it. */
	gr0 = ioremap(res.start, 0x1000);
	if (!gr0)
		return -ENOMEM;

	cr0 = readl_relaxed(gr0 + GR0_sCR0);
	id0 = readl_relaxed(gr0 + GR0_ID0);
	id1 = readl_relaxed(gr0 + GR0_ID1);
	nsmrg = FIELD_GET(ID0_NUMSMRG, id0);

	if ((cr0 & sCR0_CLIENTPD) || !(id0 & ID0_SMS) || !nsmrg) {
		dev_info(dev, "SMMU not left enabled with stream matching (sCR0 %#x, ID0 %#x), nothing to do\n",
			 cr0, id0);
		ret = 0;
		goto out;
	}

	count = of_property_count_u32_elems(np, "qcom,streams");
	if (count <= 0 || count % 3) {
		dev_err(dev, "qcom,streams must be <sid mask cbndx> triplets\n");
		ret = -EINVAL;
		goto out;
	}

	for (i = 0; i < count; i += 3) {
		u32 sid, mask, cbndx, smr, n, free = nsmrg;
		bool present = false;

		of_property_read_u32_index(np, "qcom,streams", i, &sid);
		of_property_read_u32_index(np, "qcom,streams", i + 1, &mask);
		of_property_read_u32_index(np, "qcom,streams", i + 2, &cbndx);

		for (n = 0; n < nsmrg; n++) {
			smr = readl_relaxed(gr0 + GR0_SMR(n));
			if (!(smr & SMR_VALID)) {
				if (free == nsmrg)
					free = n;
				continue;
			}
			/* Any overlap with an existing entry: leave it to firmware. */
			if (!((FIELD_GET(SMR_ID, smr) ^ sid) &
			      ~(FIELD_GET(SMR_MASK, smr) | mask))) {
				present = true;
				break;
			}
		}

		if (present) {
			dev_info(dev, "stream %#x/%#x already matched by entry %u\n",
				 sid, mask, n);
			continue;
		}
		if (free == nsmrg) {
			dev_err(dev, "no free stream-match entry for %#x\n", sid);
			ret = -ENOSPC;
			goto out;
		}
		if (!fw_smmu_cb_is_bypass(dev, res.start, id1, cbndx)) {
			ret = -EINVAL;
			goto out;
		}

		/* Route first, then make the match valid. */
		writel_relaxed(FIELD_PREP(S2CR_TYPE, 0) | FIELD_PREP(S2CR_CBNDX, cbndx),
			       gr0 + GR0_S2CR(free));
		writel_relaxed(SMR_VALID | FIELD_PREP(SMR_MASK, mask) |
			       FIELD_PREP(SMR_ID, sid), gr0 + GR0_SMR(free));
		added++;
		dev_info(dev, "stream %#x/%#x -> bypass context %u (entry %u)\n",
			 sid, mask, cbndx, free);
	}

	dev_warn(dev, "added %d pass-through stream(s); DMA from these devices is not isolated\n",
		 added);
	ret = 0;
out:
	iounmap(gr0);
	return ret;
}

static const struct of_device_id fw_smmu_passthrough_of_match[] = {
	{ .compatible = "linux,qcom-fw-smmu-passthrough" },
	{ }
};

static struct platform_driver fw_smmu_passthrough_driver = {
	.probe = fw_smmu_passthrough_probe,
	.driver = {
		.name = "qcom-fw-smmu-passthrough",
		.of_match_table = fw_smmu_passthrough_of_match,
		.suppress_bind_attrs = true,
	},
};

static int __init fw_smmu_passthrough_init(void)
{
	return platform_driver_register(&fw_smmu_passthrough_driver);
}

/* Before any device driver that might start DMA. */
arch_initcall(fw_smmu_passthrough_init);
