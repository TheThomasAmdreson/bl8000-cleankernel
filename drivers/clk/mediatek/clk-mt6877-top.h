/* SPDX-License-Identifier: GPL-2.0-only */
/* BL8000 TOPCKGEN tables. ID 57..60 have no records in the Image. */

static const struct mt6877_factor top_divs[] = {
	{ CLK_TOP_MFGPLL1_CK, "mfgpll1_ck", "mfg_ao_mfgpll1", 1, 1 },
	{ CLK_TOP_MFGPLL4_CK, "mfgpll4_ck", "mfg_ao_mfgpll4", 1, 1 },
	{ CLK_TOP_MAINPLL_D4, "mainpll_d4", "mainpll", 1, 4 },
	{ CLK_TOP_MAINPLL_D4_D2, "mainpll_d4_d2", "mainpll", 1, 8 },
	{ CLK_TOP_MAINPLL_D4_D4, "mainpll_d4_d4", "mainpll", 1, 16 },
	{ CLK_TOP_MAINPLL_D4_D8, "mainpll_d4_d8", "mainpll", 1, 32 },
	{ CLK_TOP_MAINPLL_D4_D16, "mainpll_d4_d16", "mainpll", 1, 64 },
	{ CLK_TOP_MAINPLL_D5, "mainpll_d5", "mainpll", 1, 5 },
	{ CLK_TOP_MAINPLL_D5_D2, "mainpll_d5_d2", "mainpll", 1, 10 },
	{ CLK_TOP_MAINPLL_D5_D4, "mainpll_d5_d4", "mainpll", 1, 20 },
	{ CLK_TOP_MAINPLL_D5_D8, "mainpll_d5_d8", "mainpll", 1, 40 },
	{ CLK_TOP_MAINPLL_D6, "mainpll_d6", "mainpll", 1, 6 },
	{ CLK_TOP_MAINPLL_D6_D2, "mainpll_d6_d2", "mainpll", 1, 12 },
	{ CLK_TOP_MAINPLL_D6_D4, "mainpll_d6_d4", "mainpll", 1, 24 },
	{ CLK_TOP_MAINPLL_D6_D8, "mainpll_d6_d8", "mainpll", 1, 48 },
	{ CLK_TOP_MAINPLL_D7, "mainpll_d7", "mainpll", 1, 7 },
	{ CLK_TOP_MAINPLL_D7_D2, "mainpll_d7_d2", "mainpll", 1, 14 },
	{ CLK_TOP_MAINPLL_D7_D4, "mainpll_d7_d4", "mainpll", 1, 28 },
	{ CLK_TOP_MAINPLL_D7_D8, "mainpll_d7_d8", "mainpll", 1, 56 },
	{ CLK_TOP_MAINPLL_D9, "mainpll_d9", "mainpll", 1, 9 },
	{ CLK_TOP_UNIVPLL_CK, "univpll_ck", "univpll", 1, 1 },
	{ CLK_TOP_UNIVPLL_D4, "univpll_d4", "univpll", 1, 4 },
	{ CLK_TOP_UNIVPLL_D4_D2, "univpll_d4_d2", "univpll", 1, 8 },
	{ CLK_TOP_UNIVPLL_D4_D4, "univpll_d4_d4", "univpll", 1, 16 },
	{ CLK_TOP_UNIVPLL_D4_D8, "univpll_d4_d8", "univpll", 1, 32 },
	{ CLK_TOP_UNIVPLL_D5, "univpll_d5", "univpll", 1, 5 },
	{ CLK_TOP_UNIVPLL_D5_D2, "univpll_d5_d2", "univpll", 1, 10 },
	{ CLK_TOP_UNIVPLL_D5_D4, "univpll_d5_d4", "univpll", 1, 20 },
	{ CLK_TOP_UNIVPLL_D6, "univpll_d6", "univpll", 1, 6 },
	{ CLK_TOP_UNIVPLL_D6_D2, "univpll_d6_d2", "univpll", 1, 12 },
	{ CLK_TOP_UNIVPLL_D6_D4, "univpll_d6_d4", "univpll", 1, 24 },
	{ CLK_TOP_UNIVPLL_D6_D8, "univpll_d6_d8", "univpll", 1, 48 },
	{ CLK_TOP_UNIVPLL_D6_D16, "univpll_d6_d16", "univpll", 1, 96 },
	{ CLK_TOP_UNIVPLL_D7, "univpll_d7", "univpll", 1, 7 },
	{ CLK_TOP_UNIVPLL_D7_D2, "univpll_d7_d2", "univpll", 1, 14 },
	{ CLK_TOP_UNIVPLL_192M_D2, "univpll_192m_d2", "univpll", 1, 26 },
	{ CLK_TOP_UNIVPLL_192M_D4, "univpll_192m_d4", "univpll", 1, 52 },
	{ CLK_TOP_UNIVPLL_192M_D8, "univpll_192m_d8", "univpll", 1, 104 },
	{ CLK_TOP_UNIVPLL_192M_D16, "univpll_192m_d16", "univpll", 1, 208 },
	{ CLK_TOP_UNIVPLL_192M_D32, "univpll_192m_d32", "univpll", 1, 416 },
	{ CLK_TOP_APLL1_CK, "apll1_ck", "apll1", 1, 1 },
	{ CLK_TOP_APLL1_D2, "apll1_d2", "apll1", 1, 2 },
	{ CLK_TOP_APLL1_D4, "apll1_d4", "apll1", 1, 4 },
	{ CLK_TOP_APLL1_D8, "apll1_d8", "apll1", 1, 8 },
	{ CLK_TOP_APLL2_CK, "apll2_ck", "apll2", 1, 1 },
	{ CLK_TOP_APLL2_D2, "apll2_d2", "apll2", 1, 2 },
	{ CLK_TOP_APLL2_D4, "apll2_d4", "apll2", 1, 4 },
	{ CLK_TOP_APLL2_D8, "apll2_d8", "apll2", 1, 8 },
	{ CLK_TOP_ADSPPLL_CK, "adsppll_ck", "adsppll", 1, 1 },
	{ CLK_TOP_MMPLL_D4, "mmpll_d4", "mmpll", 1, 4 },
	{ CLK_TOP_MMPLL_D4_D2, "mmpll_d4_d2", "mmpll", 1, 8 },
	{ CLK_TOP_MMPLL_D5, "mmpll_d5", "mmpll", 1, 5 },
	{ CLK_TOP_MMPLL_D5_D2, "mmpll_d5_d2", "mmpll", 1, 10 },
	{ CLK_TOP_MMPLL_D6, "mmpll_d6", "mmpll", 1, 6 },
	{ CLK_TOP_MMPLL_D6_D2, "mmpll_d6_d2", "mmpll", 1, 12 },
	{ CLK_TOP_MMPLL_D7, "mmpll_d7", "mmpll", 1, 7 },
	{ CLK_TOP_MMPLL_D9, "mmpll_d9", "mmpll", 1, 9 },
	{ CLK_TOP_TVDPLL_CK, "tvdpll_ck", "tvdpll", 1, 1 },
	{ CLK_TOP_TVDPLL_D2, "tvdpll_d2", "tvdpll", 1, 2 },
	{ CLK_TOP_MSDCPLL_CK, "msdcpll_ck", "msdcpll", 1, 1 },
	{ CLK_TOP_MSDCPLL_D2, "msdcpll_d2", "msdcpll", 1, 2 },
	{ CLK_TOP_MSDCPLL_D4, "msdcpll_d4", "msdcpll", 1, 4 },
	{ CLK_TOP_CLKRTC, "clkrtc", "clk32k", 1, 1 },
	{ CLK_TOP_TCK_26M_MX9_CK, "tck_26m_mx9_ck", "clk26m", 1, 1 },
	{ CLK_TOP_F26M_D2, "f26m_d2", "clk26m", 1, 2 },
	{ CLK_TOP_OSC_CK, "osc_ck", "ulposc", 1, 1 },
	{ CLK_TOP_OSC_D2, "osc_d2", "ulposc", 1, 2 },
	{ CLK_TOP_OSC_D4, "osc_d4", "ulposc", 1, 4 },
	{ CLK_TOP_OSC_D7, "osc_d7", "ulposc", 1, 7 },
	{ CLK_TOP_OSC_D8, "osc_d8", "ulposc", 1, 8 },
	{ CLK_TOP_OSC_D16, "osc_d16", "ulposc", 1, 16 },
	{ CLK_TOP_OSC_D10, "osc_d10", "ulposc", 1, 10 },
	{ CLK_TOP_ULPOSC_CK, "ulposc_ck", "ulposc", 1, 1 },
	{ CLK_TOP_F26M_CK, "f26m_ck", "clk26m", 1, 1 },
	{ CLK_TOP_AXI_CK, "axi_ck", "axi_sel", 1, 1 },
	{ CLK_TOP_DISP0_CK, "disp0_ck", "disp0_sel", 1, 1 },
	{ CLK_TOP_MDP0_CK, "mdp0_ck", "mdp0_sel", 1, 1 },
	{ CLK_TOP_IMG1_CK, "img1_ck", "img1_sel", 1, 1 },
	{ CLK_TOP_IPE_CK, "ipe_ck", "ipe_sel", 1, 1 },
	{ CLK_TOP_DPE_CK, "dpe_ck", "dpe_sel", 1, 1 },
	{ CLK_TOP_CAM_CK, "cam_ck", "cam_sel", 1, 1 },
	{ CLK_TOP_DSP_CK, "dsp_ck", "dsp_sel", 1, 1 },
	{ CLK_TOP_DSP1_CK, "dsp1_ck", "dsp1_sel", 1, 1 },
	{ CLK_TOP_DSP2_CK, "dsp2_ck", "dsp2_sel", 1, 1 },
	{ CLK_TOP_DSP4_CK, "dsp4_ck", "dsp4_sel", 1, 1 },
	{ CLK_TOP_DSP7_CK, "dsp7_ck", "dsp7_sel", 1, 1 },
	{ CLK_TOP_FUART_CK, "fuart_ck", "uart_sel", 1, 1 },
	{ CLK_TOP_SPI_CK, "spi_ck", "spi_sel", 1, 1 },
	{ CLK_TOP_MSDC5HCLK_CK, "msdc5hclk_ck", "msdc5hclk_sel", 1, 1 },
	{ CLK_TOP_MSDC50_0_CK, "msdc50_0_ck", "msdc50_0_sel", 1, 1 },
	{ CLK_TOP_MSDC30_1_CK, "msdc30_1_ck", "msdc30_1_sel", 1, 1 },
	{ CLK_TOP_AUDIO_CK, "audio_ck", "audio_sel", 1, 1 },
	{ CLK_TOP_AUD_INTBUS_CK, "aud_intbus_ck", "aud_intbus_sel", 1, 1 },
	{ CLK_TOP_FPWRAP_ULPOSC_CK, "fpwrap_ulposc_ck", "pwrap_ulposc_sel", 1, 1 },
	{ CLK_TOP_FDISP_PWM_CK, "fdisp_pwm_ck", "disp_pwm_sel", 1, 1 },
	{ CLK_TOP_FUSB_CK, "fusb_ck", "usb_sel", 1, 1 },
	{ CLK_TOP_FSSUSB_XHCI_CK, "fssusb_xhci_ck", "ssusb_xhci_sel", 1, 1 },
	{ CLK_TOP_I2C_CK, "i2c_ck", "i2c_sel", 1, 1 },
	{ CLK_TOP_DXCC_CK, "dxcc_ck", "dxcc_sel", 1, 1 },
	{ CLK_TOP_AUD_ENGEN1_CK, "aud_engen1_ck", "aud_engen1_sel", 1, 1 },
	{ CLK_TOP_AUD_ENGEN2_CK, "aud_engen2_ck", "aud_engen2_sel", 1, 1 },
	{ CLK_TOP_AES_UFSFDE_CK, "aes_ufsfde_ck", "aes_ufsfde_sel", 1, 1 },
	{ CLK_TOP_UFS_CK, "ufs_ck", "ufs_sel", 1, 1 },
	{ CLK_TOP_AUD_1_CK, "aud_1_ck", "aud_1_sel", 1, 1 },
	{ CLK_TOP_AUD_2_CK, "aud_2_ck", "aud_2_sel", 1, 1 },
	{ CLK_TOP_ADSP_CK, "adsp_ck", "adsp_sel", 1, 1 },
	{ CLK_TOP_DPMAIF_MAIN_CK, "dpmaif_main_ck", "dpmaif_main_sel", 1, 1 },
	{ CLK_TOP_VENC_CK, "venc_ck", "venc_sel", 1, 1 },
	{ CLK_TOP_VDEC_CK, "vdec_ck", "vdec_sel", 1, 1 },
	{ CLK_TOP_PWM_CK, "pwm_ck", "pwm_sel", 1, 1 },
	{ CLK_TOP_AUDIO_H_CK, "audio_h_ck", "audio_h_sel", 1, 1 },
	{ CLK_TOP_MEM_SUB_CK, "mem_sub_ck", "mem_sub_sel", 1, 1 },
	{ CLK_TOP_AES_MSDCFDE_CK, "aes_msdcfde_ck", "aes_msdcfde_sel", 1, 1 },
	{ CLK_TOP_UFS_MBIST_CK, "ufs_mbist_ck", "ufs_mbist_sel", 1, 1 },
	{ CLK_TOP_MSDC_NEW_RX_CK, "msdc_new_rx_ck", "msdc_new_rx_sel", 1, 1 },
	{ CLK_TOP_MFG_INTERNAL1_CK, "mfg_internal1_ck", "mfg_internal1_sel", 1, 1 },
	{ CLK_TOP_MFG_INTERNAL2_CK, "mfg_internal2_ck", "mfg_internal2_sel", 1, 1 },
	{ CLK_TOP_FI2C_PSEUDO_CK, "fi2c_pseudo_ck", "ifrao_i2c_pseudo", 1, 1 },
};

