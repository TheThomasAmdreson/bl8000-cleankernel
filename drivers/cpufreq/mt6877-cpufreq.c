// SPDX-License-Identifier: GPL-2.0
/*
 * CPU DVFS on the Blackview BL8000 (MT6877).
 *
 * The AP publishes the characterised tables once. MCUPM owns the PLLs,
 * the buck converters and the choice of a CCI operating point.
 * Image offsets and the limits of this reconstruction are in
 * Documentation/bl8000/cpufreq.rst.
 */
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/energy_model.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/regulator/consumer.h>
#include <linux/soc/mediatek/mt6877-devinfo.h>
#include <linux/soc/mediatek/mt6877-mcupm.h>
#include <linux/spinlock.h>
#include <linux/suspend.h>

#include "mt6877-dvfs.h"
#include "mt6877-power.h"

#define DVFS_CHANNEL		1
#define DVFS_INIT_PTBL		0
#define DVFS_INIT_STA		1
#define DVFS_TIMEOUT_MS		2000

#define CSRAM_PHYS		0x11bc00
#define CSRAM_SIZE		0x1400
#define PVT_BASE		0x010
#define PVT_STRIDE		0x090
#define PVT_SLOTS		4
#define PVT_DIV			0x040
#define PVT_END			0x080
#define REPO_BASE		0x2a0
#define SCHED_DVFS_DISABLE	0x2bc
#define DVFS_BOUNDS(id)		(0x320 + 4 * (id))
#define DVFS_CURRENT(id)	(0x354 + 4 * (id))
#define DVFS_TARGET(id)		(0x37c + 4 * (id))
#define LOG_START		0x3d0
#define LOG_END			0xf88
#define LOG_WORDS		5
#define LOG_BATCH		80
#define CCI_MAP			0xfa0
#define DVFS_ADVISE(id)		(0x1218 + 4 * (id))
#define DVFS_NO_ADVISE		0x4e4f4144
#define CLUSTER_STATUS(id)	(0x1224 + 4 * (id))
#define CLUSTER_ON		0x43434f4e
#define CLUSTER_OFF		0x43434f46

struct mt6877_cluster {
	struct cpufreq_frequency_table table[MT6877_OPPS + 1];
	cpumask_t cpus;
	unsigned int id;
	unsigned int index;
	unsigned int base;
	unsigned int limit;
	bool online;
	bool opp_registered;
};

struct mt6877_dvfs {
	void __iomem *sram;
	void __iomem *apmixed;
	void __iomem *mcucfg;
	struct mt6877_cluster cluster[MT6877_CLUSTERS];
	unsigned int level;
	unsigned int cci_index;
	bool cci_synced;
	bool enabled;
	bool ptbl_ready;
	bool table_ready;
	bool registered;
	bool suspended;
};

/* The CPUFreq callbacks have no device argument. There is one CSRAM. */
static struct mt6877_dvfs dvfs;
static DEFINE_MUTEX(init_lock);
static DEFINE_RAW_SPINLOCK(dvfs_lock);

static int mt6877_cpu_level(void)
{
	/* _mt_cpufreq_get_cpu_level +0x87beb4, jump data +0x1a361bc. */
	if (!devinfo_ready())
		return -EPROBE_DEFER;
	if (devinfo_get_size() <= 7)
		return -EINVAL;

	switch (get_devinfo_with_index(7) & 0xf) {
	case 2:
		return 2;
	case 3:
		return 0;
	case 4:
		return 3;
	default:
		return 1;
	}
}

