// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdio.h>

#include "gm30_c.h"
#include "factory-curves.h"

int main(void)
{
	static const int rac[] = { 1, 50, 110, 190, 340, 475, 837, 1440 };
	struct gm30_profile p;
	struct gm30_c c;
	struct gm30_seed seed;
	struct gm30_initial in = { 0 };
	struct gm30_vc vc = { 0 };
	int t, car, v_soc, v_dod, raw;
	unsigned int i;

	assert(gm30_construct(curves, -11, 125, &p) == -ERANGE);
	assert(gm30_construct(curves, 51, 125, &p) == -ERANGE);
	assert(gm30_construct(curves, 25, 0, &p) == -EINVAL);
	assert(gm30_construct(curves, 25, INT_MAX, &p) == -EINVAL);
	for (t = -10; t <= 50; t++) {
		for (i = 0; i < sizeof(rac) / sizeof(rac[0]); i++) {
			int ret = gm30_construct(curves, t, rac[i], &p);

			if (ret) {
				assert(ret == -ENODATA);
				printf("%d %d -1\n", t, rac[i]);
				continue;
			}
			for (car = -1879; car <= 1879; car += 1879) {
				assert(!gm30_c_update(&p, 39842, car, 9625,
						       9960, 9892, &c));
				printf("%d %d %d %d %d %d %d %d %d %d %d %d\n",
				       t, rac[i], p.min_v, p.vboot[0], p.qmax[0],
				       p.vboot[1], p.qmax[1], car, c.quse,
				       c.d0, c.dod, c.soc);
			}
		}
	}
	assert(!gm30_construct(curves, 25, 110, &p));
	assert(gm30_c_update(&p, 39000, INT_MAX, 10000, 10000,
			     10000, &c) == -ERANGE);
	assert(gm30_c_update(&p, 39000, 0, INT_MAX, 10000,
			     10000, &c) == -ERANGE);
	assert(gm30_c_update(&p, 0, 0, 10000, 10000, 10000, &c) < 0);
	assert(!gm30_c_update(&p, 44425, 1000, 10000, 10000, 10000, &c));
	assert(c.soc > 10000 && c.dod < 0);
	/* Path 12 only under explicit synthetic startup provenance. */
	in.temperature = 25;
	in.ptim_v = 40000;
	in.ptim_i = -1200;
	in.v = in.c = p.active;
	in.count = GM30_N;
	in.facts = GM30_BOOT | GM30_PROFILES | GM30_PTIM;
	assert(!gm30_decode_boot(0x5920, 0x2000, 0xb000, 48 << 9, 1,
				 &in.snap));
	assert(gm30_initial_seed(&in, &seed) == -ENODATA && !seed.path);
	in.nv = GM30_NV_UNAVAILABLE;
	assert(!gm30_initial_seed(&in, &seed) && seed.path == 12);
	assert(seed.c_ocv == 40117 && seed.c_ocv == seed.v_ocv);
	assert(!gm30_c_update(&p, seed.c_ocv, 0, 10000, 10000, 10000, &c));
	raw = seed.car_v;
	assert(!gm30_v_calc(seed.v_dod, c.quse, &raw, &v_dod, &v_soc));
	vc.mode = gm30_vc_init(seed.vc, 0);
	assert(!gm30_vc_select(&vc, c.soc, v_soc, 0, 0, 0));
	assert(vc.soc == c.soc && vc.soc == v_soc && vc.soc == seed.c_soc);
	assert(vc.soc > 0 && vc.soc < 10000);
	return 0;
}