static const char * const axi_parents[] = {
	"tck_26m_mx9_ck", "mainpll_d4_d4", "mainpll_d7_d2", "mainpll_d4_d2",
	"mainpll_d5_d2", "mainpll_d6_d2", "osc_d4",
};

static const char * const spm_parents[] = {
	"tck_26m_mx9_ck", "osc_d10", "mainpll_d7_d4", "clkrtc",
};

static const char * const scp_parents[] = {
	"tck_26m_mx9_ck", "univpll_d4", "adsppll_ck", "mainpll_d6",
	"univpll_d6", "mainpll_d4_d2", "apll1_ck", "mainpll_d7",
};

static const char * const bus_aximem_parents[] = {
	"tck_26m_mx9_ck", "mainpll_d7_d2", "mainpll_d4_d2", "mainpll_d5_d2",
	"mainpll_d6",
};

static const char * const disp0_parents[] = {
	"tck_26m_mx9_ck", "univpll_d6_d2", "mainpll_d5_d2", "mmpll_d6_d2",
	"univpll_d5_d2", "univpll_d4_d2", "mmpll_d7", "univpll_d6",
	"mainpll_d4", "tvdpll_ck", "mmpll_d5_d2", "univpll_d4",
};

static const char * const mdp0_parents[] = {
	"tck_26m_mx9_ck", "mainpll_d5_d2", "mmpll_d6_d2", "mainpll_d4_d2",
	"mmpll_d4_d2", "mainpll_d6", "mainpll_d5", "mainpll_d4", "tvdpll_ck",
	"univpll_d4", "mmpll_d5_d2",
};

