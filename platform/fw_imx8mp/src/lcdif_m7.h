/* SPDX-License-Identifier: Apache-2.0 */
#ifndef MCUI_M7_LCDIF_H_
#define MCUI_M7_LCDIF_H_

#include <stdbool.h>
#include <stdint.h>

/* What the LCDIF is doing right now, read out of its own registers. */
struct lcdif_m7_state {
	bool running;      /* layer enabled and the display on */
	uint32_t width;    /* CTRLDESCL0_1 */
	uint32_t height;
	uint32_t pitch;    /* CTRLDESCL0_3, bytes per row */
	uint32_t bytes_pp; /* from CTRLDESCL0_5's BPP field */
	uint32_t fb;       /* CTRLDESCL_LOW0_4: the address being scanned */
	uint32_t fb_high;  /* CTRLDESCL_HIGH0_4, bits 35:32 */
	uint32_t ctrl;     /* the raw registers, for the status block */
	uint32_t disp_para;
	uint32_t desc5;
};

/* Read the chain's state. Never writes; safe while Linux owns the LCDIF. */
void lcdif_m7_read(struct lcdif_m7_state *s);

/*
 * Point the scan-out at `phys` and wait for the hardware to latch it.
 * CTRLDESCL0_5.SHADOW_LOAD_EN is set after the address pair is written and
 * the hardware clears it at the next vblank, so the return value is also the
 * measured time to that frame boundary: `*wait_us`, which is how a caller
 * with no panel to look at knows the chain is really scanning.
 * Returns 0, or -ETIMEDOUT if no vblank arrived within two frames.
 */
int lcdif_m7_set_fb(uint32_t phys, uint32_t *wait_us);

/* The panel backlight, PWM3. `_ensure_on()` programs it only when it is off. */
bool lcdif_m7_backlight_on(void);
void lcdif_m7_backlight_ensure_on(void);
uint32_t lcdif_m7_backlight_cr(void);

#endif /* MCUI_M7_LCDIF_H_ */
