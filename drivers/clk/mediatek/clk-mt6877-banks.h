/* SPDX-License-Identifier: GPL-2.0-only */
/* BL8000 peripheral clock descriptors, in provider registration order. */

#ifdef CONFIG_COMMON_CLK_MT6877_APU
static const struct mt6877_gate_desc apu0_clks[] = {
	[CLK_APU0_APU] = { "apu0_apu", "dsp1_ck",
		0x100, 0x108, 0x104, 0 },
	[CLK_APU0_AXI_M] = { "apu0_axi_m", "dsp1_ck",
		0x100, 0x108, 0x104, 1 },
	[CLK_APU0_JTAG] = { "apu0_jtag", "dsp1_ck",
		0x100, 0x108, 0x104, 2 },
};

static const struct mt6877_gate_bank apu0_bank = {
	.desc = apu0_clks,
	.num = ARRAY_SIZE(apu0_clks),
	.power = { 0x178, 0x178, 0x20 },
};

static const struct mt6877_gate_desc apu1_clks[] = {
	[CLK_APU1_APU] = { "apu1_apu", "dsp2_ck",
		0x100, 0x108, 0x104, 0 },
	[CLK_APU1_AXI_M] = { "apu1_axi_m", "dsp2_ck",
		0x100, 0x108, 0x104, 1 },
	[CLK_APU1_JTAG] = { "apu1_jtag", "dsp2_ck",
		0x100, 0x108, 0x104, 2 },
};

static const struct mt6877_gate_bank apu1_bank = {
	.desc = apu1_clks,
	.num = ARRAY_SIZE(apu1_clks),
	.power = { 0x178, 0x178, 0x20 },
};

static const struct mt6877_gate_desc apuv_clks[] = {
	[CLK_APUV_AHB] = { "apuv_ahb", "clk_null",
		0x000, 0x008, 0x004, 0 },
	[CLK_APUV_AXI] = { "apuv_axi", "clk_null",
		0x000, 0x008, 0x004, 1 },
	[CLK_APUV_ADL] = { "apuv_adl", "clk_null",
		0x000, 0x008, 0x004, 2 },
	[CLK_APUV_QOS] = { "apuv_qos", "clk_null",
		0x000, 0x008, 0x004, 3 },
};

static const struct mt6877_gate_bank apuv_bank = {
	.desc = apuv_clks,
	.num = ARRAY_SIZE(apuv_clks),
	.power = { 0x178, 0x178, 0x20 },
};

static const struct mt6877_gate_desc apu_conn1_clks[] = {
	[CLK_APU_CONN1_AXI] = { "apu_conn1_axi", "dsp_ck",
		0x000, 0x008, 0x004, 0 },
	[CLK_APU_CONN1_EDMA_0] = { "apu_conn1_edma_0", "dsp_ck",
		0x000, 0x008, 0x004, 1 },
	[CLK_APU_CONN1_EDMA_1] = { "apu_conn1_edma_1", "dsp_ck",
		0x000, 0x008, 0x004, 2 },
	[CLK_APU_CONN1_IOMMU_0] = { "apu_conn1_iommu_0", "dsp7_ck",
		0x000, 0x008, 0x004, 4 },
	[CLK_APU_CONN1_IOMMU_1] = { "apu_conn1_iommu_1", "dsp_ck",
		0x000, 0x008, 0x004, 5 },
};

static const struct mt6877_gate_bank apu_conn1_bank = {
	.desc = apu_conn1_clks,
	.num = ARRAY_SIZE(apu_conn1_clks),
	.power = { 0x178, 0x178, 0x20 },
};

static const struct mt6877_gate_desc apu_conn2_clks[] = {
	[CLK_APU_CONN2_AHB] = { "apu_conn2_ahb", "dsp_ck",
		0x000, 0x008, 0x004, 1 },
	[CLK_APU_CONN2_AXI] = { "apu_conn2_axi", "dsp_ck",
		0x000, 0x008, 0x004, 2 },
	[CLK_APU_CONN2_ISP] = { "apu_conn2_isp", "dsp_ck",
		0x000, 0x008, 0x004, 3 },
	[CLK_APU_CONN2_CAM_ADL] = { "apu_conn2_cam_adl", "dsp_ck",
		0x000, 0x008, 0x004, 4 },
	[CLK_APU_CONN2_IMG_ADL] = { "apu_conn2_img_adl", "dsp_ck",
		0x000, 0x008, 0x004, 5 },
	[CLK_APU_CONN2_EMI_26M] = { "apu_conn2_emi_26m", "dsp_ck",
		0x000, 0x008, 0x004, 6 },
	[CLK_APU_CONN2_VPU_UDI] = { "apu_conn2_vpu_udi", "dsp_ck",
		0x000, 0x008, 0x004, 7 },
	[CLK_APU_CONN2_EDMA_0] = { "apu_conn2_edma_0", "dsp_ck",
		0x000, 0x008, 0x004, 8 },
	[CLK_APU_CONN2_EDMA_1] = { "apu_conn2_edma_1", "dsp_ck",
		0x000, 0x008, 0x004, 9 },
	[CLK_APU_CONN2_EDMAL_0] = { "apu_conn2_edmal_0", "dsp_ck",
		0x000, 0x008, 0x004, 10 },
	[CLK_APU_CONN2_EDMAL_1] = { "apu_conn2_edmal_1", "dsp_ck",
		0x000, 0x008, 0x004, 11 },
	[CLK_APU_CONN2_MNOC] = { "apu_conn2_mnoc", "dsp_ck",
		0x000, 0x008, 0x004, 12 },
	[CLK_APU_CONN2_TCM] = { "apu_conn2_tcm", "dsp_ck",
		0x000, 0x008, 0x004, 13 },
	[CLK_APU_CONN2_MD32] = { "apu_conn2_md32", "dsp_ck",
		0x000, 0x008, 0x004, 14 },
	[CLK_APU_CONN2_IOMMU_0] = { "apu_conn2_iommu_0", "dsp7_ck",
		0x000, 0x008, 0x004, 15 },
	[CLK_APU_CONN2_IOMMU_1] = { "apu_conn2_iommu_1", "dsp7_ck",
		0x000, 0x008, 0x004, 16 },
	[CLK_APU_CONN2_MD32_32K] = { "apu_conn2_md32_32k", "dsp_ck",
		0x000, 0x008, 0x004, 17 },
	[CLK_APU_CONN2_CPE] = { "apu_conn2_cpe", "dsp_ck",
		0x000, 0x008, 0x004, 18 },
};