static const char * const img1_parents[] = {
	"tck_26m_mx9_ck", "univpll_d4", "mainpll_d4", "univpll_d5",
	"mmpll_d6", "univpll_d6", "mainpll_d6", "mmpll_d4_d2",
	"univpll_d4_d2", "mainpll_d4_d2", "mmpll_d5_d2",
};

static const char * const ipe_parents[] = {
	"tck_26m_mx9_ck", "mainpll_d4", "mmpll_d6", "univpll_d6",
	"mainpll_d6", "mmpll_d4_d2", "univpll_d4_d2", "mainpll_d4_d2",
	"mmpll_d5_d2",
};

static const char * const dpe_parents[] = {
	"tck_26m_mx9_ck", "mainpll_d4", "mmpll_d6", "mainpll_d6",
	"univpll_d5_d2",
};

static const char * const cam_parents[] = {
	"tck_26m_mx9_ck", "mainpll_d4", "mmpll_d6", "univpll_d4",
	"univpll_d5", "univpll_d6", "mmpll_d7", "univpll_d4_d2",
	"mainpll_d4_d2", "tvdpll_d2",
};

static const char * const ccu_parents[] = {
	"tck_26m_mx9_ck", "mainpll_d6", "tvdpll_ck", "mainpll_d4",
	"univpll_d5", "mmpll_d7", "univpll_d4_d2", "mmpll_d5_d2",
};

static const char * const dsp_parents[] = {
	"tck_26m_mx9_ck", "univpll_d6_d2", "mainpll_d4_d2", "mmpll_d4_d2",
	"univpll_d5", "mmpll_d5", "univpll_d4", "mmpll_d4",
};

static const char * const dsp1_parents[] = {
	"tck_26m_mx9_ck", "univpll_d6_d2", "mainpll_d4_d2", "univpll_d4_d2",
	"mmpll_d4_d2", "univpll_d5", "mmpll_d5", "univpll_d4",
};

