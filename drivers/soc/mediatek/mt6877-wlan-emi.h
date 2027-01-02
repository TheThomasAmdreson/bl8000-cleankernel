/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef MT6877_BL8000_WLAN_EMI_H
#define MT6877_BL8000_WLAN_EMI_H

/* Private to mt6877-emi.c. V10 and EEA wlan_drv_gen4m.ko:
 * mtk_axi_probe +0xdbad4..0xdbae8, kalSetDrvEmiMpuProtection +0x47d0.
 * Never use the CONNSYS reservation, a caller's address or a subrange
 * to create this rule. Its lifetime is the boot, not the WMT session.
 */
static const u32 wlan_apc[EMI_DOMAIN_CNT] = {
	0, 5, 0, 5, 5, 5, 5, 5,
	5, 5, 5, 5, 5, 5, 5, 5,
};

struct emi_wlan_state {
	const char *action;
	const char *origin;
	const char *detail;
	const char *lock;
	u32 checks;
	u64 base;
	bool issued;
	bool verified;
	int error;
};

static struct emi_wlan_state wlan_emi;
static u32 wlan_fault_base;
static atomic_t wlan_fault = ATOMIC_INIT(0);

/* Reuse only the already sampled interrupt words. An address match
 * attributes a range, not a master. No SMC or sleep in the IRQ. */
static void emi_wlan_observe_fault(const u32 *status)
{
	u32 base = smp_load_acquire(&wlan_fault_base);
	u64 offset, address;

	if (!base || !status[0] || status[0] == U32_MAX ||
	    status[1] == U32_MAX || status[2] == U32_MAX)
		return;
	offset = ((u64)(status[2] & 0xf) << 32) | status[1];
	address = 0x40000000ULL + offset;
	if (address >= base && address - base < MT6877_WLAN_POOL_BYTES &&
	    !atomic_xchg(&wlan_fault, 1))
		bl8000_wmt_emi_violation();
}

bool mt6877_emi_wlan_faulted(void)
{
	return atomic_read(&wlan_fault) != 0;
}

static bool emi_wlan_exclusive(struct device_node *client, u32 handle)
{
	struct device_node *np;

	for_each_node_with_property(np, "memory-region") {
		const __be32 *cells;
		int len, i;

		if (np == client || !of_device_is_available(np))
			continue;
		cells = of_get_property(np, "memory-region", &len);
		if (!cells || len <= 0 || len % sizeof(*cells))
			goto conflict;
		for (i = 0; i < len / (int)sizeof(*cells); i++)
			if (be32_to_cpup(&cells[i]) == handle)
				goto conflict;
	}
	return true;
conflict:
	of_node_put(np);
	return false;
}

/* Check the same DT and physical constraints before AXI touches the
 * pool, then again for EMI bind/verify. Linux 4.19 looks up reserved
 * memory by basename, so check the exact node and the phandle too. */
const struct reserved_mem *mt6877_emi_wlan_reservation(struct device *dev)
{
	struct device_node *np, *client, *expected;
	const struct reserved_mem *mem, *pool = NULL;
	u64 size, align, limits[2];

	client = of_find_node_by_path("/wifi@18000000");
	if (!client || !dev || client != dev->of_node ||
	    !of_device_is_available(client) ||
	    !of_device_is_compatible(client, "mediatek,wifi") ||
	    of_property_count_u32_elems(client, "memory-region") != 1)
		goto out;
	np = of_parse_phandle(client, "memory-region", 0);
	expected = of_find_node_by_path("/reserved-memory/wifi-reserve-memory");
	if (!np || np != expected || np->phandle != 0x9e ||
	    !of_device_is_available(np) || !of_device_is_compatible(np, "shared-dma-pool") ||
	    !of_property_read_bool(np, "no-map") || of_property_read_bool(np, "reusable") ||
	    of_property_read_bool(np, "linux,cma-default") ||
	    of_property_read_bool(np, "linux,dma-default") ||
	    of_property_count_u64_elems(np, "size") != 1 ||
	    of_property_read_u64(np, "size", &size) || size != MT6877_WLAN_POOL_BYTES ||
	    of_property_count_u64_elems(np, "alignment") != 1 ||
	    of_property_read_u64(np, "alignment", &align) || align != SZ_16M ||
	    of_property_count_u64_elems(np, "alloc-ranges") != 2 ||
	    of_property_read_u64_array(np, "alloc-ranges", limits, 2) ||
	    limits[0] != 0x40000000ULL || limits[1] != 0x80000000ULL ||
	    !emi_wlan_exclusive(client, np->phandle))
		goto put;
	mem = of_reserved_mem_lookup(np);
	if (!mem || mem->phandle != np->phandle || !mem->ops ||
	    !mem->ops->device_init || !mem->ops->device_release ||
	    mem->size != size ||
	    !IS_ALIGNED(mem->base, SZ_16M) || mem->base < limits[0] ||
	    mem->base > limits[0] + limits[1] - size)
		goto put;
	pool = mem;
put:
	of_node_put(expected);
	of_node_put(np);
out:
	of_node_put(client);
	return pool;
}