static const struct mt6877_gate_bank apu_conn2_bank = {
	.desc = apu_conn2_clks,
	.num = ARRAY_SIZE(apu_conn2_clks),
	.power = { 0x178, 0x178, 0x20 },
};

static const struct mt6877_gate_desc apum0_clks[] = {
	[CLK_APUM0_MDLA_CG0] = { "apum0_mdla_cg0", "dsp4_ck",
		0x000, 0x008, 0x004, 0 },
	[CLK_APUM0_MDLA_CG1] = { "apum0_mdla_cg1", "dsp4_ck",
		0x000, 0x008, 0x004, 1 },
	[CLK_APUM0_MDLA_CG2] = { "apum0_mdla_cg2", "dsp4_ck",
		0x000, 0x008, 0x004, 2 },
	[CLK_APUM0_MDLA_CG3] = { "apum0_mdla_cg3", "dsp4_ck",
		0x000, 0x008, 0x004, 3 },
	[CLK_APUM0_MDLA_CG4] = { "apum0_mdla_cg4", "dsp4_ck",
		0x000, 0x008, 0x004, 4 },
	[CLK_APUM0_MDLA_CG5] = { "apum0_mdla_cg5", "dsp4_ck",
		0x000, 0x008, 0x004, 5 },
	[CLK_APUM0_MDLA_CG6] = { "apum0_mdla_cg6", "dsp4_ck",
		0x000, 0x008, 0x004, 6 },
	[CLK_APUM0_MDLA_CG7] = { "apum0_mdla_cg7", "dsp4_ck",
		0x000, 0x008, 0x004, 7 },
	[CLK_APUM0_MDLA_CG8] = { "apum0_mdla_cg8", "dsp4_ck",
		0x000, 0x008, 0x004, 8 },
	[CLK_APUM0_MDLA_CG9] = { "apum0_mdla_cg9", "dsp4_ck",
		0x000, 0x008, 0x004, 9 },
	[CLK_APUM0_MDLA_CG10] = { "apum0_mdla_cg10", "dsp4_ck",
		0x000, 0x008, 0x004, 10 },
	[CLK_APUM0_MDLA_CG11] = { "apum0_mdla_cg11", "dsp4_ck",
		0x000, 0x008, 0x004, 11 },
	[CLK_APUM0_MDLA_CG12] = { "apum0_mdla_cg12", "dsp4_ck",
		0x000, 0x008, 0x004, 12 },
	[CLK_APUM0_APB] = { "apum0_apb", "dsp4_ck",
		0x000, 0x008, 0x004, 19 },
	[CLK_APUM0_AXI_M] = { "apum0_axi_m", "dsp4_ck",
		0x000, 0x008, 0x004, 20 },
};

static const struct mt6877_gate_bank apum0_bank = {
	.desc = apum0_clks,
	.num = ARRAY_SIZE(apum0_clks),
	.power = { 0x178, 0x178, 0x20 },
};

static const struct of_device_id apu_match[] = {
	{ .compatible = "mediatek,mt6877-apu0", .data = &apu0_bank },
	{ .compatible = "mediatek,mt6877-apu1", .data = &apu1_bank },
	{ .compatible = "mediatek,mt6877-apu_vcore", .data = &apuv_bank },
	{ .compatible = "mediatek,mt6877-apu_conn1", .data = &apu_conn1_bank },
	{ .compatible = "mediatek,mt6877-apu_conn2", .data = &apu_conn2_bank },
	{ .compatible = "mediatek,mt6877-apu_mdla0", .data = &apum0_bank },
	{ }
};
MT6877_GATE_DRIVER(apu);
#endif

#ifdef CONFIG_COMMON_CLK_MT6877_AUDIOSYS
static const struct mt6877_gate_desc audsys_clks[] = {
	[CLK_AUD_AFE] = { "aud_afe", "audio_ck",
		0x000, 0x000, 0x000, 2 },
	[CLK_AUD_22M] = { "aud_22m", "aud_engen1_ck",
		0x000, 0x000, 0x000, 8 },
	[CLK_AUD_24M] = { "aud_24m", "aud_engen2_ck",
		0x000, 0x000, 0x000, 9 },
	[CLK_AUD_APLL2_TUNER] = { "aud_apll2_tuner", "aud_engen2_ck",
		0x000, 0x000, 0x000, 18 },
	[CLK_AUD_APLL_TUNER] = { "aud_apll_tuner", "aud_engen1_ck",
		0x000, 0x000, 0x000, 19 },
	[CLK_AUD_TDM_CK] = { "aud_tdm_ck", "aud_1_ck",
		0x000, 0x000, 0x000, 20 },
	[CLK_AUD_ADC] = { "aud_adc", "audio_ck",
		0x000, 0x000, 0x000, 24 },
	[CLK_AUD_DAC] = { "aud_dac", "audio_ck",
		0x000, 0x000, 0x000, 25 },
	[CLK_AUD_DAC_PREDIS] = { "aud_dac_predis", "audio_ck",
		0x000, 0x000, 0x000, 26 },
	[CLK_AUD_TML] = { "aud_tml", "audio_ck",
		0x000, 0x000, 0x000, 27 },
	[CLK_AUD_NLE] = { "aud_nle", "audio_ck",
		0x000, 0x000, 0x000, 28 },
	[CLK_AUD_CONNSYS_I2S_ASRC] = { "aud_connsys_i2s_asrc", "audio_ck",
		0x004, 0x004, 0x004, 12 },
	[CLK_AUD_GENERAL1_ASRC] = { "aud_general1_asrc", "audio_ck",
		0x004, 0x004, 0x004, 13 },
	[CLK_AUD_GENERAL2_ASRC] = { "aud_general2_asrc", "audio_ck",
		0x004, 0x004, 0x004, 14 },
	[CLK_AUD_DAC_HIRES] = { "aud_dac_hires", "audio_h_ck",
		0x004, 0x004, 0x004, 15 },
	[CLK_AUD_ADC_HIRES] = { "aud_adc_hires", "audio_h_ck",
		0x004, 0x004, 0x004, 16 },
	[CLK_AUD_ADC_HIRES_TML] = { "aud_adc_hires_tml", "audio_h_ck",
		0x004, 0x004, 0x004, 17 },
	[CLK_AUD_ADDA6_ADC] = { "aud_adda6_adc", "audio_ck",
		0x004, 0x004, 0x004, 20 },
	[CLK_AUD_ADDA6_ADC_HIRES] = { "aud_adda6_adc_hires", "audio_h_ck",
		0x004, 0x004, 0x004, 21 },
	[CLK_AUD_3RD_DAC] = { "aud_3rd_dac", "audio_ck",
		0x004, 0x004, 0x004, 28 },
	[CLK_AUD_3RD_DAC_PREDIS] = { "aud_3rd_dac_predis", "audio_ck",
		0x004, 0x004, 0x004, 29 },
	[CLK_AUD_3RD_DAC_TML] = { "aud_3rd_dac_tml", "audio_ck",
		0x004, 0x004, 0x004, 30 },
	[CLK_AUD_3RD_DAC_HIRES] = { "aud_3rd_dac_hires", "audio_h_ck",
		0x004, 0x004, 0x004, 31 },
};

