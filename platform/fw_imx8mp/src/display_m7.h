/* SPDX-License-Identifier: Apache-2.0 */
#ifndef MCUI_M7_DISPLAY_H_
#define MCUI_M7_DISPLAY_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "compose.h"

struct plat;

/*
 * Bring up the Slint safety layer. `direct` false: one overlay buffer,
 * composited into whatever goes on the panel. `direct` true: drawn into the
 * two M7 scan-out buffers in turn, so that with no A53 frame the buffer just
 * drawn is flipped as it is, and with one its covered pixels are blended into
 * that frame (display_m7.c says why that is the same picture).
 */
int display_m7_init(bool direct);

/*
 * Draw the safety layer for the current model state. `app_alive` tells it a
 * rich UI is painting underneath, so it keeps its background transparent;
 * `full` forgets the dirty-region history. Returns 1 when it drew, 0 when
 * nothing changed, -EBUSY in direct mode when both buffers are the panel's
 * (scanned, or named by a flip not yet seen to latch), <0 on error.
 */
int display_m7_render(struct plat *p, bool app_alive, bool full);

/*
 * Where the safety layer sits in the 1280x800 framebuffer. Slint never writes
 * outside this rectangle, so the compositor has nothing to look at elsewhere.
 * `index` is the offset of its top-left pixel in any of the framebuffers.
 */
void display_m7_extent(uint32_t *x, uint32_t *y, uint32_t *w, uint32_t *h);
size_t display_m7_offset(void);

/*
 * Where in that window the layer actually draws, as a bitmap the renderer's
 * dirty rectangles keep up to date (src/compose.h). The compositor walks it
 * instead of searching the window for transparent runs, which is the whole of
 * the difference between 15 ms a frame and 1 ms. Valid after
 * display_m7_init(); its coordinates are the window's, so a caller offsets
 * its buffers by display_m7_offset() first.
 */
struct compose_cover;
const struct compose_cover *display_m7_cover(void);

/* How many rectangles the last render reported: evidence, in the status
 * block, that the dirty-region path is the one running.
 */
uint32_t display_m7_dirty_rects(void);

/* The buffer holding the newest complete layer, and its address. */
const uint32_t *display_m7_layer(void);
uint32_t display_m7_layer_pa(void);
bool display_m7_direct(void);

/* What the LCDIF scans and what a flip has named without being seen to
 * latch (0: nothing), after every flip attempt: those buffers are not drawn
 * into. */
void display_m7_panel(uint32_t scanning, uint32_t pending);

#endif /* MCUI_M7_DISPLAY_H_ */
