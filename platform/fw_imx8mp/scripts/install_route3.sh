#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Install route 3 on the board: the Cortex-M7 takes the panel at every boot,
# so the A53 can be kexec'd into Zephyr and publish frames into the shared
# ring. docs/step6-a53-producer.md is the write-up.
#
#   BOARD_PW=<sudo password> BOARD_HOST=torizon@<board> \
#       platform/fw_imx8mp/scripts/install_route3.sh [options] [build dir]
#
#   --check      read the board and say whether it is ready; change nothing
#   --provision  also install the device tree overlay and REBOOT the board
#                first, which is what growing the M7 carveout needs
#   --dry-run    print every command this would run; change nothing
#   --uninstall  take it all back out: remove the unit, stop the M7, give the
#                panel and the demo container back to Linux
#   --no-test    skip the local self-test of route3_boot.sh
#
# THIS IS THE ONE COMMAND THAT NEEDS PRIVILEGES. Everything after it -- build
# the A53 image, kexec it, time the result, read the M7's status block -- is
# something an agent session can do on its own. That split is the point: the
# board writes are gathered here, once, and the recurring test loop needs
# none of them.
#
# What it changes on the board:
#   /home/torizon/mcui/mcui_m7_route3.elf   the M7 firmware
#   /home/torizon/mcui/route3_boot.sh         what the unit runs
#   /etc/systemd/system/mcui-route3.service   the unit, enabled
# and it starts the unit once, so the board reaches route 3 without a reboot.
#
# It is idempotent: run it again after rebuilding the firmware and it copies
# the new ELF, RELOADS the M7 with it, and proves the M7 is running it.
#
# That last part is not belt and braces. Copying the ELF and restarting the
# unit is what this script used to do, and on 2026-09-22 it reported success
# while the M7 went on running the old firmware: route3_boot.sh takes an
# "already owns the panel" exit, which is right at boot and wrong after an
# install. So the ELF is hashed before and after the copy, a changed hash takes
# the --reload path, and the build_id the running firmware publishes is
# compared against the one written beside the ELF at build time. A file hash
# says what is on the disk; only build_id says what is executing.
set -e

MCUI_ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
HOST=${HOST:-${BOARD_HOST:?set BOARD_HOST=torizon@<board>}}

MODE=install
RUN_TEST=yes
PROVISION=no
BUILD=""
for arg in "$@"; do
	case "$arg" in
	--check)     MODE=check ;;
	--provision) PROVISION=yes ;;
	--dry-run)   MODE=dry ;;
	--uninstall) MODE=uninstall ;;
	--no-test)   RUN_TEST=no ;;
	--*)         echo "unknown option '$arg'" >&2; exit 2 ;;
	*)           BUILD=$arg ;;
	esac
done
BUILD=${BUILD:-$MCUI_ROOT/build/fw_imx8mp_route3}

REMOTE_DIR=/home/torizon/mcui
FW_NAME=mcui_m7_route3.elf
UNIT=mcui-route3.service
UNIT_SRC=$MCUI_ROOT/platform/fw_imx8mp/systemd/$UNIT
BOOT_SRC=$HERE/route3_boot.sh
DEMO=${DEMO:-sarta}

# The SoC has one M7 and one remoteproc node, so two units that both load
# firmware into it cannot coexist: whichever loses leaves the panel in a state
# nobody chose. senko-m7.service is the one that exists on this board today,
# from the user's other project, and the user has said it is not needed -- so
# the installer turns it off, by name, and leaves every one of its files alone.
# Anything ELSE that turns up is only reported, because disabling a unit this
# script has never heard of is not its decision to make.
CONTENDER=${CONTENDER:-senko-m7.service}

# struct m7_status (src/m7_mem.h) and the LCDIFv3 registers the uninstall path
# puts back. Word offsets, not guesses: lcdif_prev_fb is word 24.
M7_STATUS=0x81000000
# build_id is word 46 of struct m7_status (src/m7_mem.h); tests/app_frame pins
# the offsets that are written down by number like this.
M7_BUILD_ID=0x810000b8
M7_LCDIF_FLAGS=0x8100004c
M7_PREV_FB=0x81000060
M7_CTRL_TAKEOVER=0x81000820
LCDIF_DISP_PARA=0x32e80010
LCDIF_LOW0_4=0x32e8020c
LCDIF_HIGH0_4=0x32e80210
LCDIF_DESC5=0x32e80214
LCDIF_DESC5_LATCH=0xc9000000