static const struct mt6877_gate_bank audsys_bank = {
	.desc = audsys_clks,
	.num = ARRAY_SIZE(audsys_clks),
	.power = { 0xef0, 0xef4, 0x200000 },
};

static const struct of_device_id audsys_match[] = {
	{ .compatible = "mediatek,mt6877-audiosys", .data = &audsys_bank },
	{ }
};
MT6877_GATE_DRIVER(audsys);
#endif

#ifdef CONFIG_COMMON_CLK_MT6877_CAM
static const struct mt6877_gate_desc cam_m_clks[] = {
	[CLK_CAM_M_LARB13] = { "cam_m_larb13", "cam_ck",
		0x000, 0x008, 0x004, 0 },
	[CLK_CAM_M_LARB14] = { "cam_m_larb14", "cam_ck",
		0x000, 0x008, 0x004, 2 },
	[CLK_CAM_M_CAM] = { "cam_m_cam", "cam_ck",
		0x000, 0x008, 0x004, 6 },
	[CLK_CAM_M_CAMTG] = { "cam_m_camtg", "cam_ck",
		0x000, 0x008, 0x004, 7 },
	[CLK_CAM_M_SENINF] = { "cam_m_seninf", "cam_ck",
		0x000, 0x008, 0x004, 8 },
	[CLK_CAM_M_CAMSV0] = { "cam_m_camsv0", "cam_ck",
		0x000, 0x008, 0x004, 9 },
	[CLK_CAM_M_CAMSV1] = { "cam_m_camsv1", "cam_ck",
		0x000, 0x008, 0x004, 10 },
	[CLK_CAM_M_CAMSV2] = { "cam_m_camsv2", "cam_ck",
		0x000, 0x008, 0x004, 11 },
	[CLK_CAM_M_CAMSV3] = { "cam_m_camsv3", "cam_ck",
		0x000, 0x008, 0x004, 12 },
	[CLK_CAM_M_CCU0] = { "cam_m_ccu0", "cam_ck",
		0x000, 0x008, 0x004, 13 },
	[CLK_CAM_M_CCU1] = { "cam_m_ccu1", "cam_ck",
		0x000, 0x008, 0x004, 14 },
	[CLK_CAM_M_MRAW0] = { "cam_m_mraw0", "cam_ck",
		0x000, 0x008, 0x004, 15 },
	[CLK_CAM_M_CCU_GALS] = { "cam_m_ccu_gals", "cam_ck",
		0x000, 0x008, 0x004, 18 },
	[CLK_CAM_M_CAM2MM_GALS] = { "cam_m_cam2mm_gals", "cam_ck",
		0x000, 0x008, 0x004, 19 },
	[CLK_CAM_M_CAMSV4] = { "cam_m_camsv4", "cam_ck",
		0x000, 0x008, 0x004, 20 },
	[CLK_CAM_M_PDA] = { "cam_m_pda", "cam_ck",
		0x000, 0x008, 0x004, 21 },
};

static const struct mt6877_gate_bank cam_m_bank = {
	.desc = cam_m_clks,
	.num = ARRAY_SIZE(cam_m_clks),
	.power = { 0xef0, 0xef4, 0x800000 },
};

static const struct mt6877_gate_desc cam_ra_clks[] = {
	[CLK_CAM_RA_LARBX] = { "cam_ra_larbx", "cam_ck",
		0x000, 0x008, 0x004, 0 },
	[CLK_CAM_RA_CAM] = { "cam_ra_cam", "cam_ck",
		0x000, 0x008, 0x004, 1 },
	[CLK_CAM_RA_CAMTG] = { "cam_ra_camtg", "cam_ck",
		0x000, 0x008, 0x004, 2 },
};

static const struct mt6877_gate_bank cam_ra_bank = {
	.desc = cam_ra_clks,
	.num = ARRAY_SIZE(cam_ra_clks),
	.power = { 0xef0, 0xef4, 0x1000000 },
};

static const struct mt6877_gate_desc cam_rb_clks[] = {
	[CLK_CAM_RB_LARBX] = { "cam_rb_larbx", "cam_ck",
		0x000, 0x008, 0x004, 0 },
	[CLK_CAM_RB_CAM] = { "cam_rb_cam", "cam_ck",
		0x000, 0x008, 0x004, 1 },
	[CLK_CAM_RB_CAMTG] = { "cam_rb_camtg", "cam_ck",
		0x000, 0x008, 0x004, 2 },
};

static const struct mt6877_gate_bank cam_rb_bank = {
	.desc = cam_rb_clks,
	.num = ARRAY_SIZE(cam_rb_clks),
	.power = { 0xef0, 0xef4, 0x2000000 },
};

static const struct of_device_id cam_match[] = {
	{ .compatible = "mediatek,mt6877-camsys_main", .data = &cam_m_bank },
	{ .compatible = "mediatek,mt6877-camsys_rawa", .data = &cam_ra_bank },
	{ .compatible = "mediatek,mt6877-camsys_rawb", .data = &cam_rb_bank },
	{ }
};
MT6877_GATE_DRIVER(cam);
#endif

