#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# route3_boot.sh -- put the board into route 3, once per boot. This is the
# script the mcui-route3.service unit runs ON THE BOARD, as root; it is
# installed by scripts/install_route3.sh and is not meant to be run from a
# host checkout.
#
# Route 3 is the arrangement docs/integration.md describes: the Cortex-M7 owns
# the panel, and the A53 is free to be kexec'd into Zephyr and publish frames
# into the shared ring. Getting there from a cold Torizon boot is four steps,
# and their ORDER is the whole difficulty:
#
#   1. wait until Linux is really scanning out -- DISP_PARA bit 31 set and a
#      scan-out address that is DDR and is not one of the M7's own buffers.
#      The M7 ADOPTS a running LCDIF; it has no code to bring the panel, the
#      DSIM, the bridge and the backlight up from cold, so starting it before
#      Linux has the chain running would leave a dark panel.
#   2. `docker pause` the demo container. That stops the DRM client flipping
#      while leaving the chain running and the DRM master held. `docker stop`
#      would run the full DRM disable path and take the chain down with it,
#      which is exactly what step 1 is waiting for. So: pause, never stop.
#   3. start our M7 firmware through remoteproc. It is built with
#      CONFIG_MCUI_M7_TAKEOVER_AT_BOOT=y, so it adopts the live LCDIF by
#      itself and needs no further write.
#   4. read back what happened and say so in one line, because after this the
#      A53 may be kexec'd at any moment and nobody can look at the panel.
#
# Re-running it is safe: if the M7 already owns the panel it says so and
# changes nothing. That is right at boot and wrong after an install, which is
# how a new ELF came to sit on the board on 2026-09-22 while the M7 went on
# running the old one and the installer reported success. --reload is the
# other case: replace the firmware in place. It does not wait for Linux and
# does not touch the demo container, because the panel is already the M7's --
# Linux is not scanning it and must not be handed it back. While the M7 is
# stopped the LCDIF keeps scanning the address it was last given, so the panel
# holds its last frame rather than going dark, and the new firmware (built
# with TAKEOVER_AT_BOOT) adopts that live chain when it starts.
#
# Usage (systemd does the first form):
#
#   route3_boot.sh            do it
#   route3_boot.sh --check    read everything, change nothing, report
#   route3_boot.sh --reload   replace the running firmware even when the M7
#                             already owns the panel (MCUI_RELOAD=1 does the
#                             same, for the service file)
#
# Every path and tool is an overridable variable so the logic can be exercised
# off the board against stubs -- see tests/route3_boot/run.sh, which is how
# this file is tested, since an agent session may not write to the board.
set -u

MMIO_RD=${MCUI_MMIO_RD:-/home/torizon/mmio_rd}
DOCKER=${MCUI_DOCKER:-docker}
RPROC=${MCUI_RPROC:-/sys/class/remoteproc/remoteproc0}
FW_PATH_PARAM=${MCUI_FW_PATH_PARAM:-/sys/module/firmware_class/parameters/path}
FW_DIR=${MCUI_FW_DIR:-/home/torizon/mcui}
FW_FILE=${MCUI_FW_FILE:-mcui_m7_route3.elf}
DEMO=${MCUI_DEMO:-sarta}
LOG=${MCUI_LOG:-/home/torizon/mcui/route3_boot.log}
RING_LOG=${MCUI_RING_LOG:-/home/torizon/mcui/ring_at_boot.txt}

# How long each wait may take. Linux gets the long one: the demo container is
# started by docker after multi-user.target and has been measured taking the
# better part of a minute to put its first frame up.
WAIT_LINUX=${MCUI_WAIT_LINUX:-180}
WAIT_M7=${MCUI_WAIT_M7:-20}
WAIT_OWNED=${MCUI_WAIT_OWNED:-15}
POLL=${MCUI_POLL:-2}

# LCDIFv3, and struct m7_status (src/m7_mem.h). Word offsets, not guesses:
# lcdif_flags is word 19, ring_addr word 29 and build_id word 46 of the status
# block. tests/app_frame pins the ones written down; add new ones at the end.
LCDIF_DISP_PARA=0x32e80010
LCDIF_LOW0_4=0x32e8020c
M7_STATUS=0x81000000
M7_LCDIF_FLAGS=0x8100004c
M7_RING_ADDR=0x81000074
M7_BUILD_ID=0x810000b8
M7_MAGIC=0x37464153