static void mt6877_publish_tables(void __iomem *sram, unsigned int level)
{
	const struct mt6877_segment *segment = &segments[level];
	void __iomem *pvt = sram + PVT_BASE;
	unsigned int i, d;

	/* +0x87b464..+0x87b49c. Preserve bytes 0x250..0x29f. */
	writeq_relaxed(0xaa55aa5555aa55aaULL, sram);
	writeq_relaxed(0xaa55aa5555aa55aaULL, sram + 8);
	memset_io(sram + REPO_BASE, 0, CSRAM_SIZE - REPO_BASE);
	writel_relaxed(0x55aa55aa, sram + REPO_BASE);
	writeq_relaxed(0x0000000f0000000fULL, sram + DVFS_BOUNDS(0));

	/* +0x87ad88. Voltages are firmware codes, never microvolts. */
	memset_io(pvt, 0, PVT_SLOTS * PVT_STRIDE);
	mb();
	for (i = 0; i < MT6877_OPPS; i++) {
		for (d = 0; d < MT6877_DOMAINS; d++) {
			const struct mt6877_opp *opp = &segment->domain[d][i];
			void __iomem *reg = pvt + d * PVT_STRIDE + i * 4;
			u32 fv = opp->mhz | ((opp->volt_code & 0xfffU) << 16);
			u32 div = opp->postdiv | ((u32)opp->clkdiv << 16);

			writel_relaxed(fv, reg);
			writel_relaxed(div, reg + PVT_DIV);
		}
	}
	/* The fourth slot is empty but has a terminator in the Image. */
	for (d = 0; d < PVT_SLOTS; d++)
		writel_relaxed(~0U, pvt + d * PVT_STRIDE + PVT_END);
	mb();

	/* +0x87b064 maps 0x1fc bytes, then +0x87b114 writes all 512.
	 * Both the clear and the byte stores lie inside the full resource.
	 */
	memset_io(sram + CCI_MAP, 0, 0x1fc);
	for (i = 0; i < MT6877_CCI_ROWS; i++)
		for (d = 0; d < MT6877_OPPS; d++)
			writeb_relaxed(segment->cci_map[i][d],
				       sram + CCI_MAP + i * MT6877_OPPS + d);
	mb();
}

static int mt6877_dvfs_command(u32 command, u32 level)
{
	u32 data[4] = { command, level, 0, 0 };
	u32 ack;

	/* INIT_PTBL and INIT_STA test transport completion only. */
	return mt6877_mcupm_send_compl(DVFS_CHANNEL, data, ARRAY_SIZE(data),
				       &ack, DVFS_TIMEOUT_MS);
}

static void mt6877_dvfs_log(const u32 *words, size_t nwords, void *priv);

static int mt6877_dvfsp_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct resource res;
	void __iomem *sram;
	u32 change = 0;
	int level, ret;

	if (smp_load_acquire(&dvfs.ptbl_ready))
		return -EBUSY;
	of_property_read_u32(dev->of_node, "change_flag", &change);
	if (change) {
		dev_err(dev, "uncharacterised DT DVFS overrides requested\n");
		return -EOPNOTSUPP;
	}
	ret = of_address_to_resource(dev->of_node, 1, &res);
	if (ret)
		return ret;
	if (res.start != CSRAM_PHYS || resource_size(&res) < CSRAM_SIZE)
		return -EINVAL;
	level = mt6877_cpu_level();
	if (level < 0)
		return level;
	sram = devm_ioremap(dev, res.start, CSRAM_SIZE);
	if (!sram)
		return -ENOMEM;
	/* Channel 1 is usable before the late-init CPU PM handshake on
	 * mailbox 3. mtk_mcupm_is_ready() describes that handshake only.
	 */
	ret = mt6877_mcupm_register_rx(DVFS_CHANNEL, mt6877_dvfs_log, &dvfs);
	if (ret)
		return ret;

	mt6877_publish_tables(sram, level);
	ret = mt6877_dvfs_command(DVFS_INIT_PTBL, 0);
	if (ret) {
		mt6877_mcupm_unregister_rx(DVFS_CHANNEL, &dvfs);
		dev_err(dev, "MCUPM INIT_PTBL failed (%d)\n", ret);
		return ret;
	}

	dvfs.sram = sram;
	dvfs.level = level;
	smp_store_release(&dvfs.ptbl_ready, true);
	dev_info(dev, "MCUPM tables ready, CPU level %d\n", level);
	return 0;
}

static const struct of_device_id mt6877_dvfsp_match[] = {
	{ .compatible = "mediatek,mt6877-dvfsp" },
	{}
};

static struct platform_driver mt6877_dvfsp_driver = {
	.probe = mt6877_dvfsp_probe,
	.driver = {
		.name = "dvfsp",
		.of_match_table = mt6877_dvfsp_match,
		.suppress_bind_attrs = true,
	},
};