#ifdef CONFIG_COMMON_CLK_MT6877_IMG
static const struct mt6877_gate_desc imgsys1_clks[] = {
	[CLK_IMGSYS1_LARB9] = { "imgsys1_larb9", "img1_ck",
		0x000, 0x008, 0x004, 0 },
	[CLK_IMGSYS1_DIP] = { "imgsys1_dip", "img1_ck",
		0x000, 0x008, 0x004, 2 },
	[CLK_IMGSYS1_GALS] = { "imgsys1_gals", "img1_ck",
		0x000, 0x008, 0x004, 12 },
};

static const struct mt6877_gate_bank imgsys1_bank = {
	.desc = imgsys1_clks,
	.num = ARRAY_SIZE(imgsys1_clks),
	.power = { 0xef0, 0xef4, 0x200 },
};

static const struct mt6877_gate_desc imgsys2_clks[] = {
	[CLK_IMGSYS2_LARB9] = { "imgsys2_larb9", "img1_ck",
		0x000, 0x008, 0x004, 0 },
	[CLK_IMGSYS2_LARB10] = { "imgsys2_larb10", "img1_ck",
		0x000, 0x008, 0x004, 1 },
	[CLK_IMGSYS2_MFB] = { "imgsys2_mfb", "img1_ck",
		0x000, 0x008, 0x004, 6 },
	[CLK_IMGSYS2_WPE] = { "imgsys2_wpe", "img1_ck",
		0x000, 0x008, 0x004, 7 },
	[CLK_IMGSYS2_MSS] = { "imgsys2_mss", "img1_ck",
		0x000, 0x008, 0x004, 8 },
	[CLK_IMGSYS2_GALS] = { "imgsys2_gals", "img1_ck",
		0x000, 0x008, 0x004, 12 },
};

static const struct mt6877_gate_bank imgsys2_bank = {
	.desc = imgsys2_clks,
	.num = ARRAY_SIZE(imgsys2_clks),
	.power = { 0xef0, 0xef4, 0x400 },
};

static const struct of_device_id img_match[] = {
	{ .compatible = "mediatek,mt6877-imgsys1", .data = &imgsys1_bank },
	{ .compatible = "mediatek,mt6877-imgsys2", .data = &imgsys2_bank },
	{ }
};
MT6877_GATE_DRIVER(img);
#endif

#ifdef CONFIG_COMMON_CLK_MT6877_I2C
static const struct mt6877_gate_desc impc_clks[] = {
	[CLK_IMPC_AP_CLOCK_I2C10] = { "impc_ap_clock_i2c10", "fi2c_pseudo_ck",
		0xe00, 0xe04, 0xe08, 0 },
	[CLK_IMPC_AP_CLOCK_I2C11] = { "impc_ap_clock_i2c11", "fi2c_pseudo_ck",
		0xe00, 0xe04, 0xe08, 1 },
};

static const struct mt6877_gate_bank impc_bank = {
	.desc = impc_clks,
	.num = ARRAY_SIZE(impc_clks),
};

static const struct mt6877_gate_desc impe_clks[] = {
	[CLK_IMPE_AP_CLOCK_I2C3] = { "impe_ap_clock_i2c3", "fi2c_pseudo_ck",
		0xe00, 0xe04, 0xe08, 0 },
};

static const struct mt6877_gate_bank impe_bank = {
	.desc = impe_clks,
	.num = ARRAY_SIZE(impe_clks),
};

static const struct mt6877_gate_desc impn_clks[] = {
	[CLK_IMPN_AP_CLOCK_I2C6] = { "impn_ap_clock_i2c6", "fi2c_pseudo_ck",
		0xe00, 0xe04, 0xe08, 0 },
};

static const struct mt6877_gate_bank impn_bank = {
	.desc = impn_clks,
	.num = ARRAY_SIZE(impn_clks),
};

static const struct mt6877_gate_desc imps_clks[] = {
	[CLK_IMPS_AP_CLOCK_I2C5] = { "imps_ap_clock_i2c5", "fi2c_pseudo_ck",
		0xe00, 0xe04, 0xe08, 0 },
	[CLK_IMPS_AP_CLOCK_I2C7] = { "imps_ap_clock_i2c7", "fi2c_pseudo_ck",
		0xe00, 0xe04, 0xe08, 1 },
	[CLK_IMPS_AP_CLOCK_I2C8] = { "imps_ap_clock_i2c8", "fi2c_pseudo_ck",
		0xe00, 0xe04, 0xe08, 2 },
	[CLK_IMPS_AP_CLOCK_I2C9] = { "imps_ap_clock_i2c9", "fi2c_pseudo_ck",
		0xe00, 0xe04, 0xe08, 3 },
};

static const struct mt6877_gate_bank imps_bank = {
	.desc = imps_clks,
	.num = ARRAY_SIZE(imps_clks),
};

static const struct mt6877_gate_desc impw_clks[] = {
	[CLK_IMPW_AP_CLOCK_I2C0] = { "impw_ap_clock_i2c0", "fi2c_pseudo_ck",
		0xe00, 0xe04, 0xe08, 0 },
};

static const struct mt6877_gate_bank impw_bank = {
	.desc = impw_clks,
	.num = ARRAY_SIZE(impw_clks),
};

static const struct mt6877_gate_desc impws_clks[] = {
	[CLK_IMPWS_AP_CLOCK_I2C1] = { "impws_ap_clock_i2c1", "fi2c_pseudo_ck",
		0xe00, 0xe04, 0xe08, 0 },
	[CLK_IMPWS_AP_CLOCK_I2C2] = { "impws_ap_clock_i2c2", "fi2c_pseudo_ck",
		0xe00, 0xe04, 0xe08, 1 },
	[CLK_IMPWS_AP_CLOCK_I2C4] = { "impws_ap_clock_i2c4", "fi2c_pseudo_ck",
		0xe00, 0xe04, 0xe08, 2 },
};

static const struct mt6877_gate_bank impws_bank = {
	.desc = impws_clks,
	.num = ARRAY_SIZE(impws_clks),
};

