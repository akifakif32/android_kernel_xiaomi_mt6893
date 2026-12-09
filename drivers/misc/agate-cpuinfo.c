// SPDX-License-Identifier: GPL-2.0
/*
 * Hardware line of /proc/cpuinfo on the Xiaomi 11T (agate).
 *
 * The 4.14 kernel printed "Hardware : <machine name>" after the processors,
 * from a MediaTek change to arch/arm64 (machine_desc_set() called from
 * setup_machine_fdt() with the device tree model), "for backward
 * compatibility of third-party applications". CPU-Z, for one, names the SoC
 * from this line and shows only the CPU cores without it. 6.12 prints no such
 * line and calls the android_rvh_cpuinfo_c_show vendor hook at the end of
 * c_show() instead: print the same line from there.
 */

#include <linux/init.h>
#include <linux/of.h>
#include <linux/seq_file.h>
#include <trace/hooks/cpuinfo.h>

static const char *agate_machine_name;

static void agate_cpuinfo_c_show(void *unused, struct seq_file *m)
{
	seq_printf(m, "Hardware\t: %s\n", agate_machine_name);
}

static int __init agate_cpuinfo_init(void)
{
	/* the model of the root node, which 4.14 took in setup_machine_fdt() */
	if (of_property_read_string(of_root, "model", &agate_machine_name))
		return 0;

	/* a restricted hook cannot be unregistered: the line stays for good */
	return register_trace_android_rvh_cpuinfo_c_show(agate_cpuinfo_c_show, NULL);
}
device_initcall(agate_cpuinfo_init);
