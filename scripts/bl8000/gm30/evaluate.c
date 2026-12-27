// SPDX-License-Identifier: GPL-2.0-only
/* Host tool. No USB, device nodes, calibration files or SOC publication. */
#include <stdio.h>
#include <stdlib.h>

#include "gm30_c.h"
#include "gm30_nag.h"
#include "factory-curves.h"

static int replay_nag(const int *p)
{
	struct gm30_nag_raw a;
	struct gm30_nag view;
	int i;

	for (i = 0; i < 10; i++)
		if (p[i] < 0 || p[i] > 65535)
			return -ERANGE;
	a = (struct gm30_nag_raw){
		p[0], p[1], p[2], p[3], p[4],
		p[5], p[6], p[7], p[8], p[9],
	};
	/* The gauge only exposes nag_pair after two equal complete reads. */
	if (gm30_nag_verified(&view, &a))
		return -ENODATA;
	printf("NAFG · отсчётов %d, VBAT %.1f мВ, дельта %.1f мВ. "
	       "Новое событие не доказано, накопление не применяется.\n",
	       view.count, view.vbat / 10.0, view.cumulative / 10.0);
	return 0;
}

int main(int argc, char **argv)
{
	struct gm30_profile profile;
	struct gm30_snapshot rtc;
	struct gm30_c c;
	int x[21], i, ret, ocv, q;

	if (argc != 12 && argc != 22)
		return 2;
	for (i = 1; i < argc; i++) {
		char *end;
		long n;

		errno = 0;
		n = strtol(argv[i], &end, 10);
		if (errno || end == argv[i] || *end || !gm30_i32(n))
			return 2;
		x[i - 1] = (int)n;
	}
	if (x[4] < 0x5900 || x[4] > 0x59ff || x[5] < 0 || x[5] > 255 ||
	    x[6] < 0 || x[6] > 255 || x[7] < 0 || x[7] > 65535 ||
	    x[8] < 0 || x[8] > 1 || x[9] < 0 || x[9] > 1 ||
	    x[10] < -37000 || x[10] > 37000)
		return 2;
	ret = gm30_decode_boot(x[4], (unsigned int)x[5] << 8,
			       (unsigned int)x[6] << 8, x[7], x[8], &rtc);
	if (ret)
		return 2;
	printf("Сохранённые признаки · ошибка RTC %d, снятие батареи %d, "
	       "NV_FAIL %d, зарядник при старте %d.\n",
	       rtc.rtc_invalid, rtc.removed, rtc.nv_fail, rtc.pl_charger);
	if (argc != 22 || replay_nag(x + 11))
		puts("Нет пригодной пары NAFG. Ветвь V не обновлялась.");
	if (gm30_construct(curves, x[0], x[3], &profile) ||
	    gm30_swocv(profile.active, GM30_N, x[1], x[2], &ocv)) {
		puts("Данные вне проверенной области модели. Расчёт остановлен.");
		return 2;
	}
	q = profile.qmax[1];
	printf("Профиль при %d °C · RAC %d мОм, Vboot %.1f → %.1f мВ, "
	       "Qmax %.1f → %.1f мА·ч, расчётный SWOCV %.1f мВ.\n",
	       x[0], x[3], profile.vboot[0] / 10.0,
	       profile.vboot[1] / 10.0, profile.qmax[0] / 10.0,
	       q / 10.0, ocv / 10.0);
	if (x[9] && !rtc.removed && !rtc.rtc_invalid && !rtc.nv_fail &&
	    !gm30_c_update(&profile, ocv, x[10], 10000, 10000, 10000, &c))
		printf("За интервал пары CAR · %+.1f мА·ч, вклад в C при "
		       "единичных коэффициентах %+.2f п. п.\n",
		       x[10] / 10.0, (c.d0 - c.dod) / 100.0);
	else
		puts("Нет пригодной пары CAR для оценки изменения заряда.");
	puts("Текущий SOC неизвестен. Этот расчёт не управляет зарядкой.");
	return 0;
}