static const struct of_device_id i2c_match[] = {
	{ .compatible = "mediatek,mt6877-imp_iic_wrap_c", .data = &impc_bank },
	{ .compatible = "mediatek,mt6877-imp_iic_wrap_e", .data = &impe_bank },
	{ .compatible = "mediatek,mt6877-imp_iic_wrap_n", .data = &impn_bank },
	{ .compatible = "mediatek,mt6877-imp_iic_wrap_s", .data = &imps_bank },
	{ .compatible = "mediatek,mt6877-imp_iic_wrap_w", .data = &impw_bank },
	{ .compatible = "mediatek,mt6877-imp_iic_wrap_ws", .data = &impws_bank },
	{ }
};
MT6877_GATE_DRIVER(i2c);
#endif

#ifdef CONFIG_COMMON_CLK_MT6877_IPESYS
static const struct mt6877_gate_desc ipe_clks[] = {
	[CLK_IPE_LARB19] = { "ipe_larb19", "ipe_ck",
		0x000, 0x008, 0x004, 0 },
	[CLK_IPE_LARB20] = { "ipe_larb20", "ipe_ck",
		0x000, 0x008, 0x004, 1 },
	[CLK_IPE_SMI_SUBCOM] = { "ipe_smi_subcom", "ipe_ck",
		0x000, 0x008, 0x004, 2 },
	[CLK_IPE_FD] = { "ipe_fd", "ipe_ck",
		0x000, 0x008, 0x004, 3 },
	[CLK_IPE_FE] = { "ipe_fe", "ipe_ck",
		0x000, 0x008, 0x004, 4 },
	[CLK_IPE_RSC] = { "ipe_rsc", "ipe_ck",
		0x000, 0x008, 0x004, 5 },
	[CLK_IPE_DPE] = { "ipe_dpe", "dpe_ck",
		0x000, 0x008, 0x004, 6 },
	[CLK_IPE_GALS] = { "ipe_gals", "ipe_ck",
		0x000, 0x008, 0x004, 8 },
};

static const struct mt6877_gate_bank ipe_bank = {
	.desc = ipe_clks,
	.num = ARRAY_SIZE(ipe_clks),
	.power = { 0xef0, 0xef4, 0x800 },
};

static const struct of_device_id ipe_match[] = {
	{ .compatible = "mediatek,mt6877-ipesys", .data = &ipe_bank },
	{ }
};
MT6877_GATE_DRIVER(ipe);
#endif

#ifdef CONFIG_COMMON_CLK_MT6877_MDPSYS
static const struct mt6877_gate_desc mdp_clks[] = {
	[CLK_MDP_RDMA0] = { "mdp_rdma0", "mdp0_ck",
		0x100, 0x108, 0x104, 0 },
	[CLK_MDP_TDSHP0] = { "mdp_tdshp0", "mdp0_ck",
		0x100, 0x108, 0x104, 1 },
	[CLK_MDP_IMG_DL_ASYNC0] = { "mdp_img_dl_async0", "mdp0_ck",
		0x100, 0x108, 0x104, 2 },
	[CLK_MDP_IMG_DL_ASYNC1] = { "mdp_img_dl_async1", "mdp0_ck",
		0x100, 0x108, 0x104, 3 },
	[CLK_MDP_RDMA1] = { "mdp_rdma1", "mdp0_ck",
		0x100, 0x108, 0x104, 4 },
	[CLK_MDP_TDSHP1] = { "mdp_tdshp1", "mdp0_ck",
		0x100, 0x108, 0x104, 5 },
	[CLK_MDP_SMI0] = { "mdp_smi0", "mdp0_ck",
		0x100, 0x108, 0x104, 6 },
	[CLK_MDP_APB_BUS] = { "mdp_apb_bus", "mdp0_ck",
		0x100, 0x108, 0x104, 7 },
	[CLK_MDP_WROT0] = { "mdp_wrot0", "mdp0_ck",
		0x100, 0x108, 0x104, 8 },
	[CLK_MDP_RSZ0] = { "mdp_rsz0", "mdp0_ck",
		0x100, 0x108, 0x104, 9 },
	[CLK_MDP_HDR0] = { "mdp_hdr0", "mdp0_ck",
		0x100, 0x108, 0x104, 10 },
	[CLK_MDP_MUTEX0] = { "mdp_mutex0", "mdp0_ck",
		0x100, 0x108, 0x104, 11 },
	[CLK_MDP_WROT1] = { "mdp_wrot1", "mdp0_ck",
		0x100, 0x108, 0x104, 12 },
	[CLK_MDP_COLOR0] = { "mdp_color0", "mdp0_ck",
		0x100, 0x108, 0x104, 13 },
	[CLK_MDP_AAL0] = { "mdp_aal0", "mdp0_ck",
		0x100, 0x108, 0x104, 15 },
	[CLK_MDP_AAL1] = { "mdp_aal1", "mdp0_ck",
		0x100, 0x108, 0x104, 16 },
	[CLK_MDP_RSZ1] = { "mdp_rsz1", "mdp0_ck",
		0x100, 0x108, 0x104, 17 },
	[CLK_MDP_IMG_DL_REL0_AS0] = { "mdp_img_dl_rel0_as0", "mdp0_ck",
		0x120, 0x128, 0x124, 0 },
	[CLK_MDP_IMG_DL_REL1_AS1] = { "mdp_img_dl_rel1_as1", "mdp0_ck",
		0x120, 0x128, 0x124, 8 },
};

static const struct mt6877_gate_bank mdp_bank = {
	.desc = mdp_clks,
	.num = ARRAY_SIZE(mdp_clks),
	.power = { 0xef0, 0xef4, 0x40000 },
};

static const struct of_device_id mdp_match[] = {
	{ .compatible = "mediatek,mt6877-mdpsys", .data = &mdp_bank },
	{ }
};
MT6877_GATE_DRIVER(mdp);
#endif

#ifdef CONFIG_COMMON_CLK_MT6877_MFGCFG
static const struct mt6877_gate_desc mfgcfg_clks[] = {
	[CLK_MFGCFG_BG3D] = { "mfgcfg_bg3d", "mfg_internal2_ck",
		0x000, 0x008, 0x004, 0 },
};

static const struct mt6877_gate_bank mfgcfg_bank = {
	.desc = mfgcfg_clks,
	.explicit_mfg = IS_ENABLED(CONFIG_BL8000_GPU_POWER),
	.num = ARRAY_SIZE(mfgcfg_clks),
	.power = { 0xef8, 0xefc, 0x3f },
};

