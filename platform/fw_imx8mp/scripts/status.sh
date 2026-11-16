#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Read the M7's status block out of DDR and print it with its field names.
#
#   BOARD_PW=<sudo password> BOARD_HOST=torizon@<board> \
#       platform/fw_imx8mp/scripts/status.sh [--raw]
#
# The block is `struct m7_status` at M7_STATUS_ADDR (src/m7_mem.h), in the
# non-cacheable part of the M7's carveout, so it can be read at any moment
# without the M7 doing anything. --raw prints mmio_rd's own output, which is
# what belongs in a report; without it the words are decoded.
set -e

MCUI_ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
HOST=${HOST:-${BOARD_HOST:?set BOARD_HOST=torizon@<board>}}
STATUS_ADDR=0x81000000
STATUS_WORDS=76
: "${BOARD_PW:?set BOARD_PW to the board sudo password}"

raw=$(printf '%s\n' "$BOARD_PW" | ssh -o BatchMode=yes "$HOST" \
	"sudo -S -p '' ./mmio_rd $STATUS_ADDR $STATUS_WORDS")

if [ "$1" = "--raw" ]; then
	printf '%s\n' "$raw"
	exit 0
fi

printf '%s\n' "$raw" | awk '
BEGIN {
	split("magic version heartbeat uptime_ms safety_frame render_us compose_us " \
	      "compose_px fb_safety fb_app fb_scanout0 fb_scanout1 fb_w fb_h ui_up " \
	      "ui_err speed_x10 gear fuel_ml lcdif_flags lcdif_w lcdif_h lcdif_pitch " \
	      "lcdif_fb lcdif_prev_fb lcdif_flips lcdif_wait_us lcdif_err pwm_cr " \
	      "ring_addr ring_flags ring_verdict ring_beats ring_produced ring_seq " \
	      "ring_pa ring_taken ring_rejected ring_shown scan_px dirty_rects " \
	      "work_us frame_us fps_x100 missed inplace build_id phase stack_free " \
	      "fatal_count fatal_reason fatal_pc fatal_lr fatal_sp fatal_cfsr " \
	      "fatal_hfsr fatal_mmfar fatal_bfar latch_timeouts latch_max_us " \
	      "boot_mark page_addr bg_addr bg_state bg_render_us bg_checksum " \
	      "vehicle_gen ui_errors ui_alloc_fail ui_alloc_size sample_ticks " \
	      "sample_pc touch_seq touch_down touch_x touch_y", name, " ")
	# enum app_frame_verdict, platform/fw_imx8mp/src/app_frame.h
	split("no-ring no-frame A53-gone torn bad-geometry bad-address stale ok old-producer", verdict, " ")
	# CLUSTER_BG_*, include/cluster/frame_ring.h
	split("none rendering ready failed", bgst, " ")
	# M7_PHASE_*, src/m7_mem.h: how far through a tick it got
	split("boot model select render cover base compose flush flip account idle tick", ph, " ")
	i = 1
}
/^0x/ {
	v = $2
	dec = strtonum(v)
	extra = ""
	if (name[i] == "magic")       extra = (dec == 0x37464153 ? "  SAF7" : "  NOT RUNNING")
	if (name[i] == "lcdif_flags") extra = "  " (and(dec,1) ? "running " : "") \
					      (and(dec,2) ? "owned-by-M7 " : "") \
					      (and(dec,4) ? "geometry-ok" : "")
	if (name[i] == "pwm_cr")      extra = (and(dec,1) ? "  backlight ON" : "  backlight OFF")
	if (name[i] == "lcdif_err")   extra = (dec == 0 ? "  ok" : "  ERROR")
	if (name[i] == "ring_flags")  extra = "  " (and(dec,1) ? "attached " : "") \
					      (and(dec,2) ? "A53-alive " : "") \
					      (and(dec,4) ? "frame " : "") \
					      (and(dec,8) ? "in-place" : "")
	if (name[i] == "ring_verdict") extra = "  " (dec + 1 in verdict ? verdict[dec + 1] : "?")
	if (name[i] == "bg_state")    extra = "  " (dec + 1 in bgst ? bgst[dec + 1] : "?")
	if (name[i] == "bg_render_us") extra = sprintf("  %d.%03d ms, once", int(dec / 1000), dec % 1000)
	if (name[i] == "vehicle_gen") extra = (dec == 0 ? "  never published" : \
					       sprintf("  %d snapshots", dec / 2))
	if (name[i] == "fps_x100")    extra = sprintf("  %d.%02d fps", int(dec / 100), dec % 100)
	if (name[i] == "render_us" || name[i] == "compose_us" || name[i] == "work_us" || \
	    name[i] == "frame_us")    extra = sprintf("  %d.%03d ms", int(dec / 1000), dec % 1000)
	if (name[i] == "missed")      extra = (dec == 0 ? "  none" : "  panel frames the work did not fit into")
	# Which firmware is EXECUTING, not which file is on the disk. Compare it
	# against <build>/zephyr/mcui_build_id.txt.
	if (name[i] == "build_id")    extra = (dec == 0 ? "  UNSET" : "  this build")
	if (name[i] == "latch_timeouts") extra = (dec == 0 ? "  every flip latched" : \
					       "  FLIPS THE PANEL NEVER TOOK")
	if (name[i] == "latch_max_us") extra = sprintf("  worst vblank wait %d.%03d ms of 36.000 allowed", \
					       int(dec / 1000), dec % 1000)
	if (name[i] == "boot_mark")   extra = "  " (dec == 0 ? "NEVER STARTED" : \
		(and(dec,1) ? "mpu-enter " : "") (and(dec,2) ? "mpu-done " : "") \
		(and(dec,4) ? "main " : "") (and(dec,8) ? "ui " : "") \
		(and(dec,16) ? "loop" : ""))
	if (name[i] == "phase")       extra = "  " (dec + 1 in ph ? ph[dec + 1] : "?") \
					      "  <- where it was when this was read"
	if (name[i] == "stack_free")  extra = (dec == 0 ? "  not measured" : \
					       sprintf("  %d KiB of main never used", dec / 1024))
	if (name[i] == "fatal_count") extra = (dec == 0 ? "  no fault: a stop here is a hang" : \
					       "  FAULTED -- see the words below")
	# ARMv7-M CFSR: MMFSR is bits 0..7, BFSR 8..15, UFSR 16..31. MSTKERR
	# and MUNSTKERR are the two a stack overflow shows up as.
	if (name[i] == "fatal_cfsr" && dec != 0) extra = "  " \
		(and(dec,0x10) ? "MSTKERR(stacking) " : "") \
		(and(dec,0x08) ? "MUNSTKERR(unstacking) " : "") \
		(and(dec,0x02) ? "DACCVIOL " : "") (and(dec,0x01) ? "IACCVIOL " : "") \
		(and(dec,0x8000) ? "BFARVALID " : "") (and(dec,0x0200) ? "PRECISERR " : "") \
		(and(dec,0x0400) ? "IMPRECISERR " : "") \
		(and(dec,0x80) ? "MMARVALID" : "")
	printf "%-14s %s%s\n", name[i], v, extra
	i++
}'