# The frame ring itself (m7_mem.h M7_RING_ADDR), not the status block's word
# that points at it. 32 words covers the header and the three slots.
M7_RING=0x81005000
RING_WORDS=32
RING_KEEP=8

# The page the A53's fatal hook writes before the SoC reset takes it down
# (m7_mem.h M7_A53_FAULT_ADDR). The M7 never touches it, so this dump is the
# only thing that ever reads it, and it is read here for the same reason the
# ring is: after the next firmware starts, nobody can tell what was there.
M7_A53_FAULT=0x81006000
FAULT_WORDS=16

# The M7's carveout, from m7_mem.h (M7_CACHEABLE_BASE and M7_CACHEABLE_SIZE):
# a scan-out address inside it is one of the buffers this system owns, which
# means the M7 already has the panel. It is 64 MiB, not the 32 MiB it was
# before the A53 needed three buffers of its own -- and those three live at
# 0x8140_8000, 0x8200_8000 and 0x8240_8000, two of them above the old end. With
# the M7 compositing into them and scanning them out, a stale 32 MiB bound here
# would read the panel's own address as "Linux is scanning" and start the M7 a
# second time.
CARVEOUT_LO=0x80000000
CARVEOUT_HI=0x84000000
# This board's DDR. A scan-out address outside it is not a frame buffer at all.
DDR_LO=0x40000000
DDR_HI=0xc0000000

CHECK=no
RELOAD=${MCUI_RELOAD:-0}
case "$RELOAD" in 1|yes|true) RELOAD=yes ;; *) RELOAD=no ;; esac
case "${1:-}" in
--check)  CHECK=yes ;;
--reload) RELOAD=yes ;;
"") ;;
*) echo "usage: route3_boot.sh [--check|--reload]" >&2; exit 2 ;;
esac

# One log file, truncated per boot, world-readable: the sessions that drive
# the A53 can read it over plain ssh, and they cannot read the journal.
mkdir -p "$(dirname -- "$LOG")" 2>/dev/null || true
: > "$LOG" 2>/dev/null || LOG=/dev/null
chmod 644 "$LOG" 2>/dev/null || true

say() {
	printf '%s route3: %s\n' "$(date -u '+%H:%M:%S')" "$*" | tee -a "$LOG"
}

# mmio_rd prints "<addr>: <value>". An unreadable address must not turn into
# an empty string that later compares equal to something: say 0x0 and let the
# caller's own test fail.
#
# Parsed with `read`, not awk: this half runs ON THE BOARD, where awk may be
# busybox's, which has neither strtonum() nor and(). Everything below is
# either shell arithmetic or shell word splitting for that reason.
rd() {
	v=$("$MMIO_RD" "$1" 1 2>/dev/null | while read -r a b _rest; do
		case "$a" in 0x*) printf '%s\n' "$b"; break ;; esac
	done)
	case "$v" in 0x*) printf '%s\n' "$v" ;; *) printf '0x0\n' ;; esac
}

# POSIX shell arithmetic takes 0x constants, and every address here needs more
# than 31 bits, so the shell has to be doing this in 64 bits. Checked once,
# below, rather than silently comparing wrapped negatives.
in_range() { [ $(( $1 >= $2 && $1 < $3 )) -eq 1 ]; }
bit_set() { [ $(( ($1) & ($2) )) -ne 0 ]; }

m7_is_up() { [ "$(rd $M7_STATUS)" = "$M7_MAGIC" ]; }
m7_owns_panel() { m7_is_up && bit_set "$(rd $M7_LCDIF_FLAGS)" 0x2; }

# Set once we, and not somebody else, paused the demo container.
WE_PAUSED=no
# What remoteproc0 was doing before this run; filled in at step 3.
RPROC_WAS=not-looked-at

# A failure after the pause must not leave the panel frozen on a stopped demo
# with no M7 behind it. Give the demo back -- but only when the M7 never came
# up AT ALL. A live M7 that has not flipped yet may still flip, and unpausing
# into that would put Linux's DRM client and the M7 on the same scan-out
# address, which is the arrangement integration.md measured and ruled out. A
# frozen panel with one writer is recoverable; two writers is the failure this
# whole split exists to prevent.
fail() {
	say "FAILED -- $*"
	if [ "$WE_PAUSED" = yes ] && ! m7_is_up; then
		if "$DOCKER" unpause "$DEMO" >/dev/null 2>&1; then
			say "gave the demo container back, so the panel keeps moving"
		else
			say "WARNING: could not unpause '$DEMO'; the panel is frozen"
		fi
	fi
	say "state: DISP_PARA=$(rd $LCDIF_DISP_PARA) scanout=$(rd $LCDIF_LOW0_4)" \
	    "magic=$(rd $M7_STATUS) lcdif_flags=$(rd $M7_LCDIF_FLAGS)" \
	    "rproc=$(cat "$RPROC/state" 2>/dev/null || echo none)" \
	    "rproc_was=$RPROC_WAS"
	exit 1
}