static const struct of_device_id mfgcfg_match[] = {
	{ .compatible = "mediatek,mt6877-mfgcfg", .data = &mfgcfg_bank },
	{ }
};
MT6877_GATE_DRIVER(mfgcfg);
#endif

#ifdef CONFIG_COMMON_CLK_MT6877_DISPSYS
static const struct mt6877_gate_desc mm_clks[] = {
	[CLK_MM_DISP_MUTEX0] = { "mm_disp_mutex0", "disp0_ck",
		0x100, 0x108, 0x104, 0 },
	[CLK_MM_APB_BUS] = { "mm_apb_bus", "disp0_ck",
		0x100, 0x108, 0x104, 1 },
	[CLK_MM_DISP_OVL0] = { "mm_disp_ovl0", "disp0_ck",
		0x100, 0x108, 0x104, 2 },
	[CLK_MM_DISP_RDMA0] = { "mm_disp_rdma0", "disp0_ck",
		0x100, 0x108, 0x104, 3 },
	[CLK_MM_DISP_OVL0_2L] = { "mm_disp_ovl0_2l", "disp0_ck",
		0x100, 0x108, 0x104, 4 },
	[CLK_MM_DISP_WDMA0] = { "mm_disp_wdma0", "disp0_ck",
		0x100, 0x108, 0x104, 5 },
	[CLK_MM_DISP_CCORR1] = { "mm_disp_ccorr1", "disp0_ck",
		0x100, 0x108, 0x104, 6 },
	[CLK_MM_DISP_RSZ0] = { "mm_disp_rsz0", "disp0_ck",
		0x100, 0x108, 0x104, 7 },
	[CLK_MM_DISP_AAL0] = { "mm_disp_aal0", "disp0_ck",
		0x100, 0x108, 0x104, 8 },
	[CLK_MM_DISP_CCORR0] = { "mm_disp_ccorr0", "disp0_ck",
		0x100, 0x108, 0x104, 9 },
	[CLK_MM_DISP_COLOR0] = { "mm_disp_color0", "disp0_ck",
		0x100, 0x108, 0x104, 10 },
	[CLK_MM_SMI_INFRA] = { "mm_smi_infra", "disp0_ck",
		0x100, 0x108, 0x104, 11 },
	[CLK_MM_DISP_GAMMA0] = { "mm_disp_gamma0", "disp0_ck",
		0x100, 0x108, 0x104, 13 },
	[CLK_MM_DISP_POSTMASK0] = { "mm_disp_postmask0", "disp0_ck",
		0x100, 0x108, 0x104, 14 },
	[CLK_MM_DISP_SPR0] = { "mm_disp_spr0", "disp0_ck",
		0x100, 0x108, 0x104, 15 },
	[CLK_MM_DISP_DITHER0] = { "mm_disp_dither0", "disp0_ck",
		0x100, 0x108, 0x104, 16 },
	[CLK_MM_SMI_COMMON] = { "mm_smi_common", "disp0_ck",
		0x100, 0x108, 0x104, 17 },
	[CLK_MM_DISP_CM0] = { "mm_disp_cm0", "disp0_ck",
		0x100, 0x108, 0x104, 18 },
	[CLK_MM_DSI0] = { "mm_dsi0", "disp0_ck",
		0x100, 0x108, 0x104, 19 },
	[CLK_MM_SMI_GALS] = { "mm_smi_gals", "disp0_ck",
		0x100, 0x108, 0x104, 22 },
	[CLK_MM_DISP_DSC_WRAP] = { "mm_disp_dsc_wrap", "disp0_ck",
		0x100, 0x108, 0x104, 23 },
	[CLK_MM_SMI_IOMMU] = { "mm_smi_iommu", "disp0_ck",
		0x100, 0x108, 0x104, 24 },
	[CLK_MM_DISP_OVL1_2L] = { "mm_disp_ovl1_2l", "disp0_ck",
		0x100, 0x108, 0x104, 25 },
	[CLK_MM_DISP_UFBC_WDMA0] = { "mm_disp_ufbc_wdma0", "disp0_ck",
		0x100, 0x108, 0x104, 26 },
	[CLK_MM_DSI0_DSI_DOMAIN] = { "mm_dsi0_dsi_domain", "disp0_ck",
		0x1a0, 0x1a8, 0x1a4, 0 },
	[CLK_MM_DISP_26M_CK] = { "mm_disp_26m_ck", "disp0_ck",
		0x1a0, 0x1a8, 0x1a4, 10 },
};

static const struct mt6877_gate_bank mm_bank = {
	.desc = mm_clks,
	.num = ARRAY_SIZE(mm_clks),
	.power = { 0xef0, 0xef4, 0x40000 },
};

static const struct of_device_id mm_match[] = {
	{ .compatible = "mediatek,mt6877-dispsys", .data = &mm_bank },
	{ }
};
MT6877_GATE_DRIVER(mm);
#endif

#ifdef CONFIG_COMMON_CLK_MT6877_MSDC
static const struct mt6877_gate_desc msdc0_clks[] = {
	[CLK_MSDC0_MSDC_RX] = { "msdc0_msdc_rx", "msdc_new_rx_ck",
		0x068, 0x068, 0x068, 0 },
};

static const struct mt6877_gate_bank msdc0_bank = {
	.desc = msdc0_clks,
	.num = ARRAY_SIZE(msdc0_clks),
	.inverted = true,
};

static const struct of_device_id msdc_match[] = {
	{ .compatible = "mediatek,mt6877-msdc0sys", .data = &msdc0_bank },
	{ }
};
MT6877_GATE_DRIVER(msdc);
#endif

#ifdef CONFIG_COMMON_CLK_MT6877_SCP_ADSP
static const struct mt6877_gate_desc scp_par_clks[] = {
	[CLK_SCP_PAR_AUDIODSP] = { "scp_par_audiodsp", "adsp_ck",
		0x180, 0x180, 0x180, 0 },
};

static const struct mt6877_gate_bank scp_par_bank = {
	.desc = scp_par_clks,
	.num = ARRAY_SIZE(scp_par_clks),
};

static const struct of_device_id scp_par_match[] = {
	{ .compatible = "mediatek,mt6877-scp_adsp", .data = &scp_par_bank },
	{ }
};
MT6877_GATE_DRIVER(scp_par);
#endif