static const char * const dsp2_parents[] = {
	"tck_26m_mx9_ck", "univpll_d6_d2", "mainpll_d4_d2", "univpll_d4_d2",
	"mmpll_d4_d2", "univpll_d5", "mmpll_d5", "univpll_d4",
};

static const char * const dsp4_parents[] = {
	"tck_26m_mx9_ck", "univpll_d6_d2", "univpll_d4_d2", "mmpll_d4_d2",
	"univpll_d5", "mainpll_d4", "univpll_d4", "mmpll_d4",
};

static const char * const dsp7_parents[] = {
	"tck_26m_mx9_ck", "univpll_d6_d2", "mainpll_d4_d2", "mmpll_d4_d2",
	"univpll_d5", "mmpll_d5", "univpll_d4", "mmpll_d4",
};

static const char * const camtg_parents[] = {
	"tck_26m_mx9_ck", "univpll_192m_d8", "univpll_d6_d8",
	"univpll_192m_d4", "univpll_d6_d16", "f26m_d2", "univpll_192m_d16",
	"univpll_192m_d32",
};

static const char * const camtg2_parents[] = {
	"tck_26m_mx9_ck", "univpll_192m_d8", "univpll_d6_d8",
	"univpll_192m_d4", "univpll_d6_d16", "f26m_d2", "univpll_192m_d16",
	"univpll_192m_d32",
};

static const char * const camtg3_parents[] = {
	"tck_26m_mx9_ck", "univpll_192m_d8", "univpll_d6_d8",
	"univpll_192m_d4", "univpll_d6_d16", "f26m_d2", "univpll_192m_d16",
	"univpll_192m_d32",
};

static const char * const camtg4_parents[] = {
	"tck_26m_mx9_ck", "univpll_192m_d8", "univpll_d6_d8",
	"univpll_192m_d4", "univpll_d6_d16", "f26m_d2", "univpll_192m_d16",
	"univpll_192m_d32",
};

static const char * const camtg5_parents[] = {
	"tck_26m_mx9_ck", "univpll_192m_d8", "univpll_d6_d8",
	"univpll_192m_d4", "univpll_d6_d16", "f26m_d2", "univpll_192m_d16",
	"univpll_192m_d32",
};

static const char * const uart_parents[] = {
	"tck_26m_mx9_ck", "univpll_d6_d8",
};

static const char * const spi_parents[] = {
	"tck_26m_mx9_ck", "mainpll_d5_d4", "mainpll_d6_d4", "msdcpll_d4",
};

static const char * const msdc5hclk_parents[] = {
	"tck_26m_mx9_ck", "mainpll_d4_d2", "mainpll_d6_d2",
};

static const char * const msdc50_0_parents[] = {
	"tck_26m_mx9_ck", "msdcpll_ck", "msdcpll_d2", "univpll_d4_d4",
	"mainpll_d6_d2", "univpll_d4_d2",
};

static const char * const msdc30_1_parents[] = {
	"tck_26m_mx9_ck", "univpll_d6_d2", "mainpll_d6_d2", "mainpll_d7_d2",
	"msdcpll_d2",
};

static const char * const audio_parents[] = {
	"tck_26m_mx9_ck", "mainpll_d5_d8", "mainpll_d7_d8", "mainpll_d4_d16",
};

static const char * const aud_intbus_parents[] = {
	"tck_26m_mx9_ck", "mainpll_d4_d4", "mainpll_d7_d4",
};

static const char * const pwrap_ulposc_parents[] = {
	"osc_d10", "tck_26m_mx9_ck", "osc_d4", "osc_d7", "osc_d8", "osc_d16",
};

static const char * const atb_parents[] = {
	"tck_26m_mx9_ck", "mainpll_d4_d2", "mainpll_d5_d2",
};

static const char * const sspm_parents[] = {
	"tck_26m_mx9_ck", "mainpll_d6_d2", "mainpll_d5_d2", "mainpll_d9",
	"mainpll_d4_d2", "mainpll_d7",
};

static const char * const disp_pwm_parents[] = {
	"tck_26m_mx9_ck", "univpll_d6_d4", "osc_d2", "osc_d4", "osc_d16",
};

static const char * const usb_parents[] = {
	"tck_26m_mx9_ck", "univpll_d5_d4", "univpll_d6_d4", "univpll_d5_d2",
};

static const char * const ssusb_xhci_parents[] = {
	"tck_26m_mx9_ck", "univpll_d5_d4", "univpll_d6_d4", "univpll_d5_d2",
};

static const char * const i2c_parents[] = {
	"tck_26m_mx9_ck", "mainpll_d4_d8", "univpll_d5_d4",
};

static const char * const seninf_parents[] = {
	"tck_26m_mx9_ck", "univpll_d4_d4", "univpll_d6_d2", "univpll_d4_d2",
	"tvdpll_d2", "mmpll_d7", "mmpll_d6", "univpll_d5",
};

static const char * const seninf1_parents[] = {
	"tck_26m_mx9_ck", "univpll_d4_d4", "univpll_d6_d2", "univpll_d4_d2",
	"tvdpll_d2", "mmpll_d7", "mmpll_d6", "univpll_d5",
};

static const char * const seninf2_parents[] = {
	"tck_26m_mx9_ck", "univpll_d4_d4", "univpll_d6_d2", "univpll_d4_d2",
	"tvdpll_d2", "mmpll_d7", "mmpll_d6", "univpll_d5",
};

static const char * const seninf3_parents[] = {
	"tck_26m_mx9_ck", "univpll_d4_d4", "univpll_d6_d2", "univpll_d4_d2",
	"tvdpll_d2", "mmpll_d7", "mmpll_d6", "univpll_d5",
};

static const char * const dxcc_parents[] = {
	"tck_26m_mx9_ck", "mainpll_d4_d2", "mainpll_d4_d4", "mainpll_d4_d8",
};

