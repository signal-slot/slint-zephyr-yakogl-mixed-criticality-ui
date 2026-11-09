#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Do the rich UI and the safety layer agree about where things go, on both
# panels, in both designs (the meter cluster and the medical monitor)?
#
#   tests/ui_layers/run.sh
#
# Not a twister suite -- there is no testcase.yaml, and `west twister -T tests`
# walks past it -- because what is under test is two Slint designs, and the way
# to test a design is to draw it. This renders both of them, on this machine,
# with the same renderers the two cores use, and compares the pixels.
# tools/uicheck/check.py explains what it asks and why.
#
# It also checks that ui/<panel>/cluster-layout.slint is what the current
# include/cluster/ui_layout.h generates. A layout header edited without
# regenerating would otherwise pass every check here while the firmware
# built from the stale file drew somewhere else.
#
# Needs a host toolchain the Zephyr builds do not: cargo, a Slint checkout
# (MCUI_SLINT_DIR), a yakogl checkout for its cluster design (YAKOGL_DIR, or
# ../yakogl), an EGL that gives a surfaceless or llvmpipe context,
# Noto Sans, and Pillow. It says which one is missing rather than skipping
# quietly -- a layout check that silently does not run is worse than none.
#
# Everything lands under build/, never /tmp.
set -u

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$HERE/../.." && pwd)
OUT=$ROOT/build/uicheck
fails=0

step() {
	printf '\n=== %s\n' "$1"
}

step "the generated layouts are what ui_layout.h says"
if ! python3 "$ROOT/scripts/gen_layout_slint.py" --check; then
	echo "FAIL: run scripts/gen_layout_slint.py and commit the result"
	fails=$((fails + 1))
fi

# Every pairing a board runs, on both panels:
#   mcui cluster / mcui medical  this repository's rich UI (supervisor/rich_ui,
#                                the AM62P Supervisor's) over the safety layer
#                                as the R5F sets it (it draws the fuel gauge)
#   yakogl cluster               yakogl's route-3 cluster (the i.MX8MP A53's)
#                                over the safety layer as the M7 sets it
run() {
	design=$1 scene=$2 name=$3 panel=$4
	step "$panel, $design $name: the rich UI and the safety layer, rendered and composited"
	if UICHECK_DESIGN=$design UICHECK_SCENE=$scene \
		"$ROOT/tools/uicheck/run.sh" "$panel" "$OUT/out-$panel-$design-$name"; then
		:
	else
		echo "FAIL: $panel $design $name"
		fails=$((fails + 1))
	fi
}
for panel in 1024x600 1280x800; do
	run mcui 0 cluster "$panel"
	run mcui 1 medical "$panel"
	run yakogl 0 cluster "$panel"
done

printf '\n'
if [ "$fails" -eq 0 ]; then
	echo "ui_layers: PASS (both panels; mcui cluster and medical, yakogl cluster)"
	exit 0
fi
echo "ui_layers: $fails FAILED"
exit 1
