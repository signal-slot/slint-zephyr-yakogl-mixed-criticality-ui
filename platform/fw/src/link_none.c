/* SPDX-License-Identifier: Apache-2.0 */
/* stand-alone build: no A53 link (QEMU / bring-up) */
#include "fw.h"

int fw_link_init(void)
{
	return 0;
}

void fw_link_send_snapshot(const struct cluster_snapshot *s)
{
	ARG_UNUSED(s);
}

void fw_link_send_ecg(const struct cluster_ecg_block *b)
{
	ARG_UNUSED(b);
}

int fw_link_poll(struct plat *p, uint64_t now_ms)
{
	ARG_UNUSED(p);
	ARG_UNUSED(now_ms);
	return 0;
}

void fw_link_send_touch(const struct cluster_touch *t)
{
	ARG_UNUSED(t);
}

void fw_link_send_vsync(const struct cluster_vsync *v)
{
	ARG_UNUSED(v);
}

void fw_link_get_stats(struct fw_link_stats *out)
{
	*out = (struct fw_link_stats){0};
}