static int __init mt6877_dvfsp_init(void)
{
	struct device_node *np;
	/* dvfs_doe +0x304 in Image contains 1 before the DT read. */
	u32 state = 1;

	np = of_find_matching_node(NULL, mt6877_dvfsp_match);
	if (!np)
		return -ENODEV;
	of_property_read_u32(np, "state", &state);
	dvfs.enabled = state && of_device_is_available(np);
	of_node_put(np);
	if (!dvfs.enabled)
		return 0;
	return platform_driver_register(&mt6877_dvfsp_driver);
}
fs_initcall(mt6877_dvfsp_init);

static unsigned int mt6877_cluster_id(unsigned int cpu)
{
	return cpu < 6 ? 0 : 1;
}

/* _mt_cpufreq_tbl_init +0x1be2170. A deferred DVFSP probe can finish
 * later than the device initcall, so the late probe can also do this.
 */
static void mt6877_build_tables(void)
{
	unsigned int d, cpu, i;

	mutex_lock(&init_lock);
	if (dvfs.table_ready)
		goto out;
	for (d = 0; d < MT6877_CLUSTERS; d++) {
		struct mt6877_cluster *cl = &dvfs.cluster[d];
		const struct mt6877_opp *opps = segments[dvfs.level].domain[d];

		cl->id = d;
		cl->base = MT6877_OPPS - 1;
		for_each_possible_cpu(cpu)
			if (cpu < 8 && mt6877_cluster_id(cpu) == d)
				cpumask_set_cpu(cpu, &cl->cpus);
		for (i = 0; i < MT6877_OPPS; i++) {
			cl->table[i].driver_data = i;
			cl->table[i].frequency = opps[i].mhz * 1000;
		}
		cl->table[i].driver_data = i;
		cl->table[i].frequency = CPUFREQ_TABLE_END;
	}
	dvfs.table_ready = true;
out:
	mutex_unlock(&init_lock);
}

static int __init mt6877_freq_table_init(void)
{
	if (smp_load_acquire(&dvfs.ptbl_ready))
		mt6877_build_tables();
	return 0;
}
device_initcall(mt6877_freq_table_init);

/* +0x87b8fc and +0x87ba14. Round down to MHz before dividing. */
static unsigned int mt6877_pll_frequency(unsigned int id)
{
	static const u16 pll[] = { 0x20c, 0x21c, 0x23c };
	static const u16 divider[] = { 0xa2a0, 0xa2a4, 0xa2e0 };
	u32 con1 = readl_relaxed(dvfs.apmixed + pll[id]);
	u32 div = readl_relaxed(dvfs.mcucfg + divider[id]);
	unsigned int khz, post;

	khz = (((con1 & 0x3fffff) * 26) >> 14) * 1000;
	post = (con1 >> 24) & 7;
	khz >>= min(post, 4U);

	switch ((div >> 17) & 31) {
	case 9:
		return khz * 3 / 4;
	case 10:
	case 27:
		return khz / 2;
	case 11:
		return khz / 4;
	case 17:
		return khz * 4 / 5;
	case 18:
		return khz * 3 / 5;
	case 19:
		return khz * 2 / 5;
	case 20:
		return khz / 5;
	case 25:
		return khz * 5 / 6;
	case 26:
		return khz * 4 / 6;
	case 28:
		return khz / 3;
	case 29:
		return khz / 6;
	default:
		return khz;
	}
}

static unsigned int mt6877_sync_index(unsigned int id)
{
	const struct mt6877_opp *opps = segments[dvfs.level].domain[id];
	unsigned int khz = mt6877_pll_frequency(id);
	int i;

	for (i = MT6877_OPPS - 1; i >= 0; i--)
		if (khz <= opps[i].mhz * 1000U)
			return i;

	pr_warn("mt-cpufreq: domain %u PLL %u kHz exceeds OPP0\n", id, khz);
	return 0;
}

static void mt6877_cluster_power(struct mt6877_cluster *cl, bool online)
{
	cl->online = online;
	writel_relaxed(online ? CLUSTER_ON : CLUSTER_OFF,
		       dvfs.sram + CLUSTER_STATUS(cl->id));
	mb();
}

static void mt6877_register_energy_model(struct mt6877_cluster *cl,
					 struct device *dev)
{
	struct em_data_callback cb = EM_DATA_CB(of_dev_pm_opp_get_cpu_power);
	cpumask_t shared;
	int ret;