# --- what the ring held before we touched anything -----------------------
#
# The contents of the frame ring immediately after a SoC reset are the only
# record of what the A53 run did before it died -- and they are readable for
# exactly as long as nothing has restarted the M7, because the carveout is
# no-map DDR that survives the reset but not the next firmware.
#
# Without this there is no way to attribute a change. On 2026-09-22 the M7
# reported attached/alive/frame on a fresh boot at 03:10 and the ring read all
# zeros at 03:17, and nobody could say which of the two resets or which
# firmware had done it. a53-ring2's result channel depends on being able to.
#
# Appended, timestamped, capped at the last RING_KEEP dumps, and failure to
# write is never fatal: this is a diagnostic, and a full filesystem must not
# stop the panel coming up.
dump_ring() {
	{
		printf '%s %s: ring %s before starting the M7\n' \
		       "$(date -u '+%Y-%m-%dT%H:%M:%SZ')" "$1" "$M7_RING"
		"$MMIO_RD" "$M7_RING" "$RING_WORDS" 2>&1 || echo "  (unreadable)"
		printf '%s %s: a53 fault page %s\n' \
		       "$(date -u '+%Y-%m-%dT%H:%M:%SZ')" "$1" "$M7_A53_FAULT"
		"$MMIO_RD" "$M7_A53_FAULT" "$FAULT_WORDS" 2>&1 || echo "  (unreadable)"
	} >> "$RING_LOG" 2>/dev/null || return 0

	# Keep the last few. One dump is two header lines plus the words.
	tail -n $(( RING_KEEP * (RING_WORDS + FAULT_WORDS + 2) )) "$RING_LOG" \
		> "$RING_LOG.new" 2>/dev/null &&
		mv "$RING_LOG.new" "$RING_LOG" 2>/dev/null
	chmod 644 "$RING_LOG" 2>/dev/null || true
	say "ring and A53 fault page recorded in $RING_LOG"
}

# --- starting the M7, from either path -----------------------------------
# Used by the boot path after Linux has been waited for and the demo paused,
# and by --reload with neither of those done, because on that path the panel is
# already ours.
start_m7() {
	# Before anything else: what the previous run left in the ring. Both
	# paths come through here, so a boot and a --reload both record it.
	dump_ring "$1"

	# What remoteproc0 was doing before we touched it goes in the report.
	# There is only one M7 and one remoteproc node on this SoC, so anything
	# already running there belongs to somebody else's project, and we are
	# about to stop it. That is worth saying out loud rather than
	# discovering from a panel nobody can look at.
	#
	#   offline   nothing has been loaded: the ordinary case after a cold boot
	#   detached  U-Boot's bootaux prime is still in charge, also ordinary
	#   running   ANOTHER firmware is loaded, and this run takes the M7 from it
	#             -- or it is OUR firmware and this is a --reload
	RPROC_WAS=$(cat "$RPROC/state" 2>/dev/null || echo unknown)
	case "$RPROC_WAS" in
	running)
		if [ "$RELOAD" = yes ]; then
			say "remoteproc0 is running; replacing that firmware"
		else
			say "WARNING: remoteproc0 was already running a firmware; taking" \
			    "the M7 from it. If another project loaded that, it is now down."
		fi ;;
	offline|detached) ;;
	*) say "remoteproc0 state was '$RPROC_WAS'" ;;
	esac

	# `stop` first: U-Boot's bootaux prime leaves the M7 running the prime
	# firmware, which imx_rproc reports as `detached` rather than `offline`,
	# and a start from there fails. It is also what makes --reload a reload
	# rather than a no-op.
	echo stop > "$RPROC/state" 2>/dev/null || true
	printf '%s' "$FW_DIR" > "$FW_PATH_PARAM" || fail "could not set the firmware search path"
	printf '%s\n' "$FW_FILE" > "$RPROC/firmware" || fail "could not name the firmware"
	echo start > "$RPROC/state" || fail "remoteproc refused to start the M7"
	say "remoteproc: $(cat "$RPROC/state" 2>/dev/null || echo unknown)"

	# --- read back ----------------------------------------------------
	deadline=$(( $(date +%s) + WAIT_M7 ))
	until m7_is_up; do
		[ "$(date +%s)" -lt "$deadline" ] ||
			fail "the M7 did not come up: no SAF7 at $M7_STATUS after ${WAIT_M7}s"
		sleep "$POLL"
	done
	say "the M7 is running (SAF7 at $M7_STATUS, build $(rd $M7_BUILD_ID))"

	deadline=$(( $(date +%s) + WAIT_OWNED ))
	until m7_owns_panel; do
		[ "$(date +%s)" -lt "$deadline" ] ||
			fail "the M7 started but never flipped the panel (lcdif_flags=$(rd $M7_LCDIF_FLAGS) after ${WAIT_OWNED}s)"
		sleep "$POLL"
	done

	say "READY build=$(rd $M7_BUILD_ID) ring_addr=$(rd $M7_RING_ADDR)" \
	    "scanout=$(rd $LCDIF_LOW0_4) lcdif_flags=$(rd $M7_LCDIF_FLAGS)" \
	    "rproc_was=$RPROC_WAS"
}

