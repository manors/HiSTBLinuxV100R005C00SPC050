/*
 * Hi3798MV300 / Hi3798MV200 Tsensor thermal driver
 *
 * Reads the on-chip tsensor via PMC registers (0xF8A23000) and exposes
 * standard Linux thermal_zone and hwmon sysfs interfaces.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#include <linux/io.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/thermal.h>

#define HI3798_PMC_BASE		0xF8A23000
#define HI3798_PMC_SIZE		0x1000
#define HI3798_PERI_PMC10	0x28
#define HI3798_PERI_PMC12	0x30
#define HI3798_TSENSOR_CTRL	0x72

struct hi3798_thermal_data {
	void __iomem *pmc_base;
	struct thermal_zone_device *tzd;
};

static struct hi3798_thermal_data *g_hi3798_thermal;

static int hi3798_thermal_get_temp(struct thermal_zone_device *tzd, int *temp)
{
	struct hi3798_thermal_data *data = tzd->devdata;
	u32 val, avg = 0;
	int i, j;

	writel(HI3798_TSENSOR_CTRL, data->pmc_base + HI3798_PERI_PMC10);
	for (j = 0; j < 4; j++) {
		val = readl(data->pmc_base + HI3798_PERI_PMC12 + j * 4);
		for (i = 0; i < 2; i++)
			avg += (val >> (16 * i)) & 0x3ff;
	}
	avg /= 8;

	/* Convert 10-bit tsensor average to millicelsius (Hi3798MV300 formula) */
	*temp = (((int)avg - 171) * 165000 / 774) - 40000;
	return 0;
}

static struct thermal_zone_device_ops hi3798_thermal_ops = {
	.get_temp = hi3798_thermal_get_temp,
};

static int __init hi3798_thermal_init(void)
{
	struct hi3798_thermal_data *data;

	data = kzalloc(sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->pmc_base = ioremap_nocache(HI3798_PMC_BASE, HI3798_PMC_SIZE);
	if (!data->pmc_base) {
		kfree(data);
		return -ENOMEM;
	}

	writel(HI3798_TSENSOR_CTRL, data->pmc_base + HI3798_PERI_PMC10);

	data->tzd = thermal_zone_device_register("hi3798_tsensor", 0, 0,
						 data, &hi3798_thermal_ops,
						 NULL, 0, 0);
	if (IS_ERR(data->tzd)) {
		int ret = PTR_ERR(data->tzd);
		iounmap(data->pmc_base);
		kfree(data);
		return ret;
	}

	g_hi3798_thermal = data;
	pr_info("hi3798_thermal: registered thermal_zone0\n");
	return 0;
}

static void __exit hi3798_thermal_exit(void)
{
	if (!g_hi3798_thermal)
		return;

	thermal_zone_device_unregister(g_hi3798_thermal->tzd);
	iounmap(g_hi3798_thermal->pmc_base);
	kfree(g_hi3798_thermal);
	g_hi3798_thermal = NULL;
}

module_init(hi3798_thermal_init);
module_exit(hi3798_thermal_exit);

MODULE_DESCRIPTION("Hi3798MV300 Tsensor Thermal Driver");
MODULE_LICENSE("GPL");