static int emi_wlan_pool(struct device *dev, dma_addr_t dma, size_t bytes,
			 u64 *base)
{
	const struct reserved_mem *mem = mt6877_emi_wlan_reservation(dev);

	if (!mem || !mem->priv || dev->dma_mem != mem->priv ||
	    bytes != mem->size || dma != mem->base)
		return -EINVAL;
	*base = mem->base;
	return 0;
}

/* READ uses inclusive 64 KiB units relative to dram_start. The existing
 * SET path, shared with other fixed board clients, takes absolute bounds. */
static bool emi_wlan_matches(const struct emi_observed *v, const u32 *policy)
{
	u32 expected[2] = {};
	unsigned int i;

	for (i = 0; i < EMI_DOMAIN_CNT; i++)
		expected[i / 8] |= policy[i] << (3 * (i % 8));
	return (v->apc[0] & ~EMI_LOCK) == expected[0] &&
		v->apc[1] == expected[1];
}

static int emi_wlan_check(const struct emi_observed *v, u64 base,
			   bool allow_empty, bool *empty, const char **detail)
{
	const struct emi_observed *ap = v + EMI_REGION_AP;
	const struct emi_observed *pool = v + EMI_REGION_WLAN;
	u64 first, last;
	unsigned int id;

	*empty = false;
	*detail = "range";
	if (base < emi->start || base > emi->end ||
	    emi->end - base < MT6877_WLAN_POOL_BYTES - 1 ||
	    !IS_ALIGNED(base, SZ_16M))
		return -ERANGE;
	first = (base - emi->start) >> EMI_ALIGN;
	last = first + (MT6877_WLAN_POOL_BYTES >> EMI_ALIGN) - 1;
	*detail = "ap";
	if (ap->sa || ap->ea != ((emi->end - emi->start) >> EMI_ALIGN) ||
	    !emi_wlan_matches(ap, ap_apc))
		return -EACCES;
	/* Never depend on priority between two non-AP owners. */
	for (id = 0; id < EMI_REGION_AP; id++) {
		if (id == EMI_REGION_WLAN)
			continue;
		*detail = "layout";
		if (v[id].sa > v[id].ea || v[id].ea > ap->ea)
			return -ERANGE;
		*detail = "overlap";
		if (v[id].sa <= last && v[id].ea >= first)
			return -EBUSY;
	}
	if (!pool->sa && !pool->ea && !pool->apc[0] && !pool->apc[1]) {
		*detail = "empty";
		if (!allow_empty)
			return -ENODATA;
		*empty = true;
		return 0;
	}
	*detail = "owner";
	if (pool->sa != first || pool->ea != last)
		return -EBUSY;
	*detail = "policy";
	if (!emi_wlan_matches(pool, wlan_apc))
		return -EACCES;
	*detail = "lock";
	if (!(pool->apc[0] & EMI_LOCK) &&
	    ((ap->apc[0] & EMI_LOCK) || !wlan_emi.issued ||
	     emi->wlan_ack != GENMASK(1, 0)))
		return -EACCES;
	return 0;
}

static int emi_wlan_snapshot(struct emi_observed *rules, const char **detail)
{
	struct emi_observed again;
	unsigned int id;

	lockdep_assert_held(&emi_lock);
	for (id = 0; id <= EMI_REGION_AP; ++id)
		emi_read_rule(id, rules + id);
	for (id = 0; id <= EMI_REGION_AP; ++id) {
		emi_read_rule(id, &again);
		if (memcmp(&again, rules + id, sizeof(again))) {
			*detail = "changed";
			return -EAGAIN;
		}
	}
	return 0;
}

/* The only possible SET is a cold bind to the fixed, unused slot.
 * Never probe a lock by writing. Never retry a partially accepted SET
 * or replace someone else's policy. Renewals are read-only. */