say "start (check=$CHECK reload=$RELOAD), firmware $FW_DIR/$FW_FILE," \
    "demo container '$DEMO'"

[ "$(( 0x80000000 ))" = 2147483648 ] ||
	fail "this shell truncates 0x80000000; every address test below would be wrong"
[ -x "$MMIO_RD" ] || fail "no $MMIO_RD: the board is not provisioned (scripts/provision.sh)"

# --- already there? ------------------------------------------------------
# A re-run must not blank a panel the M7 is already driving, and must not
# reload firmware out from under a demo that is working.
if m7_owns_panel; then
	if [ "$RELOAD" = yes ]; then
		say "the M7 owns the panel (build $(rd $M7_BUILD_ID)) and --reload says" \
		    "replace it: not waiting for Linux, not touching '$DEMO'"
		start_m7 reload
		exit 0
	fi
	say "the M7 already owns the panel (lcdif_flags=$(rd $M7_LCDIF_FLAGS)); nothing to do"
	say "READY build=$(rd $M7_BUILD_ID) ring_addr=$(rd $M7_RING_ADDR)" \
	    "scanout=$(rd $LCDIF_LOW0_4)"
	exit 0
fi

# --- 1. wait for Linux to be scanning out --------------------------------
deadline=$(( $(date +%s) + WAIT_LINUX ))
while :; do
	disp=$(rd $LCDIF_DISP_PARA)
	fb=$(rd $LCDIF_LOW0_4)
	if bit_set "$disp" 0x80000000 && in_range "$fb" $DDR_LO $DDR_HI &&
	   ! in_range "$fb" $CARVEOUT_LO $CARVEOUT_HI; then
		say "Linux is scanning out: DISP_PARA=$disp scanout=$fb"
		break
	fi
	[ "$(date +%s)" -lt "$deadline" ] ||
		fail "Linux never started scanning out (DISP_PARA=$disp scanout=$fb after ${WAIT_LINUX}s)"
	sleep "$POLL"
done

if [ "$CHECK" = yes ]; then
	say "--check: would pause '$DEMO' and start $FW_FILE on the M7"
	say "state: rproc=$(cat "$RPROC/state" 2>/dev/null || echo none)" \
	    "containers=$("$DOCKER" ps --format '{{.Names}}:{{.State}}' 2>/dev/null | tr '\n' ' ')"
	exit 0
fi

# --- 2. pause the demo, never stop it ------------------------------------
state=$("$DOCKER" inspect -f '{{.State.Status}}' "$DEMO" 2>/dev/null || true)
case "$state" in
running)
	"$DOCKER" pause "$DEMO" >/dev/null || fail "could not pause '$DEMO'"
	WE_PAUSED=yes
	say "paused the demo container '$DEMO'" ;;
paused)  say "the demo container '$DEMO' is already paused" ;;
"")      say "WARNING: no container '$DEMO'; something else is scanning out, continuing" ;;
*)       say "WARNING: container '$DEMO' is '$state', not running; continuing" ;;
esac

start_m7 boot
