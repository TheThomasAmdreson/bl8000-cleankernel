/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
#ifndef _UAPI_BL8000_NVDATA_H
#define _UAPI_BL8000_NVDATA_H

#include <linux/ioctl.h>
#include <linux/types.h>

/* Firmware MD1 V151 and V155.P4. Only for the exclusive, already opened CCCI FS
 * stream. The ABI never accepts a path, block offset or arbitrary size. */
#define BL_NV_RECORDS 156U
#define BL_NV_MAX_BYTES (8U << 20)
#define BL_NV_LAYOUT 0x9714dd3fU

struct bl_nv_catalog {
	__u32 layout;
	__u32 count;
	__u32 size[BL_NV_RECORDS];
};

struct bl_nv_copy {
	__u32 layout;
	__u32 index;
	__u32 bytes;
	__u32 reserved;
	__aligned_u64 destination;
};

/* Failure of the last unsuccessful BL_NV_INDEX on this open file,
 * for the issuing thread only. Zero reserved word, NUL-terminated
 * fixed tokens. No file metadata or calibration payload.
 */
struct bl_nv_status {
	__s32 error;
	__u32 reserved;
	char step[24];
	char detail[24];
};

#define BL_NV_INDEX _IOR(0xb8, 0x61, struct bl_nv_catalog)
#define BL_NV_FETCH _IOW(0xb8, 0x62, struct bl_nv_copy)
#define BL_NV_FINISH _IO(0xb8, 0x63)
#define BL_NV_LAST_ERROR _IOR(0xb8, 0x64, struct bl_nv_status)

/* Literal offsets within the firmware file, never block addresses.
 * Values below refer to V151. For V155.P4 add 0x8018 to each value.
 * The ordered set of 156 names and the ABI are unchanged.
 */
