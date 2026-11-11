/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Which picture the panel shows first: see first_picture.h.
 */
#include "first_picture.h"

void first_picture_init(struct first_picture *fp, uint32_t deadline_ms)
{
	fp->deadline_ms = deadline_ms;
	fp->kind = FIRST_PICTURE_NONE;
	fp->state = deadline_ms == 0U ? FIRST_PICTURE_LIT : FIRST_PICTURE_WAIT;
}

bool first_picture_latch(struct first_picture *fp, const struct first_picture_latched *l)
{
	switch (fp->state) {
	case FIRST_PICTURE_WAIT:
		/* Both planes hold their part: the first lit frame is the composite. */
		if (l->layer && !l->layer_opaque && l->app_picture) {
			fp->state = FIRST_PICTURE_LIT;
			fp->kind = FIRST_PICTURE_COMPOSITE;
			return true;
		}
		return false;
	case FIRST_PICTURE_FALLBACK:
		/* Only the opaque layer: an application frame that arrives after
		 * the deadline joins the lit panel the usual way, it does not
		 * race the opaque render that is already on its way.
		 */
		if (l->layer && l->layer_opaque) {
			fp->state = FIRST_PICTURE_LIT;
			fp->kind = FIRST_PICTURE_OWN;
			return true;
		}
		return false;
	case FIRST_PICTURE_LIT:
	default:
		return false;
	}
}

bool first_picture_deadline(struct first_picture *fp, uint32_t now_ms, bool app_picture)
{
	if (fp->state != FIRST_PICTURE_WAIT || now_ms < fp->deadline_ms || app_picture) {
		return false;
	}
	fp->state = FIRST_PICTURE_FALLBACK;
	return true;
}

bool first_picture_layer_alive(const struct first_picture *fp, bool app_picture)
{
	return fp->state == FIRST_PICTURE_WAIT ? true : app_picture;
}