static const char * const aud_engen1_parents[] = {
	"tck_26m_mx9_ck", "apll1_d2", "apll1_d4", "apll1_d8",
};

static const char * const aud_engen2_parents[] = {
	"tck_26m_mx9_ck", "apll2_d2", "apll2_d4", "apll2_d8",
};

static const char * const aes_ufsfde_parents[] = {
	"tck_26m_mx9_ck", "mainpll_d4", "mainpll_d4_d2", "mainpll_d6",
	"mainpll_d4_d4", "univpll_d4_d2", "univpll_d6",
};

static const char * const ufs_parents[] = {
	"tck_26m_mx9_ck", "mainpll_d4_d4", "mainpll_d4_d8", "univpll_d4_d4",
	"mainpll_d6_d2", "mainpll_d5_d2", "msdcpll_d2",
};

static const char * const aud_1_parents[] = {
	"tck_26m_mx9_ck", "apll1_ck",
};

static const char * const aud_2_parents[] = {
	"tck_26m_mx9_ck", "apll2_ck",
};

static const char * const adsp_parents[] = {
	"tck_26m_mx9_ck", "mainpll_d6", "mainpll_d5_d2", "univpll_d4_d4",
	"univpll_d4", "univpll_d6", "ulposc_ck", "adsppll_ck",
};

static const char * const dpmaif_main_parents[] = {
	"tck_26m_mx9_ck", "univpll_d4_d4", "mainpll_d6", "mainpll_d4_d2",
	"univpll_d4_d2",
};

static const char * const venc_parents[] = {
	"tck_26m_mx9_ck", "mmpll_d4_d2", "mainpll_d6", "univpll_d4_d2",
	"mainpll_d4_d2", "univpll_d6", "mmpll_d6", "mainpll_d5_d2",
	"mainpll_d6_d2", "mmpll_d9", "univpll_d4_d4", "mainpll_d4",
	"univpll_d4", "univpll_d5", "univpll_d5_d2", "mainpll_d5",
};

static const char * const vdec_parents[] = {
	"tck_26m_mx9_ck", "univpll_192m_d2", "univpll_d5_d4", "mainpll_d5",
	"mainpll_d5_d2", "mmpll_d6_d2", "univpll_d5_d2", "mainpll_d4_d2",
	"univpll_d4_d2", "univpll_d7", "mmpll_d7", "mmpll_d6", "univpll_d5",
	"mainpll_d4", "univpll_d4", "univpll_d6",
};

static const char * const camtm_parents[] = {
	"tck_26m_mx9_ck", "univpll_d4_d4", "univpll_d6_d2", "univpll_d6_d4",
};

static const char * const pwm_parents[] = {
	"tck_26m_mx9_ck", "univpll_d4_d8",
};

static const char * const audio_h_parents[] = {
	"tck_26m_mx9_ck", "univpll_d7_d2", "apll1_ck", "apll2_ck",
};

static const char * const mcupm_parents[] = {
	"tck_26m_mx9_ck", "univpll_d6_d2", "mainpll_d5_d2", "mainpll_d6_d2",
};

static const char * const spmi_m_mst_parents[] = {
	"tck_26m_mx9_ck", "f26m_d2", "osc_d8", "osc_d10", "osc_d16", "osc_d7",
	"clkrtc", "mainpll_d7_d8", "mainpll_d6_d8", "mainpll_d5_d8",
};

static const char * const dvfsrc_parents[] = {
	"tck_26m_mx9_ck", "osc_d10",
};

static const char * const mem_sub_parents[] = {
	"tck_26m_mx9_ck", "univpll_d4_d4", "mainpll_d6_d2", "mainpll_d5_d2",
	"mainpll_d4_d2", "mainpll_d6", "mmpll_d7", "mainpll_d5", "univpll_d5",
	"mainpll_d4",
};

static const char * const aes_msdcfde_parents[] = {
	"tck_26m_mx9_ck", "mainpll_d4_d2", "mainpll_d6", "mainpll_d4_d4",
	"univpll_d4_d2", "univpll_d6",
};

static const char * const ufs_mbist_parents[] = {
	"tck_26m_mx9_ck", "mainpll_d4_d2", "univpll_d4_d2", "tvdpll_d2",
};

static const char * const mfg_internal2_parents[] = {
	"mfg_internal1_ck", "mfgpll1_ck",
};

static const char * const mfg_internal1_parents[] = {
	"tck_26m_mx9_ck", "mfgpll4_ck",
};

static const char * const ap2conn_host_parents[] = {
	"tck_26m_mx9_ck", "mainpll_d7_d4",
};

static const char * const msdc_new_rx_parents[] = {
	"tck_26m_mx9_ck", "msdcpll_ck", "msdcpll_d2", "univpll_d4_d4",
	"mainpll_d6_d2", "univpll_d4_d2",
};