static int emi_wlan_admit(u64 base, bool bind, const char **detail)
{
	struct emi_observed rules[EMI_REGION_AP + 1];
	struct emi_wlan_state *w = &wlan_emi;
	const struct emi_observed *pool = rules + EMI_REGION_WLAN;
	bool empty;
	int ret;

	lockdep_assert_held(&emi_lock);
	*detail = "provider";
	if (!emi || !emi->ap_installed || emi->ap_ack != GENMASK(1, 0))
		return -ENODEV;
	*detail = "session";
	if ((!bind && !w->verified) || (w->issued && !w->verified) ||
	    (w->base && w->base != base))
		return -ESTALE;
	*detail = "violation";
	if (mt6877_emi_wlan_faulted())
		return -EIO;
	ret = emi_wlan_snapshot(rules, detail);
	if (ret)
		return ret;
	ret = emi_wlan_check(rules, base, bind && !w->verified && !w->issued,
			      &empty, detail);
	if (ret)
		return ret;
	w->base = base;
	smp_store_release(&wlan_fault_base, (u32)base);
	if (empty) {
		w->issued = true;
		w->origin = "driver";
		ret = emi_set_region(EMI_REGION_WLAN, base,
				     base + MT6877_WLAN_POOL_BYTES - 1, wlan_apc);
		if (ret || emi->wlan_ack != GENMASK(1, 0)) {
			*detail = emi->wlan_ack & BIT(1) ? "set-low" : "set-high";
			return ret ?: -EIO;
		}
		/* Both responses accepted, including the lower group carrying
		 * the lock request. Never infer a visible bit from an ACK. */
		w->lock = "requested";
		ret = emi_wlan_snapshot(rules, detail);
		if (ret)
			return ret;
		ret = emi_wlan_check(rules, base, false, &empty, detail);
		if (ret)
			return ret;
	} else if (!w->issued) {
		/* A matching foreign entry is accepted only with visible lock. */
		w->origin = "existing";
	}
	if (pool->apc[0] & EMI_LOCK) {
		w->lock = "visible";
	} else if (w->verified && w->lock && !strcmp(w->lock, "visible")) {
		*detail = "lock";
		return -EACCES;
	}
	*detail = "violation";
	if (mt6877_emi_wlan_faulted())
		return -EIO;
	w->verified = true;
	if (!bind && w->checks != U32_MAX)
		w->checks++;
	*detail = "ok";
	return 0;
}

static int emi_wlan_authorize(struct device *dev, dma_addr_t dma,
			      size_t bytes, bool bind)
{
	struct emi_wlan_state *w = &wlan_emi;
	const char *detail = "reservation";
	u64 base;
	int ret;

	if (in_interrupt() || irqs_disabled() || in_atomic())
		return -EWOULDBLOCK;
	ret = emi_wlan_pool(dev, dma, bytes, &base);
	mutex_lock(&emi_lock);
	if (w->error && (w->issued || w->verified)) {
		ret = w->error;
		goto out;
	}
	w->action = bind ? "bind" : "verify";
	if (!ret)
		ret = emi_wlan_admit(base, bind, &detail);
	w->detail = detail;
	w->error = ret;
out:
	mutex_unlock(&emi_lock);
	return ret;
}

int mt6877_emi_bind_wlan(struct device *dev, dma_addr_t base, size_t bytes)
{
	return emi_wlan_authorize(dev, base, bytes, true);
}

int mt6877_emi_verify_wlan(struct device *dev, dma_addr_t base, size_t bytes)
{
	return emi_wlan_authorize(dev, base, bytes, false);
}

/* Status reads never touch the firmware or the reserved memory. */
int mt6877_emi_wlan_status(char *buf, size_t size)
{
	const struct emi_wlan_state *w = &wlan_emi;
	bool fault;
	int len, error;

	mutex_lock(&emi_lock);
	fault = mt6877_emi_wlan_faulted();
	error = w->error ?: (fault ? -EIO : 0);
	len = scnprintf(buf, size,
		"wlan_emi=%s action=%s origin=%s detail=%s error=%d "
		"ack=%u lock=%s checks=%u fault=%u\n",
		error ? "blocked" : w->verified ? "ready" : "idle",
		w->action ?: "none", w->origin ?: "none",
		fault && !w->error ? "violation" : w->detail ?: "none",
		error, emi ? emi->wlan_ack : 0, w->lock ?: "none",
		w->checks, (unsigned int)fault);
	mutex_unlock(&emi_lock);
	return len;
}
#endif