#ifdef CONFIG_COMMON_CLK_MT6877_VDE
static const struct mt6877_gate_desc vde2_clks[] = {
	[CLK_VDE2_VDEC_CKEN] = { "vde2_vdec_cken", "vdec_ck",
		0x000, 0x004, 0x000, 0 },
};

static const struct mt6877_gate_bank vde2_bank = {
	.desc = vde2_clks,
	.num = ARRAY_SIZE(vde2_clks),
	.inverted = true,
	.power = { 0xef0, 0xef4, 0x1000 },
};

static const struct of_device_id vde_match[] = {
	{ .compatible = "mediatek,mt6877-vdecsys", .data = &vde2_bank },
	{ }
};
MT6877_GATE_DRIVER(vde);
#endif

#ifdef CONFIG_COMMON_CLK_MT6877_VEN
static const struct mt6877_gate_desc ven1_clks[] = {
	[CLK_VEN1_CKE0_LARB] = { "ven1_cke0_larb", "venc_ck",
		0x000, 0x008, 0x004, 0 },
	[CLK_VEN1_CKE1_VENC] = { "ven1_cke1_venc", "venc_ck",
		0x000, 0x008, 0x004, 4 },
	[CLK_VEN1_CKE2_JPGENC] = { "ven1_cke2_jpgenc", "venc_ck",
		0x000, 0x008, 0x004, 8 },
	[CLK_VEN1_CKE5_GALS] = { "ven1_cke5_gals", "venc_ck",
		0x000, 0x008, 0x004, 28 },
};

static const struct mt6877_gate_bank ven1_bank = {
	.desc = ven1_clks,
	.num = ARRAY_SIZE(ven1_clks),
	.inverted = true,
	.power = { 0xef0, 0xef4, 0x4000 },
};

static const struct of_device_id ven_match[] = {
	{ .compatible = "mediatek,mt6877-vencsys", .data = &ven1_bank },
	{ }
};
MT6877_GATE_DRIVER(ven);
#endif