say() { printf '### %s\n' "$*"; }
fatal() { printf '%s\n' "$*" >&2; exit 1; }

# --- the local half, which needs no board ---------------------------------

# A build without takeover-at-boot would come up and never touch the panel,
# and the only symptom would be an A53 run returning hold code 24 a few
# minutes later, with nothing to point at. Catch it here, where it is free.
check_build() {
	[ -f "$BUILD/zephyr/zephyr.elf" ] ||
		fatal "no $BUILD/zephyr/zephyr.elf -- build it first:
    platform/fw_imx8mp/scripts/build.sh $BUILD -DCONFIG_MCUI_M7_TAKEOVER_AT_BOOT=y"
	if [ -f "$BUILD/zephyr/.config" ]; then
		grep -q '^CONFIG_MCUI_M7_TAKEOVER_AT_BOOT=y$' "$BUILD/zephyr/.config" ||
			fatal "$BUILD was not built with CONFIG_MCUI_M7_TAKEOVER_AT_BOOT=y.
That image would start and never take the panel, and the A53 run would come
back with hold code 24. Rebuild:
    platform/fw_imx8mp/scripts/build.sh $BUILD -DCONFIG_MCUI_M7_TAKEOVER_AT_BOOT=y"
	else
		echo "warning: no $BUILD/zephyr/.config; cannot confirm takeover-at-boot" >&2
	fi
	say "firmware: $BUILD/zephyr/zephyr.elf, $(wc -c < "$BUILD/zephyr/zephyr.elf") bytes, takeover at boot"

	# Both cores compile include/cluster/frame_ring.h and m7_mem.h, and a
	# stale firmware against a fresh A53 image is the failure neither side
	# can diagnose for itself.
	#
	# CLUSTER_FRAME_RING_VERSION is now bumped when the layout grows (2 for
	# consumer_writes), so the ring at least refuses rather than
	# misreading -- but "refuses" arrives as a hold code minutes into a
	# board run, which is an expensive way to learn that a file was older
	# than another file. And m7_mem.h carries no version at all: the
	# addresses in it can move with nothing to catch it. So the dates stay
	# the first line of defence, and the version is the second.
	for src in "$MCUI_ROOT/include/cluster/frame_ring.h" \
		   "$MCUI_ROOT/platform/fw_imx8mp/src/m7_mem.h"; do
		[ -f "$src" ] || continue
		if [ "$src" -nt "$BUILD/zephyr/zephyr.elf" ]; then
			fatal "$(basename "$src") is newer than the firmware in $BUILD.
Both cores compile that header, so the pair has to be built together: at best
the ring refuses and you learn it from a hold code minutes into a board run,
and m7_mem.h has no version to refuse with at all.
Rebuild the M7 first:
    platform/fw_imx8mp/scripts/build.sh $BUILD -DCONFIG_MCUI_M7_TAKEOVER_AT_BOOT=y"
		fi
	done
	say "firmware is no older than the headers both cores share"
}

# route3_boot.sh cannot be tried on the board before it is installed, so it is
# tried here instead, against stubs. Installing a boot script that fails its
# own tests would cost a reboot to find out.
self_test() {
	[ "$RUN_TEST" = yes ] || return 0
	say "self-test: tests/route3_boot/run.sh"
	if "$MCUI_ROOT/tests/route3_boot/run.sh" > "$MCUI_ROOT/build/route3_boot_test.log" 2>&1; then
		tail -1 "$MCUI_ROOT/build/route3_boot_test.log"
	else
		tail -20 "$MCUI_ROOT/build/route3_boot_test.log" >&2
		fatal "route3_boot.sh does not pass its own tests; not installing it"
	fi
}

# --- the board half -------------------------------------------------------
. "$HERE/board_sh.sh"

# --dry-run prints the remote script instead of running it, so the whole thing
# can be read before any of it happens.
run_remote() {
	if [ "$MODE" = dry ]; then
		printf '\n--- would run on %s, as root ---%s\n' "$HOST" "$1"
	else
		board_sh "$1"
	fi
}

