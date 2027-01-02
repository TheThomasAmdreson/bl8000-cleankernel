/* SPDX-License-Identifier: GPL-2.0-only */
/* BL8000 Image scp_clks +1d867a8 and syss +1d86b98. */

static const struct mt6877_pg_desc mt6877_domains[] = {
	{
		.id = CLK_PG_MD, .name = "PG_MD",
		.ctrl = 0xe00,
		.status = { 0xef0, 0xef4, BIT(0) },
		.protect = {
			{ PROT_INFRA, MD1_INFRA_PROTECT },
			{ PROT_MD, MD1_BUS_PROTECT },
		},
		.release = { 1, 0 },
		.nsteps = 2,
	},
	{
		.id = CLK_PG_CONN, .name = "PG_CONN",
		.ctrl = 0xe04,
		.status = { 0xef0, 0xef4, BIT(1) },
		.protect = {
			{ PROT_INFRA, 0x00042000 },
			{ PROT_INFRA, 0x00084000 },
		},
		.release = { 1, 0 },
		.nsteps = 2,
	},
	{
		.id = CLK_PG_DISP, .name = "PG_DISP",
		.ctrl = 0xe48,
		.status = { 0xef0, 0xef4, BIT(18) },
		.pre = {
			.keep = { "disp0_sel" },
			.temporary = "mdp0_sel",
		},
		.post = {
			.keep = {
				"mm_smi_common", "mm_smi_infra",
				"mm_smi_iommu", "mm_smi_gals",
			},
			.temporary = "mdp_smi0",
		},
		.protect = {
			{ PROT_MM, 0x05015405 },
			{ PROT_INFRA, 0x00000040 },
			{ PROT_MM, 0x0a02800a },
		},
		.release = { 1, 2, 0 },
		.nsteps = 3,
	},
	{
		.id = CLK_PG_MFG0, .name = "PG_MFG0",
		.ctrl = 0xe80,
		.status = { 0xef8, 0xefc, BIT(0) },
	},
	{
		.id = CLK_PG_MFG1, .name = "PG_MFG1",
		.parent = "PG_MFG0",
		.ctrl = 0xe84,
		.status = { 0xef8, 0xefc, BIT(1) },
		.protect = {
			{ PROT_INFRA_2, 0x00000060 },
			{ PROT_INFRA, 0x00600000 },
		},
		.release = { 1, 0 },
		.nsteps = 2,
	},
	{
		.id = CLK_PG_MFG2, .name = "PG_MFG2",
		.parent = "PG_MFG0",
		.ctrl = 0xe88,
		.status = { 0xef8, 0xefc, BIT(2) },
	},
	{
		.id = CLK_PG_MFG3, .name = "PG_MFG3",
		.parent = "PG_MFG0",
		.ctrl = 0xe8c,
		.status = { 0xef8, 0xefc, BIT(3) },
	},
	{
		.id = CLK_PG_MFG4, .name = "PG_MFG4",
		.parent = "PG_MFG0",
		.ctrl = 0xe90,
		.status = { 0xef8, 0xefc, BIT(4) },
	},
	{
		.id = CLK_PG_MFG5, .name = "PG_MFG5",
		.parent = "PG_MFG0",
		.ctrl = 0xe94,
		.status = { 0xef8, 0xefc, BIT(5) },
	},
	{
		.id = CLK_PG_ISP0, .name = "PG_ISP0",
		.parent = "PG_DISP",
		.ctrl = 0xe24,
		.status = { 0xef0, 0xef4, BIT(9) },
		.pre = {
			.keep = { "img1_sel" },
		},
		.post = {
			.keep = { "imgsys1_larb9", "imgsys1_gals" },
		},
		.protect = {
			{ PROT_MM, 0x00004000 },
			{ PROT_MM, 0x00008000 },
		},
		.release = { 1, 0 },
		.nsteps = 2,
	},
	{
		.id = CLK_PG_ISP1, .name = "PG_ISP1",
		.parent = "PG_DISP",
		.ctrl = 0xe28,
		.status = { 0xef0, 0xef4, BIT(10) },
		.pre = {
			.keep = { "img1_sel" },
		},
		.post = {
			.keep = {
				"imgsys2_larb9", "imgsys2_larb10",
				"imgsys2_gals",
			},
		},
	},
	{
		.id = CLK_PG_IPE, .name = "PG_IPE",
		.parent = "PG_DISP",
		.ctrl = 0xe2c,
		.status = { 0xef0, 0xef4, BIT(11) },
		.pre = {
			.keep = { "ipe_sel" },
		},
		.post = {
			.keep = {
				"ipe_larb19", "ipe_larb20",
				"ipe_smi_subcom", "ipe_gals",
			},
		},
		.protect = {
			{ PROT_MM, 0x00010000 },
			{ PROT_MM, 0x00020000 },
		},
		.release = { 1, 0 },
		.nsteps = 2,
	},
	{
		.id = CLK_PG_VDEC, .name = "PG_VDEC",
		.parent = "PG_DISP",
		.ctrl = 0xe30,
		.status = { 0xef0, 0xef4, BIT(12) },
		.pre = {
			.keep = { "vdec_sel" },
		},
		.post = {
			.keep = { "vde2_vdec_cken" },
		},
		.protect = {
			{ PROT_MM, 0x01000000 },
			{ PROT_MM, 0x02000000 },
		},
		.release = { 1, 0 },
		.nsteps = 2,
	},
	{
		.id = CLK_PG_VENC, .name = "PG_VENC",
		.parent = "PG_DISP",
		.ctrl = 0xe38,
		.status = { 0xef0, 0xef4, BIT(14) },
		.pre = {
			.keep = { "venc_sel" },
		},
		.post = {
			.keep = { "ven1_cke1_venc" },
		},
		.protect = {
			{ PROT_MM, 0x04000000 },
			{ PROT_MM, 0x08000000 },
		},
		.release = { 1, 0 },
		.nsteps = 2,
	},
	{
		.id = CLK_PG_AUDIO, .name = "PG_AUDIO",
		.ctrl = 0xe54,
		.status = { 0xef0, 0xef4, BIT(21) },
		.pre = {
			.keep = { "aud_intbus_sel" },
		},
		.post = {
			.keep = { "ifrao_audio26m", "ifrao_audio" },
		},
		.protect = {
			{ PROT_INFRA_2, 0x00000010 },
		},
		.release = { 0 },
		.nsteps = 1,
	},
	{
		.id = CLK_PG_ADSP_DORMANT, .name = "PG_ADSP_DORMANT",
		.ctrl = 0xe58,
		.status = { 0xef0, 0xef4, BIT(22) },
		.pre = {
			.keep = { "adsp_sel" },
		},
		.protect = {
			{ PROT_INFRA_2, 0x00000008 },
		},
		.release = { 0 },
		.nsteps = 1,
	},
	{
		.id = CLK_PG_CAM, .name = "PG_CAM",
		.parent = "PG_DISP",
		.ctrl = 0xe5c,
		.status = { 0xef0, 0xef4, BIT(23) },
		.pre = {
			.keep = { "cam_sel" },
		},
		.post = {
			.keep = {
				"cam_m_larb13", "cam_m_larb14",
				"cam_m_ccu_gals", "cam_m_cam2mm_gals",
			},
		},
		.protect = {
			{ PROT_INFRA_2, 0x00000001 },
			{ PROT_MM, 0x00000005 },
			{ PROT_INFRA_1, 0x00400000 },
			{ PROT_MM, 0x0000000a },
		},
		.release = { 2, 3, 0, 1 },
		.nsteps = 4,
	},
	{
		.id = CLK_PG_CAM_RAWA, .name = "PG_CAM_RAWA",
		.parent = "PG_CAM",
		.ctrl = 0xe60,
		.status = { 0xef0, 0xef4, BIT(24) },
		.post = {
			.keep = { "cam_ra_larbx" },
		},
	},
	{
		.id = CLK_PG_CAM_RAWB, .name = "PG_CAM_RAWB",
		.parent = "PG_CAM",
		.ctrl = 0xe64,
		.status = { 0xef0, 0xef4, BIT(25) },
		.post = {
			.keep = { "cam_rb_larbx" },
		},
	},
	{
		.id = CLK_PG_CSI, .name = "PG_CSI",
		.parent = "PG_CAM",
		.ctrl = 0xe78,
		.status = { 0xef0, 0xef4, BIT(30) },
	},
	{
		.id = CLK_PG_APU, .name = "PG_APU",
		.ctrl = 0x670,
		.status = { 0x178, 0x178, BIT(5) },
		.pre = {
			.keep = { "dsp_sel", "dsp7_sel" },
		},
	},
};