static const struct mt6877_gate_desc ifrao_clks[] = {
	[CLK_IFRAO_PMIC_TMR] = { "ifrao_pmic_tmr", "fpwrap_ulposc_ck",
		0x090, 0x084, 0x080, 0 },
	[CLK_IFRAO_PMIC_AP] = { "ifrao_pmic_ap", "fpwrap_ulposc_ck",
		0x090, 0x084, 0x080, 1 },
	[CLK_IFRAO_PMIC_MD] = { "ifrao_pmic_md", "fpwrap_ulposc_ck",
		0x090, 0x084, 0x080, 2 },
	[CLK_IFRAO_PMIC_CONN] = { "ifrao_pmic_conn", "fpwrap_ulposc_ck",
		0x090, 0x084, 0x080, 3 },
	[CLK_IFRAO_APXGPT] = { "ifrao_apxgpt", "axi_ck",
		0x090, 0x084, 0x080, 6 },
	[CLK_IFRAO_GCE] = { "ifrao_gce", "axi_ck",
		0x090, 0x084, 0x080, 8 },
	[CLK_IFRAO_GCE2] = { "ifrao_gce2", "axi_ck",
		0x090, 0x084, 0x080, 9 },
	[CLK_IFRAO_THERM] = { "ifrao_therm", "axi_ck",
		0x090, 0x084, 0x080, 10 },
	[CLK_IFRAO_I2C_PSEUDO] = { "ifrao_i2c_pseudo", "i2c_ck",
		0x090, 0x084, 0x080, 11 },
	[CLK_IFRAO_PWM_HCLK] = { "ifrao_pwm_hclk", "axi_ck",
		0x090, 0x084, 0x080, 15 },
	[CLK_IFRAO_PWM1] = { "ifrao_pwm1", "pwm_ck",
		0x090, 0x084, 0x080, 16 },
	[CLK_IFRAO_PWM2] = { "ifrao_pwm2", "pwm_ck",
		0x090, 0x084, 0x080, 17 },
	[CLK_IFRAO_PWM3] = { "ifrao_pwm3", "pwm_ck",
		0x090, 0x084, 0x080, 18 },
	[CLK_IFRAO_PWM4] = { "ifrao_pwm4", "pwm_ck",
		0x090, 0x084, 0x080, 19 },
	[CLK_IFRAO_PWM] = { "ifrao_pwm", "pwm_ck",
		0x090, 0x084, 0x080, 21 },
	[CLK_IFRAO_UART0] = { "ifrao_uart0", "fuart_ck",
		0x090, 0x084, 0x080, 22 },
	[CLK_IFRAO_UART1] = { "ifrao_uart1", "fuart_ck",
		0x090, 0x084, 0x080, 23 },
	[CLK_IFRAO_UART2] = { "ifrao_uart2", "fuart_ck",
		0x090, 0x084, 0x080, 24 },
	[CLK_IFRAO_UART3] = { "ifrao_uart3", "fuart_ck",
		0x090, 0x084, 0x080, 25 },
	[CLK_IFRAO_GCE_26M] = { "ifrao_gce_26m", "axi_ck",
		0x090, 0x084, 0x080, 27 },
	[CLK_IFRAO_BTIF] = { "ifrao_btif", "axi_ck",
		0x090, 0x084, 0x080, 31 },
	[CLK_IFRAO_SPI0] = { "ifrao_spi0", "spi_ck",
		0x094, 0x08c, 0x088, 1 },
	[CLK_IFRAO_MSDC0] = { "ifrao_msdc0", "axi_ck",
		0x094, 0x08c, 0x088, 2 },
	[CLK_IFRAO_MSDC1] = { "ifrao_msdc1", "axi_ck",
		0x094, 0x08c, 0x088, 4 },
	[CLK_IFRAO_MSDC0_CLK] = { "ifrao_msdc0_clk", "msdc50_0_ck",
		0x094, 0x08c, 0x088, 6 },
	[CLK_IFRAO_AUXADC] = { "ifrao_auxadc", "f26m_ck",
		0x094, 0x08c, 0x088, 10 },
	[CLK_IFRAO_CPUM] = { "ifrao_cpum", "axi_ck",
		0x094, 0x08c, 0x088, 11 },
	[CLK_IFRAO_CCIF1_AP] = { "ifrao_ccif1_ap", "axi_ck",
		0x094, 0x08c, 0x088, 12 },
	[CLK_IFRAO_CCIF1_MD] = { "ifrao_ccif1_md", "axi_ck",
		0x094, 0x08c, 0x088, 13 },
	[CLK_IFRAO_AUXADC_MD] = { "ifrao_auxadc_md", "f26m_ck",
		0x094, 0x08c, 0x088, 14 },
	[CLK_IFRAO_MSDC1_CLK] = { "ifrao_msdc1_clk", "msdc30_1_ck",
		0x094, 0x08c, 0x088, 16 },
	[CLK_IFRAO_MSDC0_AES_CLK] = { "ifrao_msdc0_aes_clk", "msdc50_0_ck",
		0x094, 0x08c, 0x088, 17 },
	[CLK_IFRAO_DAPC] = { "ifrao_dapc", "axi_ck",
		0x094, 0x08c, 0x088, 20 },
	[CLK_IFRAO_CCIF_AP] = { "ifrao_ccif_ap", "axi_ck",
		0x094, 0x08c, 0x088, 23 },
	[CLK_IFRAO_AUDIO] = { "ifrao_audio", "axi_ck",
		0x094, 0x08c, 0x088, 25 },
	[CLK_IFRAO_CCIF_MD] = { "ifrao_ccif_md", "axi_ck",
		0x094, 0x08c, 0x088, 26 },
	[CLK_IFRAO_SSUSB] = { "ifrao_ssusb", "fusb_ck",
		0x0ac, 0x0a8, 0x0a4, 1 },
	[CLK_IFRAO_DISP_PWM] = { "ifrao_disp_pwm", "fdisp_pwm_ck",
		0x0ac, 0x0a8, 0x0a4, 2 },
	[CLK_IFRAO_CLDMABCLK] = { "ifrao_cldmabclk", "axi_ck",
		0x0ac, 0x0a8, 0x0a4, 3 },
	[CLK_IFRAO_AUDIO26M] = { "ifrao_audio26m", "f26m_ck",
		0x0ac, 0x0a8, 0x0a4, 4 },
	[CLK_IFRAO_SPI1] = { "ifrao_spi1", "spi_ck",
		0x0ac, 0x0a8, 0x0a4, 6 },
	[CLK_IFRAO_SPI2] = { "ifrao_spi2", "spi_ck",
		0x0ac, 0x0a8, 0x0a4, 9 },
	[CLK_IFRAO_SPI3] = { "ifrao_spi3", "spi_ck",
		0x0ac, 0x0a8, 0x0a4, 10 },
	[CLK_IFRAO_UNIPRO_SYSCLK] = { "ifrao_unipro_sysclk", "ufs_ck",
		0x0ac, 0x0a8, 0x0a4, 11 },
	[CLK_IFRAO_UFS_BCLK] = { "ifrao_ufs_bclk", "f26m_ck",
		0x0ac, 0x0a8, 0x0a4, 13 },
	[CLK_IFRAO_APDMA] = { "ifrao_apdma", "axi_ck",
		0x0ac, 0x0a8, 0x0a4, 18 },
	[CLK_IFRAO_SPI4] = { "ifrao_spi4", "spi_ck",
		0x0ac, 0x0a8, 0x0a4, 25 },
	[CLK_IFRAO_SPI5] = { "ifrao_spi5", "spi_ck",
		0x0ac, 0x0a8, 0x0a4, 26 },
	[CLK_IFRAO_CQ_DMA] = { "ifrao_cq_dma", "axi_ck",
		0x0ac, 0x0a8, 0x0a4, 27 },
	[CLK_IFRAO_UFS] = { "ifrao_ufs", "ufs_ck",
		0x0ac, 0x0a8, 0x0a4, 28 },
	[CLK_IFRAO_AES_UFSFDE] = { "ifrao_aes_ufsfde", "aes_ufsfde_ck",
		0x0ac, 0x0a8, 0x0a4, 29 },
	[CLK_IFRAO_SSUSB_XHCI] = { "ifrao_ssusb_xhci", "fssusb_xhci_ck",
		0x0ac, 0x0a8, 0x0a4, 31 },
	[CLK_IFRAO_AP_MSDC0] = { "ifrao_ap_msdc0", "msdc50_0_ck",
		0x0c8, 0x0c4, 0x0c0, 7 },
	[CLK_IFRAO_MD_MSDC0] = { "ifrao_md_msdc0", "msdc50_0_ck",
		0x0c8, 0x0c4, 0x0c0, 8 },
	[CLK_IFRAO_CCIF5_MD] = { "ifrao_ccif5_md", "axi_ck",
		0x0c8, 0x0c4, 0x0c0, 10 },
	[CLK_IFRAO_CCIF2_AP] = { "ifrao_ccif2_ap", "axi_ck",
		0x0c8, 0x0c4, 0x0c0, 16 },
	[CLK_IFRAO_CCIF2_MD] = { "ifrao_ccif2_md", "axi_ck",
		0x0c8, 0x0c4, 0x0c0, 17 },
	[CLK_IFRAO_FBIST2FPC] = { "ifrao_fbist2fpc", "msdc50_0_ck",
		0x0c8, 0x0c4, 0x0c0, 24 },
	[CLK_IFRAO_DPMAIF_MAIN] = { "ifrao_dpmaif_main", "dpmaif_main_ck",
		0x0c8, 0x0c4, 0x0c0, 26 },
	[CLK_IFRAO_CCIF4_MD] = { "ifrao_ccif4_md", "axi_ck",
		0x0c8, 0x0c4, 0x0c0, 29 },
	[CLK_IFRAO_SPI6_CK] = { "ifrao_spi6_ck", "spi_ck",
		0x0c8, 0x0c4, 0x0c0, 30 },
	[CLK_IFRAO_SPI7_CK] = { "ifrao_spi7_ck", "spi_ck",
		0x0c8, 0x0c4, 0x0c0, 31 },
	[CLK_IFRAO_AES_0P_CK] = { "ifrao_aes_0p_ck", "aes_msdcfde_ck",
		0x0e8, 0x0e4, 0x0e0, 18 },
};

static const struct mt6877_gate_bank ifrao_bank = {
	.desc = ifrao_clks,
	.num = ARRAY_SIZE(ifrao_clks),
};
