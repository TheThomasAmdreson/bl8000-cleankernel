/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _BL8000_CHARGE_BOARD_H
#define _BL8000_CHARGE_BOARD_H

/* Match values, not phandle numbers. A stale profile is diagnostic only. */
struct bp_cell {
	const char *key;
	u32 value;
};

static bool bp_cells(struct device_node *np, const struct bp_cell *fields,
		     size_t count)
{
	unsigned int i;
	u32 value;

	if (!np || !of_device_is_available(np))
		return false;
	for (i = 0; i < count; i++)
		if (of_property_count_u32_elems(np, fields[i].key) != 1 ||
		    of_property_read_u32(np, fields[i].key, &value) ||
		    value != fields[i].value)
			return false;
	return true;
}

static bool bp_profile(struct mt6360_bc12 *bc)
{
	static const struct bp_cell input[] = {
		{ "usb_charger_current_suspend", 0 },
		{ "usb_charger_current_unconfigured", 70000 },
		{ "usb_charger_current_configured", 500000 },
		{ "usb_charger_current", 500000 },
		{ "charging_host_charger_current", 1500000 },
		{ "ac_charger_input_current", 2000000 },
		{ "ac_charger_current", 2000000 },
		{ "non_std_ac_charger_current", 2000000 },
		{ "battery_cv", BP_BAT_CV_UV },
		{ "max_charger_voltage", BP_INPUT_MAX_UV },
		{ "min_charger_voltage", 4500000 },
		{ "min_charger_voltage_1", 4400000 },
		{ "min_charger_voltage_2", 4200000 },
		{ "pd_vbus_low_bound", 5000000 },
		{ "pd_vbus_upper_bound", 5000000 },
		{ "temp_t0_thres", 0 }, { "temp_t1_thres", 0 },
		{ "temp_t1_thres_plus_x_degree", 6 },
		{ "temp_t2_thres", 10 },
		{ "temp_t2_thres_plus_x_degree", 16 },
		{ "temp_t3_thres", 45 },
		{ "temp_t3_thres_minus_x_degree", 39 },
		{ "temp_t4_thres", 50 },
		{ "temp_t4_thres_minus_x_degree", 47 },
		{ "jeita_temp_t1_to_t2_cv", 4240000 },
		{ "jeita_temp_t3_to_t4_cv", 4240000 },
	};
	static const struct bp_cell chg[] = {
		{ "aicr", 500000 }, { "ichg", 2000000 },
		{ "cv", BP_BAT_CV_UV }, { "mivr", 4400000 },
		{ "safety_timer", 12 }, { "en_te", 1 },
		{ "en_wdt", 1 }, { "en_otg_wdt", 1 },
		{ "aicc_once", 1 }, { "bc12_sel", 0 },
	};
	static const struct bp_cell out[] = {
		{ "regulator-min-microvolt", 4425000 },
		{ "regulator-max-microvolt", 5825000 },
		{ "regulator-min-microamp", 500000 },
		{ "regulator-max-microamp", 3000000 },
	};
	struct device_node *np, *rail;
	const char *name;
	bool match;

	if (!of_machine_is_compatible("mediatek,MT6877") ||
	    strcmp(bc->desc.name, "primary_chg"))
		return false;

	np = of_find_node_by_path("/charger");
	match = bp_cells(np, input, ARRAY_SIZE(input)) &&
		of_device_is_compatible(np, "mediatek,charger") &&
		!of_property_read_string(np, "algorithm_name", &name) &&
		!strcmp(name, "SwitchCharging2") &&
		of_property_read_bool(np, "enable_type_c") &&
		of_property_read_bool(np, "enable_dynamic_mivr") &&
		of_property_read_bool(np, "power_path_support");
	of_node_put(np);
	if (!match)
		return false;

	np = bc->dev->of_node;
	if (!bp_cells(np, chg, ARRAY_SIZE(chg)) ||
	    !of_device_is_compatible(np, "mediatek,mt6360_pmu_chg"))
		return false;

	rail = of_get_child_by_name(np, "usb-otg-vbus");
	match = bp_cells(rail, out, ARRAY_SIZE(out)) &&
		!of_property_read_string(rail, "regulator-name", &name) &&
		!strcmp(name, "usb-otg-vbus");
	of_node_put(rail);
	return match;
}

static bool bp_pe_profile(void)
{
	static const struct bp_cell limits[] = {
		{ "vbat_cv", 4450 }, { "start_soc_min", 0 },
		{ "start_soc_max", 80 }, { "start_vbat_max", 4300 },
		{ "idvchg_term", 1000 }, { "idvchg_step", 50 },
		{ "idvchg_ss_init", 1000 }, { "idvchg_ss_step", 250 },
		{ "idvchg_ss_step1", 100 }, { "idvchg_ss_step2", 50 },
		{ "idvchg_ss_step1_vbat", 4000 },
		{ "idvchg_ss_step2_vbat", 4200 },
		{ "vta_cap_min", BP_TA_MIN_MV },
		{ "vta_cap_max", BP_TA_MAX_MV },
		{ "ita_cap_min", BP_TA_MIN_MA },
		{ "ta_blanking", 400 }, { "ircmp_rbat", BP_IR_MOHM },
		{ "vta_step", BP_TA_STEP_MV }, { "ifod_threshold", 200 },
	};
	static const u32 currents[] = { 3000, 2500, 2000, 1500 };
	static const u32 cable[] = { 275, 300, 375, 500 };
	struct device_node *np, *pps;
	u32 levels[4];
	const char *name;
	bool match;

	np = of_find_node_by_path("/charger");
	match = np && of_property_read_bool(np, "enable_pe_5");
	of_node_put(np);
	if (!match)
		return false;
	np = of_find_node_by_path("/odm/mtk_pe50");
	pps = np && np->parent ?
		of_get_child_by_name(np->parent, "pca_pps_ta") : NULL;
	match = bp_cells(np, limits, ARRAY_SIZE(limits)) &&
		of_property_count_strings(np, "support_ta") == 1 &&
		!of_property_read_string(np, "support_ta", &name) &&
		!strcmp(name, "pca_ta_pps") &&
		of_property_count_u32_elems(np, "ita_level") == 4 &&
		!of_property_read_u32_array(np, "ita_level", levels, 4) &&
		!memcmp(levels, currents, sizeof(levels)) &&
		of_property_count_u32_elems(np, "rcable_level") == 4 &&
		!of_property_read_u32_array(np, "rcable_level", levels, 4) &&
		!memcmp(levels, cable, sizeof(levels)) &&
		of_device_is_available(pps) &&
		of_device_is_compatible(pps, "richtek,pca_pps_ta") &&
		of_property_read_bool(pps, "force_cv") &&
		!of_property_read_u32(pps, "ita_min", levels) &&
		levels[0] == BP_TA_MIN_MA;
	of_node_put(pps);
	of_node_put(np);
	return match;
}
#endif