/* CLK_CFG_SET and CLK_CFG_CLR are at CLK_CFG + 4 and + 8. */
static const struct mt6877_mux_desc top_muxes[] = {
	{ CLK_TOP_AXI_SEL, "axi_sel", axi_parents,
	  ARRAY_SIZE(axi_parents), CLK_IS_CRITICAL,
	  0x010, 0, 3, 7, 0x4, 0 },
	{ CLK_TOP_SPM_SEL, "spm_sel", spm_parents,
	  ARRAY_SIZE(spm_parents), CLK_IS_CRITICAL,
	  0x010, 8, 2, 15, 0x4, 1 },
	{ CLK_TOP_SCP_SEL, "scp_sel", scp_parents,
	  ARRAY_SIZE(scp_parents), 0,
	  0x010, 16, 3, 23, 0x4, 2 },
	{ CLK_TOP_BUS_AXIMEM_SEL, "bus_aximem_sel", bus_aximem_parents,
	  ARRAY_SIZE(bus_aximem_parents), CLK_IS_CRITICAL,
	  0x010, 24, 3, 31, 0x4, 3 },
	{ CLK_TOP_DISP0_SEL, "disp0_sel", disp0_parents,
	  ARRAY_SIZE(disp0_parents), 0,
	  0x020, 0, 4, 7, 0x4, 4 },
	{ CLK_TOP_MDP0_SEL, "mdp0_sel", mdp0_parents,
	  ARRAY_SIZE(mdp0_parents), 0,
	  0x020, 8, 4, 15, 0x4, 5 },
	{ CLK_TOP_IMG1_SEL, "img1_sel", img1_parents,
	  ARRAY_SIZE(img1_parents), 0,
	  0x020, 16, 4, 23, 0x4, 6 },
	{ CLK_TOP_IPE_SEL, "ipe_sel", ipe_parents,
	  ARRAY_SIZE(ipe_parents), 0,
	  0x020, 24, 4, 31, 0x4, 7 },
	{ CLK_TOP_DPE_SEL, "dpe_sel", dpe_parents,
	  ARRAY_SIZE(dpe_parents), 0,
	  0x030, 0, 3, 7, 0x4, 8 },
	{ CLK_TOP_CAM_SEL, "cam_sel", cam_parents,
	  ARRAY_SIZE(cam_parents), 0,
	  0x030, 8, 4, 15, 0x4, 9 },
	{ CLK_TOP_CCU_SEL, "ccu_sel", ccu_parents,
	  ARRAY_SIZE(ccu_parents), 0,
	  0x030, 16, 3, 23, 0x4, 10 },
	{ CLK_TOP_DSP_SEL, "dsp_sel", dsp_parents,
	  ARRAY_SIZE(dsp_parents), 0,
	  0x030, 24, 3, 31, 0x4, 11 },
	{ CLK_TOP_DSP1_SEL, "dsp1_sel", dsp1_parents,
	  ARRAY_SIZE(dsp1_parents), 0,
	  0x040, 0, 3, 7, 0x4, 12 },
	{ CLK_TOP_DSP2_SEL, "dsp2_sel", dsp2_parents,
	  ARRAY_SIZE(dsp2_parents), 0,
	  0x040, 8, 3, 15, 0x4, 13 },
	{ CLK_TOP_DSP4_SEL, "dsp4_sel", dsp4_parents,
	  ARRAY_SIZE(dsp4_parents), 0,
	  0x040, 24, 3, 31, 0x4, 15 },
	{ CLK_TOP_DSP7_SEL, "dsp7_sel", dsp7_parents,
	  ARRAY_SIZE(dsp7_parents), 0,
	  0x050, 16, 3, 23, 0x4, 18 },
	{ CLK_TOP_CAMTG_SEL, "camtg_sel", camtg_parents,
	  ARRAY_SIZE(camtg_parents), 0,
	  0x050, 24, 3, 31, 0x4, 19 },
	{ CLK_TOP_CAMTG2_SEL, "camtg2_sel", camtg2_parents,
	  ARRAY_SIZE(camtg2_parents), 0,
	  0x060, 0, 3, 7, 0x4, 20 },
	{ CLK_TOP_CAMTG3_SEL, "camtg3_sel", camtg3_parents,
	  ARRAY_SIZE(camtg3_parents), 0,
	  0x060, 8, 3, 15, 0x4, 21 },
	{ CLK_TOP_CAMTG4_SEL, "camtg4_sel", camtg4_parents,
	  ARRAY_SIZE(camtg4_parents), 0,
	  0x060, 16, 3, 23, 0x4, 22 },
	{ CLK_TOP_CAMTG5_SEL, "camtg5_sel", camtg5_parents,
	  ARRAY_SIZE(camtg5_parents), 0,
	  0x060, 24, 3, 31, 0x4, 23 },
	{ CLK_TOP_UART_SEL, "uart_sel", uart_parents,
	  ARRAY_SIZE(uart_parents), 0,
	  0x070, 0, 1, 7, 0x4, 24 },
	{ CLK_TOP_SPI_SEL, "spi_sel", spi_parents,
	  ARRAY_SIZE(spi_parents), CLK_IS_CRITICAL,
	  0x070, 8, 2, 15, 0x4, 25 },
	{ CLK_TOP_MSDC5HCLK_SEL, "msdc5hclk_sel", msdc5hclk_parents,
	  ARRAY_SIZE(msdc5hclk_parents), 0,
	  0x070, 16, 2, 23, 0x4, 26 },
	{ CLK_TOP_MSDC50_0_SEL, "msdc50_0_sel", msdc50_0_parents,
	  ARRAY_SIZE(msdc50_0_parents), 0,
	  0x070, 24, 3, 31, 0x4, 27 },
	{ CLK_TOP_MSDC30_1_SEL, "msdc30_1_sel", msdc30_1_parents,
	  ARRAY_SIZE(msdc30_1_parents), 0,
	  0x080, 0, 3, 7, 0x4, 28 },
	{ CLK_TOP_AUDIO_SEL, "audio_sel", audio_parents,
	  ARRAY_SIZE(audio_parents), 0,
	  0x080, 8, 2, 15, 0x4, 29 },
	{ CLK_TOP_AUD_INTBUS_SEL, "aud_intbus_sel", aud_intbus_parents,
	  ARRAY_SIZE(aud_intbus_parents), 0,
	  0x080, 16, 2, 23, 0x4, 30 },
	{ CLK_TOP_PWRAP_ULPOSC_SEL, "pwrap_ulposc_sel", pwrap_ulposc_parents,
	  ARRAY_SIZE(pwrap_ulposc_parents), 0,
	  0x080, 24, 3, 31, 0x8, 0 },
	{ CLK_TOP_ATB_SEL, "atb_sel", atb_parents,
	  ARRAY_SIZE(atb_parents), CLK_IS_CRITICAL,
	  0x090, 0, 2, 7, 0x8, 1 },
	{ CLK_TOP_SSPM_SEL, "sspm_sel", sspm_parents,
	  ARRAY_SIZE(sspm_parents), CLK_IS_CRITICAL,
	  0x090, 8, 3, 15, 0x8, 2 },
	{ CLK_TOP_DISP_PWM_SEL, "disp_pwm_sel", disp_pwm_parents,
	  ARRAY_SIZE(disp_pwm_parents), 0,
	  0x090, 24, 3, 31, 0x8, 4 },
	{ CLK_TOP_USB_SEL, "usb_sel", usb_parents,
	  ARRAY_SIZE(usb_parents), 0,
	  0x0a0, 0, 2, 7, 0x8, 5 },
	{ CLK_TOP_SSUSB_XHCI_SEL, "ssusb_xhci_sel", ssusb_xhci_parents,
	  ARRAY_SIZE(ssusb_xhci_parents), 0,
	  0x0a0, 8, 2, 15, 0x8, 6 },
	{ CLK_TOP_I2C_SEL, "i2c_sel", i2c_parents,
	  ARRAY_SIZE(i2c_parents), 0,
	  0x0b0, 0, 2, 7, 0x8, 9 },
	{ CLK_TOP_SENINF_SEL, "seninf_sel", seninf_parents,
	  ARRAY_SIZE(seninf_parents), 0,
	  0x0b0, 8, 3, 15, 0x8, 10 },
	{ CLK_TOP_SENINF1_SEL, "seninf1_sel", seninf1_parents,
	  ARRAY_SIZE(seninf1_parents), 0,
	  0x0b0, 16, 3, 23, 0x8, 11 },
	{ CLK_TOP_SENINF2_SEL, "seninf2_sel", seninf2_parents,
	  ARRAY_SIZE(seninf2_parents), 0,
	  0x0b0, 24, 3, 31, 0x8, 12 },
	{ CLK_TOP_SENINF3_SEL, "seninf3_sel", seninf3_parents,
	  ARRAY_SIZE(seninf3_parents), 0,
	  0x0c0, 0, 3, 7, 0x8, 13 },
	{ CLK_TOP_DXCC_SEL, "dxcc_sel", dxcc_parents,
	  ARRAY_SIZE(dxcc_parents), CLK_IS_CRITICAL,
	  0x0c0, 8, 2, 15, 0x8, 14 },
	{ CLK_TOP_AUD_ENGEN1_SEL, "aud_engen1_sel", aud_engen1_parents,
	  ARRAY_SIZE(aud_engen1_parents), 0,
	  0x0c0, 16, 2, 23, 0x8, 15 },
	{ CLK_TOP_AUD_ENGEN2_SEL, "aud_engen2_sel", aud_engen2_parents,
	  ARRAY_SIZE(aud_engen2_parents), 0,
	  0x0c0, 24, 2, 31, 0x8, 16 },
	{ CLK_TOP_AES_UFSFDE_SEL, "aes_ufsfde_sel", aes_ufsfde_parents,
	  ARRAY_SIZE(aes_ufsfde_parents), 0,
	  0x0d0, 0, 3, 7, 0x8, 17 },
	{ CLK_TOP_UFS_SEL, "ufs_sel", ufs_parents,
	  ARRAY_SIZE(ufs_parents), 0,
	  0x0d0, 8, 3, 15, 0x8, 18 },
	{ CLK_TOP_AUD_1_SEL, "aud_1_sel", aud_1_parents,
	  ARRAY_SIZE(aud_1_parents), 0,
	  0x0d0, 16, 1, 23, 0x8, 19 },
	{ CLK_TOP_AUD_2_SEL, "aud_2_sel", aud_2_parents,
	  ARRAY_SIZE(aud_2_parents), 0,
	  0x0d0, 24, 1, 31, 0x8, 20 },
	{ CLK_TOP_ADSP_SEL, "adsp_sel", adsp_parents,
	  ARRAY_SIZE(adsp_parents), 0,
	  0x0e0, 0, 3, 7, 0x8, 21 },
	{ CLK_TOP_DPMAIF_MAIN_SEL, "dpmaif_main_sel", dpmaif_main_parents,
	  ARRAY_SIZE(dpmaif_main_parents), 0,
	  0x0e0, 8, 3, 15, 0x8, 22 },
	{ CLK_TOP_VENC_SEL, "venc_sel", venc_parents,
	  ARRAY_SIZE(venc_parents), 0,
	  0x0e0, 16, 4, 23, 0x8, 23 },
	{ CLK_TOP_VDEC_SEL, "vdec_sel", vdec_parents,
	  ARRAY_SIZE(vdec_parents), 0,
	  0x0e0, 24, 4, 31, 0x8, 24 },
	{ CLK_TOP_CAMTM_SEL, "camtm_sel", camtm_parents,
	  ARRAY_SIZE(camtm_parents), 0,
	  0x0f0, 0, 2, 7, 0x8, 25 },
	{ CLK_TOP_PWM_SEL, "pwm_sel", pwm_parents,
	  ARRAY_SIZE(pwm_parents), 0,
	  0x0f0, 8, 1, 15, 0x8, 26 },
	{ CLK_TOP_AUDIO_H_SEL, "audio_h_sel", audio_h_parents,
	  ARRAY_SIZE(audio_h_parents), 0,
	  0x0f0, 16, 2, 23, 0x8, 27 },
	{ CLK_TOP_MCUPM_SEL, "mcupm_sel", mcupm_parents,
	  ARRAY_SIZE(mcupm_parents), CLK_IS_CRITICAL,
	  0x0f0, 24, 2, 31, 0x8, 28 },
	{ CLK_TOP_SPMI_M_MST_SEL, "spmi_m_mst_sel", spmi_m_mst_parents,
	  ARRAY_SIZE(spmi_m_mst_parents), 0,
	  0x100, 8, 4, 15, 0x8, 30 },
	{ CLK_TOP_DVFSRC_SEL, "dvfsrc_sel", dvfsrc_parents,
	  ARRAY_SIZE(dvfsrc_parents), CLK_IS_CRITICAL,
	  0x100, 16, 1, 23, 0xc, 0 },
	{ CLK_TOP_MEM_SUB_SEL, "mem_sub_sel", mem_sub_parents,
	  ARRAY_SIZE(mem_sub_parents), CLK_IS_CRITICAL,
	  0x100, 24, 4, 31, 0xc, 1 },
	{ CLK_TOP_AES_MSDCFDE_SEL, "aes_msdcfde_sel", aes_msdcfde_parents,
	  ARRAY_SIZE(aes_msdcfde_parents), 0,
	  0x110, 0, 3, 7, 0xc, 2 },
	{ CLK_TOP_UFS_MBIST_SEL, "ufs_mbist_sel", ufs_mbist_parents,
	  ARRAY_SIZE(ufs_mbist_parents), 0,
	  0x110, 24, 2, 31, 0xc, 5 },
	{ CLK_TOP_MFG_INTERNAL2_SEL, "mfg_internal2_sel", mfg_internal2_parents,
	  ARRAY_SIZE(mfg_internal2_parents), 0,
	  0x120, 18, 1, -1, 0, -1 },
	{ CLK_TOP_MFG_INTERNAL1_SEL, "mfg_internal1_sel", mfg_internal1_parents,
	  ARRAY_SIZE(mfg_internal1_parents), 0,
	  0x120, 19, 1, -1, 0, -1 },
	{ CLK_TOP_AP2CONN_HOST_SEL, "ap2conn_host_sel", ap2conn_host_parents,
	  ARRAY_SIZE(ap2conn_host_parents), CLK_IS_CRITICAL,
	  0x180, 0, 1, 7, 0xc, 6 },
	{ CLK_TOP_MSDC_NEW_RX_SEL, "msdc_new_rx_sel", msdc_new_rx_parents,
	  ARRAY_SIZE(msdc_new_rx_parents), 0,
	  0x180, 8, 3, 15, 0xc, 7 },
};