	if (cl->opp_registered)
		return;
	cpumask_clear(&shared);
	ret = dev_pm_opp_of_get_sharing_cpus(dev, &shared);
	if (ret || !cpumask_equal(&shared, &cl->cpus)) {
		dev_warn(dev, "OPP sharing does not match MT6877 cluster %u\n",
			 cl->id);
		return;
	}

	/* DT OPPs feed the energy model only. The firmware and the
	 * frequency table always use the selected silicon segment.
	 */
	ret = dev_pm_opp_of_cpumask_add_table(&shared);
	if (ret) {
		dev_warn(dev, "cannot add OPP table (%d)\n", ret);
		return;
	}
	cl->opp_registered = true;
	if (IS_ENABLED(CONFIG_ENERGY_MODEL)) {
		ret = em_register_perf_domain(&shared, MT6877_OPPS, &cb);
		if (ret)
			dev_warn(dev, "cannot register energy model (%d)\n", ret);
	}
}

static int mt6877_policy_init(struct cpufreq_policy *policy)
{
	struct device *dev = get_cpu_device(policy->cpu);
	struct mt6877_cluster *cl;
	unsigned long flags;
	int ret;

	if (!dev || policy->cpu >= 8)
		return -ENODEV;
	cl = &dvfs.cluster[mt6877_cluster_id(policy->cpu)];
	cpumask_copy(policy->cpus, &cl->cpus);
	policy->shared_type = CPUFREQ_SHARED_TYPE_ANY;
	policy->cpuinfo.transition_latency = 1000;
	policy->freq_table = cl->table;
	policy->driver_data = cl;
	policy->fast_switch_possible = true;
	ret = cpufreq_frequency_table_cpuinfo(policy, cl->table);
	if (ret)
		return ret;

	raw_spin_lock_irqsave(&dvfs_lock, flags);
	cl->index = mt6877_sync_index(cl->id);
	policy->cur = cl->table[cl->index].frequency;
	policy->min = cl->table[cl->base].frequency;
	policy->max = cl->table[cl->limit].frequency;
	if (!dvfs.cci_synced) {
		dvfs.cci_index = mt6877_sync_index(MT6877_CCI);
		dvfs.cci_synced = true;
	}
	mt6877_cluster_power(cl, true);
	raw_spin_unlock_irqrestore(&dvfs_lock, flags);

	mt6877_register_energy_model(cl, dev);
	return 0;
}

static int mt6877_policy_exit(struct cpufreq_policy *policy)
{
	struct mt6877_cluster *cl = policy->driver_data;
	unsigned long flags;

	/* The core calls exit when the last CPU of this policy leaves. */
	raw_spin_lock_irqsave(&dvfs_lock, flags);
	if (cl->online)
		mt6877_cluster_power(cl, false);
	raw_spin_unlock_irqrestore(&dvfs_lock, flags);
	return 0;
}

static int mt6877_verify(struct cpufreq_policy *policy)
{
	struct mt6877_cluster *cl = policy->driver_data;
	unsigned long flags;

	raw_spin_lock_irqsave(&dvfs_lock, flags);
	cpufreq_verify_within_limits(policy, cl->table[cl->base].frequency,
				     cl->table[cl->limit].frequency);
	raw_spin_unlock_irqrestore(&dvfs_lock, flags);
	return cpufreq_generic_frequency_table_verify(policy);
}

static unsigned int mt6877_get(unsigned int cpu)
{
	struct mt6877_cluster *cl;
	unsigned long flags;
	unsigned int khz;

	if (cpu >= 8)
		return 0;
	cl = &dvfs.cluster[mt6877_cluster_id(cpu)];
	raw_spin_lock_irqsave(&dvfs_lock, flags);
	khz = cl->table[cl->index].frequency;
	raw_spin_unlock_irqrestore(&dvfs_lock, flags);
	return khz;
}

#ifdef CONFIG_MTK_MT6877_CPU_COOLING
/* mt_ppm_thermal_get_cur_power +0x88c67c reads the online subset
 * and mt_cpufreq_get_cur_phy_freq_no_lock +0x8792e8 uses this cache.
 */
