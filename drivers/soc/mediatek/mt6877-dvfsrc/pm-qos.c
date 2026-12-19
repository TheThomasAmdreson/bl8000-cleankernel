// SPDX-License-Identifier: GPL-2.0
/*
 * MediaTek request classes. Image +0x64f4a0..+0x64ffb4.
 * A request must be zeroed before first use and owned by one client.
 */
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/soc/mediatek/mt6877-pm-qos.h>

enum aggregation { QOS_MAX = 1, QOS_MIN, QOS_SUM };

struct mtk_constraint {
	s32 target;
	s32 empty;
	enum aggregation type;
	struct plist_head requests;
	struct blocking_notifier_head notifier;
};

/* The target and the two default fields are equal at boot. */
#define CLASS(id, val, op) [MTK_PM_QOS_##id] = { .target = val, \
	.empty = val, .type = QOS_##op }
static struct mtk_constraint classes[MTK_PM_QOS_NUM_CLASSES] = {
	CLASS(MEMORY_BANDWIDTH, 0, SUM),
	CLASS(MEMORY_EXT_BANDWIDTH, 0, SUM),
	CLASS(HRT_BANDWIDTH, 0, SUM),
	CLASS(DDR_OPP, 16, MIN),
	CLASS(VCORE_OPP, 16, MIN),
	CLASS(SCP_VCORE_REQUEST, 16, MIN),
	CLASS(VVPU_OPP, 3, MIN),
	CLASS(VMDLA_OPP, 3, MIN),
	CLASS(DISP_FREQ, 0, MAX),
	CLASS(MDP_FREQ, 0, MAX),
	CLASS(VDEC_FREQ, 0, MAX),
	CLASS(VENC_FREQ, 0, MAX),
	CLASS(IMG_FREQ, 0, MAX),
	CLASS(CAM_FREQ, 0, MAX),
	CLASS(DPE_FREQ, 0, MAX),
	CLASS(MM0_BW_LIMITER, 0, SUM),
	CLASS(MM1_BW_LIMITER, 0, SUM),
	CLASS(CPU_MEMORY_BANDWIDTH, 0, SUM),
	CLASS(GPU_MEMORY_BANDWIDTH, 0, SUM),
	CLASS(OTHER_MEMORY_BANDWIDTH, 0, SUM),
	CLASS(POWER_MODEL_DDR_REQUEST, 0, SUM),
	CLASS(POWER_MODEL_VCORE_REQUEST, 0, SUM),
	CLASS(VCORE_DVFS_FORCE_OPP, 32, SUM),
	CLASS(MEMORY_BANDWIDTH_TEST, 0, SUM),
};
#undef CLASS

static DEFINE_MUTEX(request_lock);

static bool valid_class(int id)
{
	return id > MTK_PM_QOS_NONE && id < MTK_PM_QOS_NUM_CLASSES;
}

s32 mtk_pm_qos_request(int id)
{
	if (!valid_class(id))
		return -1;
	return READ_ONCE(classes[id].target);
}

bool mtk_pm_qos_request_active(const struct mtk_pm_qos_request *req)
{
	return req && valid_class(READ_ONCE(req->pm_qos_class));
}

static s32 aggregate(struct mtk_constraint *c)
{
	struct plist_node *node;
	u32 sum = 0;

	if (plist_head_empty(&c->requests))
		return c->empty;
	switch (c->type) {
	case QOS_MIN:
		return plist_first(&c->requests)->prio;
	case QOS_MAX:
		return plist_last(&c->requests)->prio;
	case QOS_SUM:
		plist_for_each(node, &c->requests)
			sum += node->prio;
		return (s32)sum;
	}
	return c->empty;
}

static void notify_change(struct mtk_constraint *c)
{
	s32 value = aggregate(c);

	if (c->target != value) {
		WRITE_ONCE(c->target, value);
		blocking_notifier_call_chain(&c->notifier, (unsigned long)value, NULL);
	}
}

int mtk_pm_qos_add_request(struct mtk_pm_qos_request *req, int id, s32 value)
{
	struct mtk_constraint *c;

	if (!req || !valid_class(id))
		return -EINVAL;
	c = &classes[id];
	mutex_lock(&request_lock);
	if (req->pm_qos_class != MTK_PM_QOS_NONE) {
		mutex_unlock(&request_lock);
		return -EBUSY;
	}
	if (value == MTK_PM_QOS_DEFAULT_VALUE)
		value = c->empty;
	plist_node_init(&req->node, value);
	req->pm_qos_class = id;
	plist_add(&req->node, &c->requests);
	notify_change(c);
	mutex_unlock(&request_lock);
	return 0;
}

int mtk_pm_qos_update_request(struct mtk_pm_qos_request *req, s32 value)
{
	struct mtk_constraint *c;

	mutex_lock(&request_lock);
	if (!mtk_pm_qos_request_active(req)) {
		mutex_unlock(&request_lock);
		return -EINVAL;
	}
	c = &classes[req->pm_qos_class];
	if (value == MTK_PM_QOS_DEFAULT_VALUE)
		value = c->empty;
	if (value != req->node.prio) {
		plist_del(&req->node, &c->requests);
		plist_node_init(&req->node, value);
		plist_add(&req->node, &c->requests);
		notify_change(c);
	}
	mutex_unlock(&request_lock);
	return 0;
}

void mtk_pm_qos_remove_request(struct mtk_pm_qos_request *req)
{
	struct mtk_constraint *c;

	mutex_lock(&request_lock);
	if (mtk_pm_qos_request_active(req)) {
		c = &classes[req->pm_qos_class];
		plist_del(&req->node, &c->requests);
		req->pm_qos_class = MTK_PM_QOS_NONE;
		notify_change(c);
	}
	mutex_unlock(&request_lock);
}

int mtk_pm_qos_add_notifier(int id, struct notifier_block *nb)
{
	if (!valid_class(id))
		return -EINVAL;
	return blocking_notifier_chain_register(&classes[id].notifier, nb);
}

int mtk_pm_qos_remove_notifier(int id, struct notifier_block *nb)
{
	if (!valid_class(id))
		return -EINVAL;
	return blocking_notifier_chain_unregister(&classes[id].notifier, nb);
}

static int __init mtk_pm_qos_init_classes(void)
{
	int i;

	for (i = 1; i < MTK_PM_QOS_NUM_CLASSES; i++) {
		plist_head_init(&classes[i].requests);
		BLOCKING_INIT_NOTIFIER_HEAD(&classes[i].notifier);
	}
	return 0;
}
early_initcall(mtk_pm_qos_init_classes);