static const struct mt6877_audio_mux top_audio_muxes[] = {
	{ CLK_TOP_APLL_I2S0_MCK_SEL, "apll_i2s0_mck_sel",
	  { "aud_1_sel", "aud_2_sel" }, 0x320, 16 },
	{ CLK_TOP_APLL_I2S1_MCK_SEL, "apll_i2s1_mck_sel",
	  { "aud_1_sel", "aud_2_sel" }, 0x320, 17 },
	{ CLK_TOP_APLL_I2S2_MCK_SEL, "apll_i2s2_mck_sel",
	  { "aud_1_sel", "aud_2_sel" }, 0x320, 18 },
	{ CLK_TOP_APLL_I2S3_MCK_SEL, "apll_i2s3_mck_sel",
	  { "aud_1_sel", "aud_2_sel" }, 0x320, 19 },
	{ CLK_TOP_APLL_I2S4_MCK_SEL, "apll_i2s4_mck_sel",
	  { "aud_1_sel", "aud_2_sel" }, 0x320, 20 },
	{ CLK_TOP_APLL_I2S5_MCK_SEL, "apll_i2s5_mck_sel",
	  { "aud_1_sel", "aud_2_sel" }, 0x320, 21 },
	{ CLK_TOP_APLL_I2S6_MCK_SEL, "apll_i2s6_mck_sel",
	  { "aud_1_sel", "aud_2_sel" }, 0x320, 22 },
	{ CLK_TOP_APLL_I2S7_MCK_SEL, "apll_i2s7_mck_sel",
	  { "aud_1_sel", "aud_2_sel" }, 0x320, 23 },
	{ CLK_TOP_APLL_I2S8_MCK_SEL, "apll_i2s8_mck_sel",
	  { "aud_1_sel", "aud_2_sel" }, 0x320, 24 },
	{ CLK_TOP_APLL_I2S9_MCK_SEL, "apll_i2s9_mck_sel",
	  { "aud_1_sel", "aud_2_sel" }, 0x320, 25 },
};

