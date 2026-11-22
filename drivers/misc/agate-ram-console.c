// SPDX-License-Identifier: GPL-2.0
/*
 * Clear the last reboot reason in the MediaTek RAM console at boot.
 *
 * The MediaTek bootloaders keep a "RAM console" in SRAM. The LK passes its
 * location in /chosen/ram_console as four little-endian words: start, size,
 * type (1 = SRAM) and the offset of the platform debug info. The buffer
 * starts with struct mboot_params_buffer of the vendor kernel; off_linux
 * points to the kernel's struct last_reboot_reason, whose first two words
 * are fiq_step and exp_type.
 *
 * After an exception the LK saves the RAM console to the expdb partition and
 * copies it back to SRAM on every later boot. Only the kernel clears it
 * again. On the next reboot the LK checks it first: with exp_type set it
 * treats the boot as abnormal, saves an exception dump and does a full PMIC
 * reset before it reads the reboot mode from the RGU, so "reboot bootloader"
 * ends in a normal boot. The vendor kernel (mboot_params) clears everything
 * from off_linux to the end of the buffer at boot; do the same.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/align.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/printk.h>
#include <linux/sizes.h>
#include <linux/types.h>

#define RC_SIG_VALUE	0x43474244
#define RC_TYPE_SRAM	1

/* struct mboot_params_buffer */
#define RC_SIG		0x00
#define RC_OFF_PL	0x04
#define RC_OFF_LLK	0x14
#define RC_SZ_LK	0x18
#define RC_OFF_LINUX	0x2c

static int __init agate_ram_console_init(void)
{
	u32 start, size, type, off_linux, fiq_step, exp_type;
	struct device_node *np;
	const __le32 *prop;
	void __iomem *rc;
	int len;

	np = of_find_node_by_path("/chosen");
	if (!np)
		return 0;
	prop = of_get_property(np, "ram_console", &len);
	if (!prop || len < 3 * sizeof(*prop)) {
		of_node_put(np);
		return 0;
	}
	start = le32_to_cpu(prop[0]);
	size = le32_to_cpu(prop[1]);
	type = le32_to_cpu(prop[2]);
	of_node_put(np);

	if (type != RC_TYPE_SRAM || size < 0x100 || size > SZ_64K)
		return 0;

	rc = ioremap(start, size);
	if (!rc)
		return 0;

	if (readl(rc + RC_SIG) != RC_SIG_VALUE)
		goto out;
	off_linux = readl(rc + RC_OFF_LINUX);
	if (readl(rc + RC_OFF_PL) != 0x40 ||
	    off_linux != readl(rc + RC_OFF_LLK) + ALIGN(readl(rc + RC_SZ_LK), 64) ||
	    off_linux + 8 > size)
		goto out;

	fiq_step = readl(rc + off_linux);
	exp_type = readl(rc + off_linux + 4);
	memset_io(rc + off_linux, 0, size - off_linux);
	pr_info("%#x: cleared the last reboot reason (fiq_step %#x, exp_type %#x)\n",
		start, fiq_step, exp_type);
out:
	iounmap(rc);
	return 0;
}
early_initcall(agate_ram_console_init);
