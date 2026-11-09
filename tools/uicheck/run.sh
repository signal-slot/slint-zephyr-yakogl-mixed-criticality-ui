#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
#
# Render the rich UI and the safety layer for one panel and one scene and
# check that they line up. See tests/ui_layers/run.sh, which runs this for
# every pairing the boards have.
#
#   tools/uicheck/run.sh <panel> <output dir>
#   UICHECK_SCENE=1 tools/uicheck/run.sh 1024x600 build/uicheck/out-medical
#
# Which rich design, and how the safety layer is set for it:
#   UICHECK_DESIGN=mcui    (default) this repository's rich UI,
#                          supervisor/rich_ui/ui/cluster.slint: the AM62P's,
#                          with the R5F drawing the fuel gauge
#                          (UICHECK_APP_DRAWS_FUEL=0)
#   UICHECK_DESIGN=yakogl  yakogl's examples/slint/ui/cluster.slint: the
#                          i.MX8MP route-3 cluster, which draws the fuel gauge
#                          itself (UICHECK_APP_DRAWS_FUEL=1, the M7's setting)
#   UICHECK_SCENE          0 (default) the meter cluster, 1 the medical monitor
#
# Needs, and says so rather than guessing:
#   MCUI_SLINT_DIR   a Slint checkout (scripts/env.sh sets it)
#   for UICHECK_DESIGN=yakogl: UICHECK_CLUSTER, examples/slint/ui/cluster.slint
#                      of a yakogl checkout (https://github.com/signal-slot/yakogl);
#                      defaults to $YAKOGL_DIR, else the sibling ../yakogl checkout
#   an EGL that gives a surfaceless/llvmpipe context, and Noto Sans installed
set -euo pipefail

PANEL=${1:?usage: run.sh <panel: 1024x600|1280x800> <output dir>}
OUT=${2:?usage: run.sh <panel> <output dir>}
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)

: "${MCUI_SLINT_DIR:?set MCUI_SLINT_DIR to a Slint checkout}"
if [ ! -f "$MCUI_SLINT_DIR/api/rs/slint/Cargo.toml" ]; then
	echo "MCUI_SLINT_DIR='$MCUI_SLINT_DIR' is not a Slint checkout" >&2
	exit 2
fi
DESIGN=${UICHECK_DESIGN:-mcui}
SCENE=${UICHECK_SCENE:-0}
case "$DESIGN" in
mcui)
	UICHECK_CLUSTER="$ROOT/supervisor/rich_ui/ui/cluster.slint"
	: "${UICHECK_APP_DRAWS_FUEL:=0}"
	;;
yakogl)
	: "${UICHECK_CLUSTER:=${YAKOGL_DIR:-$ROOT/../yakogl}/examples/slint/ui/cluster.slint}"
	if [ ! -f "$UICHECK_CLUSTER" ]; then
		echo "UICHECK_CLUSTER='$UICHECK_CLUSTER' is not yakogl's rich cluster design." >&2
		echo "Set YAKOGL_DIR=<yakogl> or UICHECK_CLUSTER=<yakogl>/examples/slint/ui/cluster.slint" >&2
		exit 2
	fi
	: "${UICHECK_APP_DRAWS_FUEL:=1}"
	;;
*)
	echo "UICHECK_DESIGN='$DESIGN': mcui or yakogl" >&2
	exit 2
	;;
esac
case "$SCENE" in
0) SCENE_NAME=cluster ;;
1) SCENE_NAME=medical ;;
*) echo "UICHECK_SCENE='$SCENE': 0 (cluster) or 1 (medical)" >&2; exit 2 ;;
esac
LAYOUT="$ROOT/ui/$PANEL"
[ -f "$LAYOUT/cluster-layout.slint" ] || { echo "no generated layout for panel '$PANEL'" >&2; exit 2; }

W=${PANEL%x*}
H=${PANEL#*x}
# one build per design: the design is compiled in, and the two would
# otherwise rebuild each other's renderer on every run
BUILD="$ROOT/build/uicheck/build-$DESIGN"
mkdir -p "$BUILD" "$OUT"
sed "s|@SLINT_DIR@|$MCUI_SLINT_DIR|g" "$ROOT/tools/uicheck/Cargo.toml.in" > "$BUILD/Cargo.toml"
cp -r "$ROOT/tools/uicheck/src" "$ROOT/tools/uicheck/build.rs" "$BUILD/"

export UICHECK_CLUSTER
export UICHECK_SAFETY="$ROOT/platform/fw/ui/safety.slint"
export UICHECK_INCLUDE="$ROOT/platform/fw/ui"
export UICHECK_SCENE="$SCENE" UICHECK_APP_DRAWS_FUEL
export MCUI_LAYOUT_DIR="$LAYOUT"
export CARGO_TARGET_DIR="$BUILD/target"
export UICHECK_W="$W" UICHECK_H="$H"
# the waveform commands' width, as the producer on the A53 builds them
export UICHECK_WAVE_W=$(sed -n 's/^#define MD_WAVE_CMD_W *\([0-9]*\).*/\1/p' "$ROOT/include/cluster/ui_layout.h")

echo "### building the host renderers for $PANEL ($DESIGN design)"
cargo build --release --manifest-path "$BUILD/Cargo.toml" --quiet

BIN="$CARGO_TARGET_DIR/release"
echo "### rendering the $SCENE_NAME scene (app-draws-fuel $UICHECK_APP_DRAWS_FUEL)"
UICHECK_STANDALONE=0 UICHECK_OUT="$OUT/rich.png"            "$BIN/rich"
UICHECK_STANDALONE=1 UICHECK_OUT="$OUT/rich_standalone.png" "$BIN/rich"
UICHECK_ALIVE=1      UICHECK_OUT="$OUT/safety.png"          "$BIN/safety" > "$OUT/safety_rects.json"
UICHECK_ALIVE=0      UICHECK_OUT="$OUT/safety_alone.png"    "$BIN/safety" > "$OUT/safety_alone_rects.json"
UICHECK_ALIVE=0 UICHECK_EVER=1 UICHECK_OUT="$OUT/safety_restarting.png" "$BIN/safety" > "$OUT/safety_restarting_rects.json"

echo "### checking"
python3 "$ROOT/tools/uicheck/check.py" --panel "$PANEL" --dir "$OUT" --layout "$LAYOUT" --scene "$SCENE_NAME"