static const struct mt6877_audio_div top_audio_divs[] = {
	{ CLK_TOP_APLL12_DIV0, "apll12_div0", "apll_i2s0_mck_sel",
	  0x328, 0, 8, 0x320, 0 },
	{ CLK_TOP_APLL12_DIV1, "apll12_div1", "apll_i2s1_mck_sel",
	  0x328, 8, 8, 0x320, 1 },
	{ CLK_TOP_APLL12_DIV2, "apll12_div2", "apll_i2s2_mck_sel",
	  0x328, 16, 8, 0x320, 2 },
	{ CLK_TOP_APLL12_DIV3, "apll12_div3", "apll_i2s3_mck_sel",
	  0x328, 24, 8, 0x320, 3 },
	{ CLK_TOP_APLL12_DIV4, "apll12_div4", "apll_i2s4_mck_sel",
	  0x334, 0, 8, 0x320, 4 },
	{ CLK_TOP_APLL12_DIVB, "apll12_divb", "apll12_div4",
	  0x334, 8, 8, 0x320, 5 },
	{ CLK_TOP_APLL12_DIV5, "apll12_div5", "apll_i2s5_mck_sel",
	  0x334, 16, 8, 0x320, 6 },
	{ CLK_TOP_APLL12_DIV6, "apll12_div6", "apll_i2s6_mck_sel",
	  0x334, 24, 8, 0x320, 7 },
	{ CLK_TOP_APLL12_DIV7, "apll12_div7", "apll_i2s7_mck_sel",
	  0x338, 0, 8, 0x320, 8 },
	{ CLK_TOP_APLL12_DIV8, "apll12_div8", "apll_i2s8_mck_sel",
	  0x338, 8, 8, 0x320, 9 },
	{ CLK_TOP_APLL12_DIV9, "apll12_div9", "apll_i2s9_mck_sel",
	  0x338, 16, 8, 0x320, 10 },
};
