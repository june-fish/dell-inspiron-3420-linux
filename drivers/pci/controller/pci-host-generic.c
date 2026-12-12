// SPDX-License-Identifier: GPL-2.0
/*
 * Simple, generic PCI host controller driver targeting firmware-initialised
 * systems and virtual machines (e.g. the PCI emulation provided by kvmtool).
 *
 * Copyright (C) 2014 ARM Limited
 *
 * Author: Will Deacon <will.deacon@arm.com>
 */

#include <linux/bitfield.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/interconnect.h>
#include <linux/of.h>
#include <linux/module.h>
#include <linux/pci-ecam.h>
#include <linux/platform_device.h>

#include "pci-host-common.h"
#include "../pci.h"

static bool pci_dw_valid_device(struct pci_bus *bus, unsigned int devfn)
{
	struct pci_config_window *cfg = bus->sysdata;

	/*
	 * The Synopsys DesignWare PCIe controller in ECAM mode will not filter
	 * type 0 config TLPs sent to devices 1 and up on its downstream port,
	 * resulting in devices appearing multiple times on bus 0 unless we
	 * filter out those accesses here.
	 */
	if (bus->number == cfg->busr.start && PCI_SLOT(devfn) > 0)
		return false;

	return true;
}

static void __iomem *pci_dw_ecam_map_bus(struct pci_bus *bus,
					 unsigned int devfn, int where)
{
	if (!pci_dw_valid_device(bus, devfn))
		return NULL;

	return pci_ecam_map_bus(bus, devfn, where);
}

static const struct pci_ecam_ops pci_dw_ecam_bus_ops = {
	.pci_ops	= {
		.map_bus	= pci_dw_ecam_map_bus,
		.read		= pci_generic_config_read,
		.write		= pci_generic_config_write,
	}
};

/*
 * A DesignWare root port left in ECAM mode by firmware, as the MCFG of
 * Qualcomm's Windows laptops describes it: bus 0 is the root port's own DBI
 * space, which aliases for every devfn, and the bus below it is a single
 * link whose type 0 config TLPs reach the endpoint whatever their device
 * number. Only devfn 0 exists on either bus.
 */
static void __iomem *pci_dw_ecam_rp_map_bus(struct pci_bus *bus,
					    unsigned int devfn, int where)
{
	if (devfn)
		return NULL;

	return pci_ecam_map_bus(bus, devfn, where);
}

static const struct pci_ecam_ops pci_dw_ecam_rp_ops = {
	.pci_ops	= {
		.map_bus	= pci_dw_ecam_rp_map_bus,
		.read		= pci_generic_config_read,
		.write		= pci_generic_config_write,
	}
};

static const struct of_device_id gen_pci_of_match[] = {
	{ .compatible = "pci-host-cam-generic",
	  .data = &pci_generic_cam_ops },

	{ .compatible = "pci-host-ecam-generic",
	  .data = &pci_generic_ecam_ops },

	{ .compatible = "marvell,armada8k-pcie-ecam",
	  .data = &pci_dw_ecam_bus_ops },

	{ .compatible = "socionext,synquacer-pcie-ecam",
	  .data = &pci_dw_ecam_bus_ops },

	{ .compatible = "snps,dw-pcie-ecam",
	  .data = &pci_dw_ecam_bus_ops },
	{ .compatible = "snps,dw-pcie-ecam-rp",
	  .data = &pci_dw_ecam_rp_ops },

	{ },
};
MODULE_DEVICE_TABLE(of, gen_pci_of_match);

/*
 * A firmware-trained root port has no driver managing its link, so nothing
 * votes for its interconnect paths. Once the interconnect providers sync
 * their state, DMA then gets only the minimum bus bandwidth (an NVMe reading
 * 233 MB/s instead of 1.7 GB/s). Vote like pcie-qcom does: lanes times the
 * per-lane bandwidth of the link as negotiated.
 */
static void gen_pci_dw_ecam_rp_icc(struct platform_device *pdev)
{
	struct pci_host_bridge *bridge = platform_get_drvdata(pdev);
	struct device *dev = &pdev->dev;
	struct icc_path *mem, *cpu;
	struct pci_dev *rp;
	u32 speed, width, bw;
	u16 status;

	mem = devm_of_icc_get(dev, "pcie-mem");
	cpu = devm_of_icc_get(dev, "cpu-pcie");
	if (IS_ERR_OR_NULL(mem) || IS_ERR_OR_NULL(cpu))
		return;

	rp = pci_get_slot(bridge->bus, PCI_DEVFN(0, 0));
	if (!rp)
		return;
	pcie_capability_read_word(rp, PCI_EXP_LNKSTA, &status);
	pci_dev_put(rp);

	speed = FIELD_GET(PCI_EXP_LNKSTA_CLS, status);
	width = FIELD_GET(PCI_EXP_LNKSTA_NLW, status);
	bw = Mbps_to_icc(PCIE_SPEED2MBS_ENC(pcie_get_link_speed(speed)));
	if (icc_set_bw(mem, 0, width * bw))
		dev_warn(dev, "failed to vote for the PCIe-MEM path\n");
	/* As pcie-qcom: keep the CPU-PCIe path alive for config/BAR access. */
	if (icc_set_bw(cpu, 0, kBps_to_icc(1)))
		dev_warn(dev, "failed to vote for the CPU-PCIe path\n");
	dev_info(dev, "interconnect vote for Gen%u x%u\n", speed, width);
}

static int gen_pci_probe(struct platform_device *pdev)
{
	int ret;

	ret = pci_host_common_probe(pdev);
	if (ret)
		return ret;

	if (of_device_is_compatible(pdev->dev.of_node, "snps,dw-pcie-ecam-rp"))
		gen_pci_dw_ecam_rp_icc(pdev);

	return 0;
}

static struct platform_driver gen_pci_driver = {
	.driver = {
		.name = "pci-host-generic",
		.of_match_table = gen_pci_of_match,
	},
	.probe = gen_pci_probe,
	.remove = pci_host_common_remove,
};
module_platform_driver(gen_pci_driver);

MODULE_DESCRIPTION("Generic PCI host controller driver");
MODULE_LICENSE("GPL v2");