int mt6877_cpu_status(struct mt6877_cpu_status *status)
{
	unsigned long flags;
	unsigned int id;
	cpumask_t cpus;
	int ret = 0;

	lockdep_assert_cpus_held();
	if (!smp_load_acquire(&dvfs.registered))
		return -EAGAIN;
	raw_spin_lock_irqsave(&dvfs_lock, flags);
	if (dvfs.suspended) {
		ret = -EAGAIN;
		goto out;
	}
	status->level = dvfs.level;
	for (id = 0; id < MT6877_CLUSTERS; id++) {
		struct mt6877_cluster *cl = &dvfs.cluster[id];

		cpumask_and(&cpus, &cl->cpus, cpu_online_mask);
		status->online[id] = cpumask_weight(&cpus);
		status->index[id] = cl->index;
		if (status->online[id] && !cl->online)
			ret = -EAGAIN;
	}
out:
	raw_spin_unlock_irqrestore(&dvfs_lock, flags);
	return ret;
}

/* PPM client +0x876224, cpuhvfs_set_min_max and write_advise_freq
 * +0x87a4a8..+0x87a510. The thermal policy supplies only upper limits.
 * The firmware returns effective limits through its ordinary journal.
 */
int mt6877_cpu_apply_limits(const unsigned int limit[2])
{
	unsigned long flags;
	unsigned int id;

	lockdep_assert_cpus_held();
	if (!smp_load_acquire(&dvfs.registered))
		return -EAGAIN;
	for (id = 0; id < MT6877_CLUSTERS; id++)
		if (limit[id] >= MT6877_OPPS)
			return -EINVAL;

	raw_spin_lock_irqsave(&dvfs_lock, flags);
	if (dvfs.suspended) {
		raw_spin_unlock_irqrestore(&dvfs_lock, flags);
		return -EAGAIN;
	}
	for (id = 0; id < MT6877_CLUSTERS; id++) {
		writel_relaxed((limit[id] << 16) | (MT6877_OPPS - 1),
			       dvfs.sram + DVFS_BOUNDS(id));
		mb();
		writel_relaxed(DVFS_NO_ADVISE, dvfs.sram + DVFS_ADVISE(id));
		mb();
	}
	raw_spin_unlock_irqrestore(&dvfs_lock, flags);
	return 0;
}
#endif

/* mt_cpufreq_find_close_freq (+0x878d78) selects the lowest OPP at
 * or above the requested frequency in a descending table.
 */
static unsigned int mt6877_resolve(struct cpufreq_policy *policy,
				   unsigned int khz)
{
	int i = cpufreq_frequency_table_target(policy, khz, CPUFREQ_RELATION_L);

	if (i < 0 || i >= MT6877_OPPS)
		return 0;
	return policy->freq_table[i].frequency;
}

static int mt6877_request(struct cpufreq_policy *policy, unsigned int khz,
			  unsigned int relation, bool fast)
{
	struct mt6877_cluster *cl = policy->driver_data;
	unsigned long flags;
	int i;

	i = cpufreq_frequency_table_target(policy, khz, relation);
	if (i < 0 || i >= MT6877_OPPS)
		return -EINVAL;

	raw_spin_lock_irqsave(&dvfs_lock, flags);
	if (dvfs.suspended || !cl->online) {
		raw_spin_unlock_irqrestore(&dvfs_lock, flags);
		return -EPERM;
	}
	i = clamp_t(unsigned int, i, cl->limit, cl->base);
	khz = cl->table[i].frequency;
	arch_set_freq_scale(policy->cpus, khz, policy->cpuinfo.max_freq);
	writel_relaxed(i, dvfs.sram + DVFS_TARGET(cl->id));
	mb();
	/* sugov_fast_switch updates policy->cur upon return. The ordinary
	 * path waits for the MCUPM notification before updating the cache.
	 */
	if (fast)
		cl->index = i;
	raw_spin_unlock_irqrestore(&dvfs_lock, flags);

	return khz;
}

static int mt6877_target(struct cpufreq_policy *policy, unsigned int khz,
			 unsigned int relation)
{
	int ret = mt6877_request(policy, khz, relation, false);

	return ret < 0 ? ret : 0;
}

static unsigned int mt6877_fast_switch(struct cpufreq_policy *policy,
				       unsigned int khz)
{
	int ret = mt6877_request(policy, khz, CPUFREQ_RELATION_L, true);

	return ret < 0 ? 0 : ret;
}

