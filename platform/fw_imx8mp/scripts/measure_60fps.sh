#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Take every number step 7 needs, in one board session.
#
#   BOARD_PW=<sudo password> BOARD_HOST=torizon@<board> [PUB_HZ=60] [SETTLE=4] \
#       platform/fw_imx8mp/scripts/measure_60fps.sh [out dir]
#
# The board is shared and reached through a lock, so this does the whole
# measurement in one ssh session rather than one per reading: start a producer,
# walk the four combinations of the two knobs, read the status block after each,
# stop the producer.
#
# The two knobs (src/m7_mem.h) are what make this a comparison on ONE running
# image rather than against numbers from another build on another day:
#
#   inplace     1 = blend into the frame the A53 published and flip to it
#               0 = the older path through the M7's own scan-out buffers
#   full_redraw 0 = repaint only what Slint says changed
#               1 = repaint the whole safety layer, as the firmware had to
#                   before the renderer was asked what it drew
#
# It WRITES four words of the M7's control block. Nothing else on the board is
# touched: no file, no service, no register. The M7 reads those words every
# frame and they are restored to the defaults (inplace 1, full_redraw 0) on the
# way out, including when the script is interrupted.
#
# It needs ~/mmio_rd and ~/frame_pub on the board; scripts/build_frame_pub.sh
# puts the second one there.
set -e

MCUI_ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
. "$(dirname -- "$0")/board_sh.sh"
OUT=${1:-$MCUI_ROOT/build/step7}
PUB_HZ=${PUB_HZ:-60}
SETTLE=${SETTLE:-4}
: "${BOARD_PW:?set BOARD_PW to the board sudo password}"

# struct m7_control, platform/fw_imx8mp/src/m7_mem.h. Pinned by
# tests/app_frame, which is what keeps these numbers from going stale.
CTRL_FULL_REDRAW=0x8100081c
CTRL_INPLACE=0x8100082c

mkdir -p "$OUT"

# The producer has to outlive the four readings: 4 * (SETTLE + a read) plus
# slack. It is killed explicitly at the end, and -n bounds it in case this
# script dies without getting there -- nothing should be left publishing into
# the M7's buffers after the session.
pub_frames=$(( PUB_HZ * (4 * (SETTLE + 3) + 10) ))

echo "### one session: producer at ${PUB_HZ} Hz, ${SETTLE}s per setting"
board_sh "
set -e
test -x ./mmio_rd || { echo 'no ~/mmio_rd on the board' >&2; exit 1; }
test -x ./frame_pub || { echo 'no ~/frame_pub on the board: run build_frame_pub.sh' >&2; exit 1; }

# Put the knobs back whatever happens, so the board is never left in a
# measuring configuration for the next session.
restore() {
	sudo ./mmio_rd $CTRL_INPLACE = 1 >/dev/null 2>&1 || true
	sudo ./mmio_rd $CTRL_FULL_REDRAW = 0 >/dev/null 2>&1 || true
	# By name, not by job: the sudo wrapper runs in a subshell, so \$! is
	# the subshell and killing it can leave the producer publishing into
	# the M7's buffers after this session has gone.
	sudo pkill -x frame_pub 2>/dev/null || true
}
trap restore EXIT INT TERM

sudo pkill -x frame_pub 2>/dev/null || true
sudo ./frame_pub -r $PUB_HZ -n $pub_frames -q > /tmp/frame_pub.log 2>&1 &
sleep 2

# A baseline before the first setting, so that every row's missed count is a
# rise during that setting. Without it the first row is a total since the M7
# started -- which includes however long it spent in the 10 Hz fallback before
# the producer appeared, and that swamps the number the column is for.
echo '=== inplace=- full_redraw=- (baseline)'
sudo ./mmio_rd 0x81000000 46

for setting in '1 0' '1 1' '0 0' '0 1'; do
	set -- \$setting
	sudo ./mmio_rd $CTRL_INPLACE = \$1 > /dev/null
	sudo ./mmio_rd $CTRL_FULL_REDRAW = \$2 > /dev/null
	sleep $SETTLE
	echo \"=== inplace=\$1 full_redraw=\$2\"
	sudo ./mmio_rd 0x81000000 46
done

sudo pkill -x frame_pub 2>/dev/null || true
sleep 1
echo '=== frame_pub'
cat /tmp/frame_pub.log
" | tee "$OUT/raw.txt"

echo
echo "### decoded"
awk -v names="magic version heartbeat uptime_ms safety_frame render_us compose_us compose_px fb_safety fb_app fb_scanout0 fb_scanout1 fb_w fb_h ui_up ui_err speed_x10 gear fuel_ml lcdif_flags lcdif_w lcdif_h lcdif_pitch lcdif_fb lcdif_prev_fb lcdif_flips lcdif_wait_us lcdif_err pwm_cr ring_addr ring_flags ring_verdict ring_beats ring_produced ring_seq ring_pa ring_taken ring_rejected ring_shown scan_px dirty_rects work_us frame_us fps_x100 missed inplace" '
BEGIN { n = split(names, name, " ");
	printf "%-22s %9s %9s %9s %9s %9s %10s %6s %8s %7s\n",
	       "setting", "render_us", "compose", "work_us", "frame_us", "scan_px",
	       "compose_px", "rects", "fps", "missed+" }
/^=== inplace/ { setting = $2 " " $3; baseline = ($4 == "(baseline)"); i = 0; next }
/^=== frame_pub/ { setting = ""; next }
/^0x/ && setting != "" {
	i++
	v[name[i]] = strtonum($2)
	if (i == n) {
		if (baseline) { prev_missed = v["missed"]; setting = ""; next }
		printf "%-22s %9d %9d %9d %9d %9d %10d %6d %5d.%02d %7d\n", setting,
		       v["render_us"], v["compose_us"], v["work_us"], v["frame_us"],
		       v["scan_px"], v["compose_px"], v["dirty_rects"],
		       int(v["fps_x100"] / 100), v["fps_x100"] % 100,
		       v["missed"] - prev_missed
		prev_missed = v["missed"]
	}
}' "$OUT/raw.txt"

echo
echo "raw: $OUT/raw.txt"
echo "the panel frame is 16510 us: work_us under that is the 60 fps claim."
echo "missed+ is the rise during that setting, not the total since boot."
echo "fps is over the last second, so with frame_pub it is the PRODUCER's rate:"
echo "the M7 flips once per published frame and frame_pub writes uncached DDR."
echo "work_us is the number that says what the M7 itself can sustain."