#define BL_NV_NAMES(X) \
	X(  0, "ML0B_000", 0x1f3fb38) \
	X(  1, "ML4A_000", 0x1f3fc78) \
	X(  2, "ML5A_000", 0x1f3fcb8) \
	X(  3, "ML09_001", 0x1f3fd38) \
	X(  4, "ML0C_000", 0x1f3fdf8) \
	X(  5, "ML0D_000", 0x1f3fe38) \
	X(  6, "MLXD_000", 0x1f3fef8) \
	X(  7, "MLXE_000", 0x1f3ff38) \
	X(  8, "ML0F_000", 0x1f3ffb8) \
	X(  9, "ML10_000", 0x1f3fff8) \
	X( 10, "ML08_000", 0x1f40038) \
	X( 11, "ML11_000", 0x1f40078) \
	X( 12, "MLXH_000", 0x1f400b8) \
	X( 13, "MLXI_000", 0x1f400f8) \
	X( 14, "ML12_000", 0x1f40138) \
	X( 15, "ML13_000", 0x1f40178) \
	X( 16, "ML14_000", 0x1f401b8) \
	X( 17, "FT01_000", 0x1f40638) \
	X( 18, "NL04_000", 0x1f42bf8) \
	X( 19, "NL06_000", 0x1f42c38) \
	X( 20, "NL08_000", 0x1f42c78) \
	X( 21, "NL0E_000", 0x1f42db8) \
	X( 22, "NL0F_002", 0x1f42df8) \
	X( 23, "NL0K_000", 0x1f42fb8) \
	X( 24, "NL0M_000", 0x1f43078) \
	X( 25, "NL1C_000", 0x1f432f8) \
	X( 26, "NL1F_000", 0x1f433b8) \
	X( 27, "CC00_001", 0x1f437b8) \
	X( 28, "CC01_001", 0x1f437f8) \
	X( 29, "CC02_001", 0x1f43838) \
	X( 30, "CC03_001", 0x1f43878) \
	X( 31, "CC04_001", 0x1f438b8) \
	X( 32, "CC05_001", 0x1f438f8) \
	X( 33, "CC06_001", 0x1f43938) \
	X( 34, "CC0T_001", 0x1f43978) \
	X( 35, "CC0U_001", 0x1f439b8) \
	X( 36, "CC09_001", 0x1f439f8) \
	X( 37, "CC0A_001", 0x1f43a38) \
	X( 38, "CC0B_001", 0x1f43a78) \
	X( 39, "CC0C_001", 0x1f43ab8) \
	X( 40, "CC0D_002", 0x1f43af8) \
	X( 41, "CC0E_002", 0x1f43b38) \
	X( 42, "CC0F_002", 0x1f43b78) \
	X( 43, "CC0G_002", 0x1f43bb8) \
	X( 44, "CC0H_002", 0x1f43bf8) \
	X( 45, "CC0I_002", 0x1f43c38) \
	X( 46, "CC0P_001", 0x1f43c78) \
	X( 47, "UL10_000", 0x1f44ff8) \
	X( 48, "UL11_001", 0x1f45038) \
	X( 49, "UL12_001", 0x1f45078) \
	X( 50, "UL13_001", 0x1f450b8) \
	X( 51, "UL14_001", 0x1f450f8) \
	X( 52, "UL15_001", 0x1f45138) \
	X( 53, "UL16_001", 0x1f45178) \
	X( 54, "UL17_001", 0x1f451b8) \
	X( 55, "UL18_001", 0x1f451f8) \
	X( 56, "UL19_001", 0x1f45238) \
	X( 57, "UL1A_001", 0x1f45278) \
	X( 58, "ULB0_001", 0x1f452b8) \
	X( 59, "ULB1_001", 0x1f452f8) \
	X( 60, "UL1B_000", 0x1f45338) \
	X( 61, "UL1C_000", 0x1f45378) \
	X( 62, "UL1D_000", 0x1f453b8) \
	X( 63, "UL1E_000", 0x1f453f8) \
	X( 64, "UL1F_000", 0x1f45438) \
	X( 65, "UL1G_000", 0x1f45478) \
	X( 66, "UL1H_000", 0x1f454b8) \
	X( 67, "UL1I_000", 0x1f454f8) \
	X( 68, "UL1J_000", 0x1f45538) \
	X( 69, "UL1K_000", 0x1f45578) \
	X( 70, "ULB2_000", 0x1f455b8) \
	X( 71, "ULB3_000", 0x1f455f8) \
	X( 72, "UL1M_000", 0x1f45638) \
	X( 73, "UL1N_000", 0x1f45678) \
	X( 74, "UL1O_000", 0x1f456b8) \
	X( 75, "UL1P_000", 0x1f456f8) \
	X( 76, "UL1Q_000", 0x1f45738) \
	X( 77, "UL1R_000", 0x1f45778) \
	X( 78, "UL1S_000", 0x1f457b8) \
	X( 79, "UL1T_000", 0x1f457f8) \
	X( 80, "UL1U_000", 0x1f45838) \
	X( 81, "UL1V_000", 0x1f45878) \
	X( 82, "ULB4_000", 0x1f458b8) \
	X( 83, "ULB5_000", 0x1f458f8) \
	X( 84, "HL10_001", 0x1f45938) \
	X( 85, "HL11_001", 0x1f45978) \
	X( 86, "HL12_001", 0x1f459b8) \
	X( 87, "HL13_001", 0x1f459f8) \
	X( 88, "HL14_001", 0x1f45a38) \
	X( 89, "HL15_001", 0x1f45a78) \
	X( 90, "HL16_001", 0x1f45ab8) \
	X( 91, "HL17_001", 0x1f45af8) \
	X( 92, "HL18_001", 0x1f45b38) \
	X( 93, "HL19_001", 0x1f45b78) \
	X( 94, "ULB6_001", 0x1f45bb8) \
	X( 95, "ULB7_001", 0x1f45bf8) \
	X( 96, "ULBC_000", 0x1f46238) \
	X( 97, "ULBD_000", 0x1f46278) \
	X( 98, "ULBQ_000", 0x1f462b8) \
	X( 99, "ULBR_000", 0x1f462f8) \
	X(100, "ULBS_000", 0x1f46338) \
	X(101, "ULBT_000", 0x1f46378) \
	X(102, "ULBU_000", 0x1f463b8) \
	X(103, "ULBV_000", 0x1f463f8) \
	X(104, "ULBW_000", 0x1f46438) \
	X(105, "ULBX_000", 0x1f46478) \
	X(106, "ULBY_000", 0x1f464b8) \
	X(107, "ULBZ_000", 0x1f464f8) \
	X(108, "ULC0_000", 0x1f46538) \
	X(109, "ULC1_000", 0x1f46578) \
	X(110, "LA05_002", 0x1f46638) \
	X(111, "LA06_002", 0x1f46678) \
	X(112, "LA07_002", 0x1f466b8) \
	X(113, "LA08_002", 0x1f466f8) \
	X(114, "LA09_002", 0x1f46738) \
	X(115, "LA0A_002", 0x1f46778) \
	X(116, "LA0B_002", 0x1f467b8) \
	X(117, "LA0C_002", 0x1f467f8) \
	X(118, "LA0D_002", 0x1f46838) \
	X(119, "LA0E_002", 0x1f46878) \
	X(120, "LA0F_002", 0x1f468b8) \
	X(121, "LA0G_002", 0x1f468f8) \
	X(122, "LA0H_002", 0x1f46938) \
	X(123, "LA0I_002", 0x1f46978) \
	X(124, "LA0J_004", 0x1f469b8) \
	X(125, "LA0K_006", 0x1f469f8) \
	X(126, "LA0L_002", 0x1f46a38) \
	X(127, "LA0M_002", 0x1f46a78) \
	X(128, "LA0N_002", 0x1f46ab8) \
	X(129, "LA0O_002", 0x1f46af8) \
	X(130, "LA0Q_002", 0x1f46b38) \
	X(131, "LA0T_000", 0x1f46bf8) \
	X(132, "LA0U_000", 0x1f46c38) \
	X(133, "LA0V_002", 0x1f46c78) \
	X(134, "LA1U_000", 0x1f46cb8) \
	X(135, "LA1V_000", 0x1f46cf8) \
	X(136, "LA27_000", 0x1f47078) \
	X(137, "LA28_000", 0x1f470b8) \
	X(138, "LA29_000", 0x1f470f8) \
	X(139, "LA2A_000", 0x1f47138) \
	X(140, "YS00_000", 0x1f47178) \
	X(141, "YS01_000", 0x1f471b8) \
	X(142, "YS03_000", 0x1f471f8) \
	X(143, "EA03_000", 0x1f472b8) \
	X(144, "EL91_000", 0x1f47678) \
	X(145, "EL93_000", 0x1f476b8) \
	X(146, "EA6Q_000", 0x1f47778) \
	X(147, "EL0Z_000", 0x1f478b8) \
	X(148, "EL85_001", 0x1f47978) \
	X(149, "EA54_000", 0x1f47ab8) \
	X(150, "EA56_000", 0x1f47af8) \
	X(151, "EA58_000", 0x1f47b38) \
	X(152, "EL8A_000", 0x1f47d78) \
	X(153, "EL8E_000", 0x1f47e78) \
	X(154, "EL9E_000", 0x1f48038) \
	X(155, "EL9H_000", 0x1f48138)

#endif