static struct cpufreq_driver mt6877_cpufreq_driver = {
	.name = "mt-cpufreq",
	.flags = CPUFREQ_ASYNC_NOTIFICATION,
	.init = mt6877_policy_init,
	.exit = mt6877_policy_exit,
	.verify = mt6877_verify,
	.get = mt6877_get,
	.target = mt6877_target,
	.resolve_freq = mt6877_resolve,
	.fast_switch = mt6877_fast_switch,
	.attr = cpufreq_generic_attr,
};

/* Ripi_cpu_dvfs_thread +0x8797ec uses the bounds in the last record.
 * The firmware numbers operating points from highest to lowest frequency.
 */
static void mt6877_update_cluster(struct mt6877_cluster *cl, u32 word)
{
	struct cpufreq_freqs freqs = {};
	struct cpufreq_policy *policy;
	unsigned int limit = (word >> 4) & 0xf;
	unsigned int base = (word >> 8) & 0xf;
	unsigned int cpu, index;
	unsigned long flags;
	bool changed = false;

	cpu = cpumask_any_and(&cl->cpus, cpu_online_mask);
	if (cpu >= nr_cpu_ids)
		return;
	policy = cpufreq_cpu_get(cpu);
	if (!policy)
		return;

	down_write(&policy->rwsem);
	if (policy->driver_data != cl || !policy->governor ||
	    cpumask_empty(policy->cpus))
		goto unlock;

	/* +0x879848 clamps policy->min to policy->max on crossing. */
	base = max(base, limit);
	raw_spin_lock_irqsave(&dvfs_lock, flags);
	if (!cl->online || dvfs.suspended) {
		raw_spin_unlock_irqrestore(&dvfs_lock, flags);
		goto unlock;
	}
	changed = limit != cl->limit || base != cl->base;
	cl->base = base;
	cl->limit = limit;

	/* The factory scheduler stores its selected frequency directly in
	 * policy->cur. Without fast switching the common governor cannot do
	 * that. Use the firmware's current index (+0x879190, +0x87a578)
	 * for that case, never the pending request in DVFS_TARGET.
	 */
	if (policy->fast_switch_enabled) {
		index = cl->index;
	} else {
		int actual = readl(dvfs.sram + DVFS_CURRENT(cl->id));

		index = clamp(actual, 0, MT6877_OPPS - 1);
	}
	cl->index = clamp(index, limit, base);
	freqs.old = READ_ONCE(policy->cur);
	freqs.new = cl->table[cl->index].frequency;
	raw_spin_unlock_irqrestore(&dvfs_lock, flags);

	if (!policy->fast_switch_enabled && freqs.old != freqs.new) {
		cpufreq_freq_transition_begin(policy, &freqs);
		cpufreq_freq_transition_end(policy, &freqs, 0);
	}
	cpu = policy->cpu;
unlock:
	up_write(&policy->rwsem);
	cpufreq_cpu_put(policy);
	/* Re-apply core/user constraints without recursively taking rwsem. */
	if (changed)
		cpufreq_update_policy(cpu);
}

static void mt6877_dvfs_log(const u32 *words, size_t nwords, void *priv)
{
	struct mt6877_dvfs *ctx = priv;
	const unsigned int stride = LOG_WORDS * sizeof(u32);
	const unsigned int ring = LOG_END - LOG_START;
	unsigned int start, end, len, last, i;
	u32 records[MT6877_CLUSTERS];

	if (!smp_load_acquire(&ctx->registered) || nwords < 2)
		return;

	/* The mailbox also carries INIT replies. Check both endpoints
	 * before any MMIO, including alignment to a five-word record.
	 */
	start = words[0] - LOG_START;
	end = words[1] - LOG_START;
	if (start >= ring || end >= ring || start % stride || end % stride ||
	    start == end)
		return;

	len = end > start ? end - start : ring + end - start;
	len = min(len, LOG_BATCH * stride);
	last = LOG_START + (start + len - stride) % ring;
	/* Timestamp (two words), little, big, CCI. Only the last CPU
	 * bounds survive the factory parser. Snapshot both before sleeping.
	 */
	for (i = 0; i < MT6877_CLUSTERS; i++)
		records[i] = readl(ctx->sram + last + (2 + i) * sizeof(u32));
	for (i = 0; i < MT6877_CLUSTERS; i++)
		mt6877_update_cluster(&ctx->cluster[i], records[i]);
}