# The same, but it says which step it was and refuses to die quietly.
#
# This script runs under `set -e`, and a bare `run_remote ...` that fails takes
# the whole installer down with NO message at all -- no step named, no exit
# code, nothing after the last line that happened to print. That is exactly
# what it did on 2026-09-22: it copied three files and stopped, and the only
# way to tell was that the board had not changed. An installer whose failure
# mode is silence is worse than one that fails loudly at the wrong step.
step() {
	step_name=$1
	step_rc=0
	shift
	# `|| step_rc=$?`, not `if run_remote; then`: after a failed `if` with no
	# else the statement's own status is 0, so $? there is 0 and the message
	# says "exit 0" for every failure. Caught by testing the reporter
	# against a step that fails, which is worth doing to an error path
	# because nothing else ever exercises it.
	run_remote "$1" || step_rc=$?
	if [ "$step_rc" -eq 0 ]; then
		say "step '$step_name': ok"
		return 0
	fi
	fatal "step '$step_name' failed on $HOST (exit $step_rc).
The board is part-way through an install: the files are copied but this step
did not complete. Nothing here is destructive, so re-running is safe once the
cause is fixed. Its output is above."
}
copy() {
	if [ "$MODE" = dry ]; then
		printf 'would copy %s -> %s:%s\n' "$1" "$HOST" "$2"
	else
		scp -q -o BatchMode=yes "$1" "$HOST:$2"
		say "copied $(basename "$1") -> $2"
	fi
}

# A read that informs but must not decide.
#
# This script's exit status answers "did the install succeed". Without this it
# answered "did the last command return zero", which is a different question --
# and on 2026-09-22 a clean, verified install of 0x9b477d67 reported failure
# because a report that runs after everything has succeeded returned non-zero
# under `set -e`, with no message at all. A report that cannot be produced is
# worth a line; it is not worth failing an install that worked.
advisory() {
	"$@" || say "(that report failed; the install itself is unaffected)"
}

# Read-only, and the one thing an agent session can run for itself.
read_state() {
	board_sh '
echo "unit installed:   $([ -f /etc/systemd/system/'"$UNIT"' ] && echo yes || echo no)"
echo "unit enabled:     $(systemctl is-enabled '"$UNIT"' 2>&1)"
echo "unit state:       $(systemctl is-active '"$UNIT"' 2>&1)"
echo "firmware on disk: $(ls -l '"$REMOTE_DIR/$FW_NAME"' 2>/dev/null || echo none)"
echo "remoteproc:       $(cat /sys/class/remoteproc/remoteproc0/state 2>/dev/null || echo none)"
echo "demo container:   $(docker inspect -f "{{.State.Status}}" '"$DEMO"' 2>/dev/null || echo absent)"
echo "DISP_PARA:        $(sudo ./mmio_rd '"$LCDIF_DISP_PARA"' 1 | awk "{print \$2}")   bit31 = panel on"
echo "scan-out:         $(sudo ./mmio_rd '"$LCDIF_LOW0_4"' 1 | awk "{print \$2}")   0x81xxxxxx = the M7 is driving it"
echo "M7 magic:         $(sudo ./mmio_rd '"$M7_STATUS"' 1 | awk "{print \$2}")   0x37464153 = SAF7, the M7 is running"
echo "M7 lcdif_flags:   $(sudo ./mmio_rd '"$M7_LCDIF_FLAGS"' 1 | awk "{print \$2}")   bit1 = the M7 owns the panel"
echo "--- this boot'"'"'s log ---"
cat '"$REMOTE_DIR"'/route3_boot.log 2>/dev/null || echo "(none)"
'
}

