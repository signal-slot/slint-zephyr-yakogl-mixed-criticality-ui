/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Which picture the panel shows first (display_hw.c).
 *
 * The panel stays dark, with the display path running, until there is a
 * whole picture to show:
 *
 *   - the composite: the application's first frame latched on its plane under
 *     the safety layer, which has been rendered in its transparent form ahead
 *     and latched in the dark;
 *   - or, when no application picture has come by the deadline, the safety
 *     layer's own opaque picture, latched before the light goes on.
 *
 * Once the panel is lit this has nothing more to say: the layer follows the
 * application as display_hw.c always did.
 *
 * No Zephyr and no register in here, so tests/first_picture walks it on the
 * host. first_picture_latch() runs in the display's vsync interrupt,
 * first_picture_deadline() on the main thread with interrupts locked.
 */
#ifndef MCUI_FW_FIRST_PICTURE_H_
#define MCUI_FW_FIRST_PICTURE_H_

#include <stdbool.h>
#include <stdint.h>

enum first_picture_state {
	FIRST_PICTURE_WAIT,     /* dark; the layer is kept in its transparent form */
	FIRST_PICTURE_FALLBACK, /* dark; the deadline passed, the layer goes opaque */
	FIRST_PICTURE_LIT,
};

enum first_picture_kind {
	FIRST_PICTURE_NONE,      /* not lit yet, or never held dark (deadline 0) */
	FIRST_PICTURE_COMPOSITE, /* safety layer over the application's frame */
	FIRST_PICTURE_OWN,       /* the safety layer's own opaque picture */
};

struct first_picture {
	enum first_picture_state state;
	enum first_picture_kind kind;
	uint32_t deadline_ms;
};

/* What a vsync finds latched on the panel's planes. */
struct first_picture_latched {
	bool layer;        /* a rendered safety buffer is the one scanned out */
	bool layer_opaque; /* and it is the opaque form */
	bool app_picture;  /* a running application's frame is on its plane */
};

/* deadline_ms 0: the panel is not held dark at all (lit, kind NONE). */
void first_picture_init(struct first_picture *fp, uint32_t deadline_ms);

/* At a vsync. True when the backlight has to go on now: fp is LIT then and
 * fp->kind says with which picture. */
bool first_picture_latch(struct first_picture *fp, const struct first_picture_latched *l);

/* On the main thread, before the layer is rendered. app_picture as the main
 * thread sees it. True when this call gave up waiting: the layer has to be
 * rendered opaque now. An application picture that is already there at the
 * deadline is not given up on: the next vsync lights it. */
bool first_picture_deadline(struct first_picture *fp, uint32_t now_ms, bool app_picture);

/* The form the layer is rendered in: transparent while waiting, whatever
 * the application's state; after that, as the application's picture is
 * shown or not. */
bool first_picture_layer_alive(const struct first_picture *fp, bool app_picture);

static inline bool first_picture_lit(const struct first_picture *fp)
{
	return fp->state == FIRST_PICTURE_LIT;
}

#endif