static int mt6877_dvfs_pm(struct notifier_block *nb, unsigned long event,
			   void *data)
{
	unsigned long flags;

	switch (event) {
	case PM_SUSPEND_PREPARE:
	case PM_POST_SUSPEND:
		raw_spin_lock_irqsave(&dvfs_lock, flags);
		dvfs.suspended = event == PM_SUSPEND_PREPARE;
		raw_spin_unlock_irqrestore(&dvfs_lock, flags);
		return NOTIFY_OK;
	case PM_HIBERNATION_PREPARE:
	case PM_POST_HIBERNATION:
		return NOTIFY_OK;
	default:
		return NOTIFY_DONE;
	}
}

static struct notifier_block mt6877_dvfs_nb = {
	.notifier_call = mt6877_dvfs_pm,
};

static void __iomem *mt6877_map_pll(struct device *dev, const char *compatible,
				    resource_size_t size)
{
	struct device_node *np;
	struct resource res;
	void __iomem *base;
	int ret;

	np = of_find_compatible_node(NULL, NULL, compatible);
	if (!np)
		return ERR_PTR(-ENODEV);
	ret = of_address_to_resource(np, 0, &res);
	of_node_put(np);
	if (ret)
		return ERR_PTR(ret);
	if (resource_size(&res) < size)
		return ERR_PTR(-EINVAL);

	/* APMIXEDSYS is shared with the clock controller. */
	base = devm_ioremap(dev, res.start, size);
	return base ? base : ERR_PTR(-ENOMEM);
}

static int mt6877_cpufreq_probe(struct platform_device *pdev)
{
	static const char * const supplies[] = {
		"proc1", "proc2", "sram_proc1", "sram_proc2",
	};
	struct device *dev = &pdev->dev;
	void __iomem *apmixed, *mcucfg;
	unsigned int i;
	int ret;

	if (smp_load_acquire(&dvfs.registered))
		return -EBUSY;
	if (!smp_load_acquire(&dvfs.ptbl_ready) || !get_cpu_device(0))
		return -EPROBE_DEFER;
	mt6877_build_tables();

	apmixed = mt6877_map_pll(dev, "mediatek,mt6877-apmixedsys", 0x1000);
	if (IS_ERR(apmixed))
		return PTR_ERR(apmixed);
	mcucfg = mt6877_map_pll(dev, "mediatek,mcucfg-dvfs", 0x10000);
	if (IS_ERR(mcucfg))
		return PTR_ERR(mcucfg);

	/* Keep the managed handles until shutdown. The AP never programs
	 * these rails. Wait for all four providers before INIT_STA.
	 */
	for (i = 0; i < ARRAY_SIZE(supplies); i++) {
		struct regulator *reg;

		reg = devm_regulator_get_optional(dev, supplies[i]);
		if (IS_ERR(reg))
			return PTR_ERR(reg);
	}

	ret = mt6877_dvfs_command(DVFS_INIT_STA, dvfs.level);
	if (ret) {
		dev_err(dev, "MCUPM INIT_STA failed (%d)\n", ret);
		return ret;
	}
	writel_relaxed(1, dvfs.sram + SCHED_DVFS_DISABLE);
	mb();
	dvfs.apmixed = apmixed;
	dvfs.mcucfg = mcucfg;
	ret = register_pm_notifier(&mt6877_dvfs_nb);
	if (ret)
		return ret;
	ret = cpufreq_register_driver(&mt6877_cpufreq_driver);
	if (ret) {
		unregister_pm_notifier(&mt6877_dvfs_nb);
		return ret;
	}
	smp_store_release(&dvfs.registered, true);
	return 0;
}

static const struct of_device_id mt6877_cpufreq_match[] = {
	{ .compatible = "mediatek,mt-cpufreq" },
	{}
};

static struct platform_driver mt6877_cpufreq = {
	.probe = mt6877_cpufreq_probe,
	.driver = {
		.name = "mt-cpufreq",
		.of_match_table = mt6877_cpufreq_match,
		.suppress_bind_attrs = true,
	},
};

static int __init mt6877_cpufreq_init(void)
{
	if (!dvfs.enabled)
		return 0;
	return platform_driver_register(&mt6877_cpufreq);
}
late_initcall(mt6877_cpufreq_init);

MODULE_DESCRIPTION("MediaTek MT6877 CPU DVFS through MCUPM");
MODULE_LICENSE("GPL v2");
