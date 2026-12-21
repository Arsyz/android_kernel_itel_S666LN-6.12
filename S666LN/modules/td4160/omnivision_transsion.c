// SPDX-License-Identifier: GPL-2.0
/* Adapter for the S666LN tran_touch controller ABI. */
#include "omnivision_tcm_core.h"

extern struct ovt_tcm_hcd *g_tcm_hcd;
extern int ovt_tcm_suspend(struct device *dev);
extern int ovt_tcm_resume(struct device *dev);
extern int ovt_tcm_module_init(void);

static void td4160_suspend(int arg)
{
	if (g_tcm_hcd)
		ovt_tcm_suspend(&g_tcm_hcd->pdev->dev);
}

static void td4160_resume(int arg)
{
	if (g_tcm_hcd)
		ovt_tcm_resume(&g_tcm_hcd->pdev->dev);
}

static const char * const td4160_ids[] = { "td4160", NULL };
static struct tran_controller_ops td4160_ops = {
	.init = ovt_tcm_module_init,
	.suspend = td4160_suspend,
	.resume = td4160_resume,
};

struct tran_controller ovt_controller = {
	.vendor = "omnivision",
	.ic_list = td4160_ids,
	.ops = &td4160_ops,
};

static int __init td4160_init(void)
{
	return register_ts_controller(&ovt_controller);
}
/* tran_touch retains controller pointers for the lifetime of the kernel. */
module_init(td4160_init);
MODULE_FIRMWARE("td4160_lce_fw.img");
MODULE_DESCRIPTION("itel RS4 OmniVision TD4160 touchscreen");
MODULE_LICENSE("GPL v2");