# Any OTHER enabled unit that drives remoteproc0. A unit file rarely says
# "remoteproc" itself -- senko-m7.service does the writes from the script it
# names -- so the ExecStart script is searched too.
warn_contenders() {
	board_sh '
found=""
for u in $(systemctl list-unit-files --state=enabled --no-legend 2>/dev/null | awk "{print \$1}"); do
	case "$u" in '"$UNIT"'|'"$CONTENDER"') continue ;; esac
	frag=$(systemctl show -p FragmentPath --value "$u" 2>/dev/null)
	[ -n "$frag" ] && [ -f "$frag" ] || continue
	hit=no
	grep -qs remoteproc "$frag" && hit=yes
	# and the script it runs, which is where the writes usually live
	for x in $(awk -F= "/^ExecStart=/ {print \$2}" "$frag" 2>/dev/null); do
		case "$x" in /*) [ -f "$x" ] && grep -qs remoteproc "$x" && hit=yes ;; esac
	done
	[ "$hit" = yes ] && found="$found $u"
done
if [ -n "$found" ]; then
	echo "WARNING: these enabled units also drive remoteproc0:$found"
	echo "  They will contend with '"$UNIT"' for the one M7 on this SoC."
	for u in $found; do echo "  to turn one off:  sudo systemctl disable --now $u"; done
else
	echo "no other enabled unit drives remoteproc0"
fi
'
}

case "$MODE" in
check)
	say "board state, read-only"
	read_state
	say "remoteproc0 contention"
	warn_contenders
	exit 0
	;;
uninstall)
	say "removing route 3 from $HOST"
	# Ask the M7 for the address Linux was scanning before it adopted the
	# chain while the M7 is still alive to be asked; after the stop it is
	# gone, and the panel would be left pointing at a dead buffer.
	: "${BOARD_PW:?set BOARD_PW to the board sudo password}"
	PREV=$(printf '%s\n' "$BOARD_PW" | ssh -o BatchMode=yes "$HOST" \
		"sudo -S -p '' ./mmio_rd $M7_PREV_FB 1" 2>/dev/null | awk '{print $2}')
	say "the address Linux was scanning before the M7 took over: ${PREV:-unknown}"
	run_remote '
set -x
sudo systemctl disable --now '"$UNIT"' 2>&1 || true
sudo rm -f /etc/systemd/system/'"$UNIT"'
sudo systemctl daemon-reload
# Stop the M7 flipping before taking it down, so the LCDIF is not left
# latched to a buffer nobody owns any more.
sudo ./mmio_rd '"$M7_CTRL_TAKEOVER"' = 0 || true
sleep 1
sudo sh -c "echo stop > /sys/class/remoteproc/remoteproc0/state" 2>/dev/null || true
'
	case "$PREV" in
	0x0|0x00000000|"")
		echo "no address on record; leaving the LCDIF where it is" >&2 ;;
	0x*)
		run_remote '
set -x
sudo ./mmio_rd '"$LCDIF_LOW0_4"' = '"$PREV"'
sudo ./mmio_rd '"$LCDIF_HIGH0_4"' = 0
sudo ./mmio_rd '"$LCDIF_DESC5"' = '"$LCDIF_DESC5_LATCH"'
sleep 1
' ;;
	esac
	run_remote '
set -x
docker unpause '"$DEMO"' 2>&1 || docker start '"$DEMO"' 2>&1 || true
sleep 2
docker ps --format "{{.Names}} {{.Status}}"
rm -rf '"$REMOTE_DIR"'
'
	say "uninstalled. Linux has the panel and the demo container back."
	exit 0
	;;
esac

# --- install --------------------------------------------------------------
check_build
self_test
[ -f "$UNIT_SRC" ] || fatal "no $UNIT_SRC"
[ -f "$BOOT_SRC" ] || fatal "no $BOOT_SRC"

# Growing the M7 carveout is not something Linux can be asked to do at
# runtime: U-Boot applies the reservation from overlays.txt, and a no-map
# region cannot be resized once Linux is up. So it is an overlay change and a
# reboot, and both of them are privileged -- which would leave the user with
# four commands where the whole point of this script is that there is one.
# --provision does the lot and waits for the board to come back.
if [ "$PROVISION" = yes ]; then
	say "provisioning the device tree overlay (this reboots the board)"
	if [ "$MODE" = dry ]; then
		printf 'would run: %s/provision.sh %s\n' "$HERE" "$BUILD"
		printf 'would reboot %s and wait for it to come back\n' "$HOST"
	else
		"$HERE/provision.sh" "$BUILD"
		say "rebooting $HOST"
		# The reboot kills the connection, so a non-zero exit here is
		# the expected outcome, not a failure.
		board_sh 'sudo systemctl reboot' >/dev/null 2>&1 || true
		sleep 5
		say "waiting for the board"
		deadline=$(( $(date +%s) + 240 ))
		until ssh -o BatchMode=yes -o ConnectTimeout=5 "$HOST" \
			'systemctl is-system-running 2>/dev/null | grep -q "running\|degraded"' \
			>/dev/null 2>&1; do
			[ "$(date +%s)" -lt "$deadline" ] ||
				fatal "the board did not come back within 240 s of the reboot"
			sleep 5
		done
		say "the board is back: $(ssh -o BatchMode=yes "$HOST" 'uptime' 2>/dev/null)"
		# Say what it actually reserved, rather than what we asked for.
		say "M7 reservation now: $(board_sh '
sudo od -A n -t x1 -v /proc/device-tree/reserved-memory/m7@80000000/reg 2>/dev/null |
	tr -d " \n" | tail -c 16' 2>/dev/null) (size, big-endian; 0000000004000000 = 64 MiB)"
	fi
fi

# What is on the board before we touch it: the ELF's hash, so a copy that
# changes nothing can be told from one that does, and the build_id of whatever
# the M7 is running, so the reload can be proved to have taken.
FW_SHA_BEFORE=$(board_sh 'sha256sum '"$REMOTE_DIR/$FW_NAME"' 2>/dev/null | cut -d" " -f1' \
	2>/dev/null | tr -d '\r' | tail -1)
BUILD_ID_BEFORE=$(board_sh 'sudo ./mmio_rd '"$M7_BUILD_ID"' 1 2>/dev/null' 2>/dev/null |
	awk '/^0x/ {print $2}' | tail -1)
FW_SHA_LOCAL=$(sha256sum "$BUILD/zephyr/zephyr.elf" | cut -d' ' -f1)
BUILD_ID_WANT=$(cut -d' ' -f1 < "$BUILD/zephyr/mcui_build_id.txt" 2>/dev/null)
[ -n "$BUILD_ID_WANT" ] ||
	echo "warning: no $BUILD/zephyr/mcui_build_id.txt; cannot prove which firmware runs" >&2
say "firmware on the board: ${FW_SHA_BEFORE:-none}"
say "firmware to install:   $FW_SHA_LOCAL (build ${BUILD_ID_WANT:-unknown})"
say "the M7 is running build: ${BUILD_ID_BEFORE:-nothing}"

say "installing route 3 on $HOST"

# The staging copies land in the torizon user's own home, which needs no
# rights at all. Only putting the unit into /etc and talking to systemd does.
if [ "$MODE" = dry ]; then
	printf 'would run on %s: mkdir -p %s\n' "$HOST" "$REMOTE_DIR"
else
	ssh -o BatchMode=yes "$HOST" "mkdir -p $REMOTE_DIR"
fi
copy "$BUILD/zephyr/zephyr.elf" "$REMOTE_DIR/$FW_NAME"
copy "$BOOT_SRC" "$REMOTE_DIR/route3_boot.sh"
copy "$UNIT_SRC" "$REMOTE_DIR/$UNIT"

# The user has said senko-m7.service is not needed, and it is the one thing
# that would fight this unit for the M7. Turned off by name, idempotently; its
# files stay exactly where they are, so turning it back on is one command.
step 'disable the contender' '
# `|| true` on every one of these, and it is not decoration.
#
# board_sh runs this under `set -e`, and `systemctl is-enabled` EXITS NON-ZERO
# for a unit that is disabled, masked or absent -- which is the ordinary case
# here and the whole point of the check. A bare `was=$(systemctl is-enabled
# ...)` therefore takes the remote script down the moment the contender is
# already off, which is exactly what a second install always is. That is the
# step that killed the reinstalls on 2026-09-22, and it reported nothing
# because the installer had no step() then.
#
# An already-disabled or absent contender is success. There is nothing to do
# and doing nothing is the correct outcome.
if systemctl list-unit-files '"$CONTENDER"' >/dev/null 2>&1; then
	was=$(systemctl is-enabled '"$CONTENDER"' 2>&1) || true
	if [ "$was" = enabled ]; then
		echo "### disabling '"$CONTENDER"' (was: $was); its files are left in place"
		sudo systemctl disable --now '"$CONTENDER"' 2>&1 || true
	else
		echo "### '"$CONTENDER"' is already \"$was\"; nothing to do"
	fi
	now_enabled=$(systemctl is-enabled '"$CONTENDER"' 2>&1) || true
	now_active=$(systemctl is-active '"$CONTENDER"' 2>&1) || true
	echo "### '"$CONTENDER"' is now $now_enabled, $now_active"
else
	echo "### no '"$CONTENDER"' on this board"
fi
'

step 'install the unit' '
set -x
chmod 755 '"$REMOTE_DIR"'/route3_boot.sh
sudo cp '"$REMOTE_DIR/$UNIT"' /etc/systemd/system/'"$UNIT"'
sudo chmod 644 /etc/systemd/system/'"$UNIT"'
sudo systemctl daemon-reload
sudo systemctl enable '"$UNIT"'
# Restart, not start: a second run of this installer must pick up a firmware
# that has just been rebuilt, and a oneshot unit with RemainAfterExit stays
# "active", so a plain start would do nothing at all.
sudo systemctl restart '"$UNIT"' || true
systemctl is-active '"$UNIT"' || true
'

# A restart is still not a reload, and this is the step that must not be left
# to the unit.
#
# `systemctl restart` runs route3_boot.sh WITHOUT --reload, so on a board where
# the M7 already owns the panel it takes its early exit and the firmware just
# copied is never loaded. Worse, a oneshot unit's restart can succeed, report
# active, and have done nothing this script can see. So when the ELF changed,
# the reload is invoked directly, its exit status is checked, and the boot
# script's own log is printed whatever happens -- that log is the only account
# of what the four steps on the board did.
FW_SHA_AFTER=$(board_sh 'sha256sum '"$REMOTE_DIR/$FW_NAME"' 2>/dev/null | cut -d" " -f1' \
	2>/dev/null | tr -d '\r' | tail -1)
if [ "$FW_SHA_AFTER" != "$FW_SHA_LOCAL" ]; then
	fatal "the ELF on the board hashes to ${FW_SHA_AFTER:-nothing}, not $FW_SHA_LOCAL: the copy did not land"
fi
say "the ELF on the board hashes to what was sent"

if [ "$FW_SHA_BEFORE" = "$FW_SHA_AFTER" ] && [ -n "$FW_SHA_BEFORE" ]; then
	say "the firmware on the board is unchanged; not reloading the running M7"
else
	say "the firmware changed (${FW_SHA_BEFORE:-none} -> $FW_SHA_AFTER); reloading the M7"
	# No `|| true`: a reload that fails is the whole point of this script.
	step 'reload the M7' 'sudo '"$REMOTE_DIR"'/route3_boot.sh --reload'
fi

say "what route3_boot.sh recorded (its own log, whatever happened):"
board_sh 'cat '"$REMOTE_DIR"'/route3_boot.log 2>/dev/null || echo "(no log)"' || true

if [ "$MODE" = dry ]; then
	say "dry run: nothing was changed."
	exit 0
fi

say "what the unit did:"
advisory read_state

# And the question the hash cannot answer: is the M7 EXECUTING it?
if [ -n "$BUILD_ID_WANT" ]; then
	BUILD_ID_NOW=$(board_sh 'sudo ./mmio_rd '"$M7_BUILD_ID"' 1 2>/dev/null' 2>/dev/null |
		awk '/^0x/ {print $2}' | tail -1)
	if [ "$BUILD_ID_NOW" = "$BUILD_ID_WANT" ]; then
		say "the M7 is running build $BUILD_ID_NOW, which is the one just installed"
	else
		cat >&2 <<EOF

### The firmware was copied but the M7 is NOT running it.
Expected build $BUILD_ID_WANT (from $BUILD/zephyr/mcui_build_id.txt)
Running  build ${BUILD_ID_NOW:-nothing read}
The ELF on the board is correct -- it hashes to $FW_SHA_LOCAL -- so this is a
load that did not happen, not a bad copy. Try by hand:
    ssh $HOST 'sudo $REMOTE_DIR/route3_boot.sh --reload'
and read $REMOTE_DIR/route3_boot.log.
EOF
		exit 1
	fi
fi
say "remoteproc0 contention"
advisory warn_contenders

# The unit is allowed to fail above (|| true) so that the state read still
# happens and says why. But the installer must not then exit 0: a board that
# is not in route 3 would only be discovered by an A53 run three minutes
# later, reported as a number.
if ! board_sh 'systemctl is-active '"$UNIT"' >/dev/null'; then
	cat >&2 <<EOF

### NOT installed cleanly.
The files and the unit are in place, but the unit did not reach route 3. The
"this boot's log" above says which of its four steps stopped it. Fix that and
re-run this script; it is idempotent.
EOF
	exit 1
fi

cat <<EOF

### installed.
The board is in route 3 now, and it will be again after every reset -- which
matters, because the A53 demo run ends in a PSCI SYSTEM_RESET that takes the
whole SoC, the M7 included, down with it.

From here nothing needs rights on the board:

  <driver repo>/build/run_gc_slint_ring.sh     build the A53 image, kexec it,
                                               and time the coded hold
  platform/fw_imx8mp/scripts/install_route3.sh --check   read the state back
  platform/fw_imx8mp/scripts/status.sh                   read the M7's block

If the A53 run comes back saying the carveout is too small for three buffers,
this same script grows it, reboot and all:

  platform/fw_imx8mp/scripts/install_route3.sh --provision

To take it out again:

  platform/fw_imx8mp/scripts/install_route3.sh --uninstall
EOF

# Explicit, so the status is this script's verdict on the install rather than
# whatever the last command in it happened to return.
exit 0
