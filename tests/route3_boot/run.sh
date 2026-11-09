#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Run platform/fw_imx8mp/scripts/route3_boot.sh against stubs and check what
# it decides.
#
#   tests/route3_boot/run.sh
#
# Not a twister suite -- there is no testcase.yaml and `west twister -T tests`
# walks past it -- because the thing under test is a POSIX shell script that
# runs on the board, and twister runs C on native_sim.
#
# Why a stub harness at all: route3_boot.sh runs on the board, as root, at
# boot, and the sessions that write it may not put a file on the board, so
# there is no way to try it there before the user installs it. This is the
# substitute: a fake mmio_rd, a fake docker and a fake remoteproc directory,
# and one assertion per branch.
#
# The stubs model the board's behaviour, not just its interfaces. The fake
# mmio_rd answers the M7's status block only once "start" has been written to
# the fake remoteproc state, and reports the M7's own scan-out address once it
# owns the panel. That ordering is what the real script depends on, and it is
# the thing a signature-level fake would let through.
#
# Everything lands under build/, never /tmp.
set -u

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$HERE/../.." && pwd)
SCRIPT=${SCRIPT_UNDER_TEST:-$ROOT/platform/fw_imx8mp/scripts/route3_boot.sh}
WORK=$ROOT/build/test-route3-boot
SHELL_UNDER_TEST=${SHELL_UNDER_TEST:-/bin/sh}

pass=0
fail=0
# Names of what failed, kept so a run that goes wrong is diagnosable after the
# fact. The cases below drive the script against wall-clock deadlines
# (MCUI_WAIT_LINUX and friends are seconds), so a machine under load can
# push a scenario past its budget and fail a case that is not broken. When
# that happens the summary has to say WHICH, or the next person sees only
# "68 passed, 2 failed" scrolled off the top of a terminal.
failed_names=""
CASE=""


# --- the stubs -----------------------------------------------------------
# A scenario is a directory of plain files. mmio_rd reads them, the script's
# own writes land in them, and the assertions read them afterwards. Arguments
# of the form key=value overwrite the defaults.
make_scenario() {
	name=$1
	shift
	S=$WORK/$name
	rm -rf -- "$S"
	mkdir -p "$S/rproc" "$S/bin"

	# The defaults are a healthy board: scanning out, demo running, and an
	# M7 that comes up and takes the panel when it is started.
	echo 0x80000000 > "$S/reg_disp"     # DISP_PARA, bit 31 set
	echo 0x9c800000 > "$S/reg_scanout"  # in CMA, outside the M7's carveout
	echo 0 > "$S/disp_on_after"         # polls before DISP_PARA turns on
	echo yes > "$S/m7_comes_up"
	echo yes > "$S/m7_takes_panel"
	echo running > "$S/demo_state"
	echo offline > "$S/rproc/state"
	echo 0 > "$S/disp_reads"
	echo 0xbeef0001 > "$S/build_id_running"
	echo 0x374d5246 > "$S/ring_word"

	for kv in "$@"; do
		printf '%s\n' "${kv#*=}" > "$S/${kv%%=*}"
	done

	cat > "$S/bin/mmio_rd" <<'STUB'
#!/bin/sh
# Stub mmio_rd: prints "<addr>: <value>", the way the real one does.
S=$STUB_STATE
addr=$1
count=${2:-1}
val=0x00000000

# A multi-word read is the frame ring being dumped before the M7 starts. The
# real tool prints one line per word; the scenario decides what is in it, so a
# test can model the page a previous A53 run left behind.
if [ "$count" -gt 1 ]; then
	i=0
	while [ "$i" -lt "$count" ]; do
		printf '0x%x: %s\n' $(( addr + i * 4 )) \
			"$(cat "$S/ring_word" 2>/dev/null || echo 0x00000000)"
		i=$((i + 1))
	done
	exit 0
fi
case "$addr" in
0x32e80010)	# DISP_PARA -- off until the scenario says the demo is up
	n=$(cat "$S/disp_reads")
	n=$((n + 1))
	echo "$n" > "$S/disp_reads"
	if [ "$n" -gt "$(cat "$S/disp_on_after")" ]; then val=$(cat "$S/reg_disp"); fi ;;
0x32e8020c)	# the scan-out address; the M7's own once it owns the panel
	if [ "$(cat "$S/m7_owned" 2>/dev/null)" = yes ]; then
		val=0x81808000
	elif [ "$(cat "$S/disp_reads")" -gt "$(cat "$S/disp_on_after")" ]; then
		val=$(cat "$S/reg_scanout")
	fi ;;
0x81000000)	# the status block's magic: only after a remoteproc start
	if [ "$(cat "$S/rproc/state")" = start ] &&
	   [ "$(cat "$S/m7_comes_up")" = yes ]; then val=0x37464153; fi ;;
0x8100004c)	# lcdif_flags: RUNNING, and OWNED once it has flipped
	if [ "$(cat "$S/rproc/state")" = start ] &&
	   [ "$(cat "$S/m7_comes_up")" = yes ]; then
		val=0x00000005
		if [ "$(cat "$S/m7_takes_panel")" = yes ]; then
			val=0x00000007
			echo yes > "$S/m7_owned"
		fi
	fi ;;
0x81000074)	# ring_addr
	if [ "$(cat "$S/rproc/state")" = start ]; then val=0x81005000; fi ;;
0x810000b8)	# build_id: which firmware is actually EXECUTING, not which
		# file is on the disk. That distinction is the whole reason
		# the word exists.
	if [ "$(cat "$S/rproc/state")" = start ]; then
		val=$(cat "$S/build_id_running" 2>/dev/null || echo 0x00000000)
	fi ;;
esac
printf '%s: %s\n' "$addr" "$val"
STUB

	cat > "$S/bin/docker" <<'STUB'
#!/bin/sh
S=$STUB_STATE
case "$1 $2" in
"inspect -f")
	st=$(cat "$S/demo_state")
	[ "$st" = absent ] && exit 1
	printf '%s\n' "$st" ;;
"pause "*)
	[ "$(cat "$S/demo_state")" = running ] || exit 1
	echo paused > "$S/demo_state"
	echo "$2" >> "$S/paused_log" ;;
"unpause "*)
	[ "$(cat "$S/demo_state")" = paused ] || exit 1
	echo running > "$S/demo_state"
	echo "$2" >> "$S/unpaused_log" ;;
"stop "*|"kill "*|"rm "*)
	# The one thing this script must never do: it would run the DRM
	# disable path and take the display chain down, and the M7 has no
	# code to bring the chain back up from cold.
	echo "$1 $2" >> "$S/forbidden_log" ;;
"ps "*)
	printf '%s:%s\n' sarta "$(cat "$S/demo_state")" ;;
esac
STUB
	chmod +x "$S/bin/mmio_rd" "$S/bin/docker"
	printf '%s\n' "$S"
}

run_script() {
	S=$1
	shift
	STUB_STATE=$S \
	MCUI_MMIO_RD=$S/bin/mmio_rd \
	MCUI_DOCKER=$S/bin/docker \
	MCUI_RPROC=$S/rproc \
	MCUI_FW_PATH_PARAM=$S/fw_path \
	MCUI_FW_DIR=/home/torizon/mcui \
	MCUI_LOG=$S/route3.log \
	MCUI_RING_LOG=$S/ring_at_boot.txt \
	MCUI_WAIT_LINUX=6 \
	MCUI_WAIT_M7=4 \
	MCUI_WAIT_OWNED=4 \
	MCUI_POLL=1 \
		"$SHELL_UNDER_TEST" "$SCRIPT" "$@" > "$S/out" 2>&1
	echo $? > "$S/rc"
}

check() {
	if [ "$2" = "$3" ]; then
		pass=$((pass + 1))
		printf '  ok      %s\n' "$1"
	else
		fail=$((fail + 1))
		failed_names="$failed_names
  $CASE / $1: expected \"$3\", got \"$2\""
		printf '  FAILED  %s: expected "%s", got "%s"\n' "$1" "$3" "$2"
	fi
}

# Announce a case and remember its name for the summary.
case_is() {
	CASE=$1
	echo "$1"
}
says() { grep -qF "$2" "$1/out" && echo yes || echo no; }
exists() { [ -f "$1" ] && echo yes || echo no; }
get() { cat "$1" 2>/dev/null || echo "<missing>"; }

# --- the cases -----------------------------------------------------------
echo "route3_boot.sh, under $SHELL_UNDER_TEST"

case_is "1. the ordinary boot"
S=$(make_scenario ordinary)
run_script "$S"
check "exits 0"                 "$(get "$S/rc")" 0
check "reports READY"           "$(says "$S" READY)" yes
check "paused the demo"         "$(get "$S/demo_state")" paused
check "never stopped it"        "$(exists "$S/forbidden_log")" no
check "named our firmware"      "$(get "$S/rproc/firmware")" mcui_m7_route3.elf
check "set the firmware path"   "$(get "$S/fw_path")" /home/torizon/mcui
check "started the M7"          "$(get "$S/rproc/state")" start

case_is "2. Linux is not scanning out yet, then is"
S=$(make_scenario slow_demo disp_on_after=2)
run_script "$S"
check "waits, then succeeds"    "$(get "$S/rc")" 0
check "reports READY"           "$(says "$S" READY)" yes

case_is "3. Linux never scans out"
S=$(make_scenario no_display disp_on_after=999)
run_script "$S"
check "exits 1"                 "$(get "$S/rc")" 1
check "says why"                "$(says "$S" 'never started scanning out')" yes
check "did not touch the demo"  "$(get "$S/demo_state")" running
check "did not start the M7"    "$(get "$S/rproc/state")" offline

case_is "4. the demo container is already paused"
S=$(make_scenario already_paused demo_state=paused)
run_script "$S"
check "exits 0"                 "$(get "$S/rc")" 0
check "says it was already"     "$(says "$S" 'already paused')" yes
check "paused nothing twice"    "$(exists "$S/paused_log")" no

case_is "5. no demo container at all"
S=$(make_scenario no_container demo_state=absent)
run_script "$S"
check "warns but goes on"       "$(get "$S/rc")" 0
check "says so"                 "$(says "$S" 'no container')" yes
check "still started the M7"    "$(get "$S/rproc/state")" start

case_is "6. the M7 does not come up"
S=$(make_scenario m7_dead m7_comes_up=no)
run_script "$S"
check "exits 1"                 "$(get "$S/rc")" 1
check "says why"                "$(says "$S" 'did not come up')" yes
# The panel must not be left frozen on a demo we paused for an M7 that never
# arrived: nothing would be driving it until the next reset.
check "gave the demo back"      "$(get "$S/demo_state")" running
check "said so"                 "$(says "$S" 'gave the demo container back')" yes

case_is "6b. remoteproc refuses to start"
S=$(make_scenario rproc_readonly)
chmod 555 "$S/rproc"
run_script "$S"
chmod 755 "$S/rproc"
check "exits 1"                 "$(get "$S/rc")" 1
check "gave the demo back"      "$(get "$S/demo_state")" running

case_is "7. the M7 runs but never takes the panel"
S=$(make_scenario m7_no_panel m7_takes_panel=no)
run_script "$S"
check "exits 1"                 "$(get "$S/rc")" 1
check "says why"                "$(says "$S" 'never flipped the panel')" yes
# It is running and just has not flipped, so the demo stays paused: giving
# Linux back a panel the M7 may take at any moment is the worse failure.
check "kept the demo paused"    "$(get "$S/demo_state")" paused

case_is "8. a re-run once the M7 owns the panel changes nothing"
S=$(make_scenario rerun)
run_script "$S"
demo_before=$(get "$S/demo_state")
rm -f -- "$S/paused_log"
run_script "$S"
check "exits 0"                 "$(get "$S/rc")" 0
check "says nothing to do"      "$(says "$S" 'nothing to do')" yes
check "left the demo alone"     "$(get "$S/demo_state")" "$demo_before"
check "paused nothing again"    "$(exists "$S/paused_log")" no

case_is "8b. remoteproc0 was already running somebody else's firmware"
S=$(make_scenario rproc_busy)
echo running > "$S/rproc/state"
run_script "$S"
check "still reaches READY"     "$(says "$S" READY)" yes
# There is one M7 on this SoC. Taking it from another project is a thing to
# say out loud, not to discover from a panel nobody can look at.
check "warns it took the M7"    "$(says "$S" 'was already running a firmware')" yes
check "records it in the line"  "$(says "$S" 'rproc_was=running')" yes

case_is "8c. the ordinary case says so too, without warning"
S=$(make_scenario rproc_detached)
echo detached > "$S/rproc/state"
run_script "$S"
check "reaches READY"           "$(says "$S" READY)" yes
check "records the state"       "$(says "$S" 'rproc_was=detached')" yes
check "does not warn"           "$(says "$S" 'was already running a firmware')" no

case_is "9. --check reads and reports without changing anything"
S=$(make_scenario dry)
run_script "$S" --check
check "exits 0"                 "$(get "$S/rc")" 0
check "says what it would do"   "$(says "$S" 'would pause')" yes
check "left the demo running"   "$(get "$S/demo_state")" running
check "started nothing"         "$(get "$S/rproc/state")" offline

# --- the reinstall, which is the case that failed on a board -------------
# Copying a new ELF and restarting the service is not installing it: the
# "already owns the panel" exit above is right at boot and wrong here, and on
# 2026-09-22 it let an install report success while the M7 went on running the
# old firmware. --reload is the other case.
case_is "11. --reload replaces the firmware even though the M7 owns the panel"
S=$(make_scenario reload)
run_script "$S"                                  # get to the steady state
demo_before=$(get "$S/demo_state")
rm -f -- "$S/rproc/firmware" "$S/fw_path" "$S/paused_log" "$S/unpaused_log"
echo 0xbeef0002 > "$S/build_id_running"          # the new ELF, once started
run_script "$S" --reload
check "exits 0"                 "$(get "$S/rc")" 0
check "says it is replacing"    "$(says "$S" 'replace it')" yes
check "named the firmware"      "$(get "$S/rproc/firmware")" mcui_m7_route3.elf
check "set the firmware path"   "$(get "$S/fw_path")" /home/torizon/mcui
check "started the M7"          "$(get "$S/rproc/state")" start
check "reports READY"           "$(says "$S" READY)" yes
check "reports the new build"   "$(says "$S" 'build=0xbeef0002')" yes
# The panel is already ours on this path. Linux must not be waited for and the
# demo must not be handed back -- unpausing into a live M7 would put Linux's
# DRM client and the M7 on the same scan-out address.
check "did not wait for Linux"  "$(says "$S" 'Linux is scanning out')" no
check "left the demo paused"    "$(get "$S/demo_state")" "$demo_before"
check "paused nothing again"    "$(exists "$S/paused_log")" no
check "unpaused nothing"        "$(exists "$S/unpaused_log")" no

case_is "11b. without --reload the same board is left alone"
S=$(make_scenario reload_not_asked)
run_script "$S"
rm -f -- "$S/rproc/firmware" "$S/fw_path"
run_script "$S"
check "exits 0"                 "$(get "$S/rc")" 0
check "says nothing to do"      "$(says "$S" 'nothing to do')" yes
check "named no firmware"       "$(exists "$S/rproc/firmware")" no
check "reports the build"       "$(says "$S" 'build=0xbeef0001')" yes

case_is "11c. MCUI_RELOAD=1 does what --reload does, for the service file"
S=$(make_scenario reload_env)
run_script "$S"
rm -f -- "$S/rproc/firmware"
echo 0xbeef0003 > "$S/build_id_running"
MCUI_RELOAD=1 run_script "$S"
check "exits 0"                 "$(get "$S/rc")" 0
check "says it is replacing"    "$(says "$S" 'replace it')" yes
check "named the firmware"      "$(get "$S/rproc/firmware")" mcui_m7_route3.elf
check "reports the new build"   "$(says "$S" 'build=0xbeef0003')" yes

# --- the carveout bound --------------------------------------------------
# The A53's three buffers are at 0x8140_8000, 0x8200_8000 and 0x8240_8000, and
# the M7 composites into them and scans them out. Two of the three are above
# the 32 MiB the carveout used to be, so a stale bound here reads the panel's
# own address as "Linux is scanning" and starts the M7 a second time on top of
# itself.
case_is "12. an A53 buffer above the old 32 MiB is not Linux scanning out"
S=$(make_scenario carveout_high m7_comes_up=no)
echo 0x82008000 > "$S/reg_scanout"
run_script "$S"
check "exits 1"                    "$(get "$S/rc")" 1
check "never called it Linux"      "$(says "$S" 'Linux is scanning out')" no
check "says it waited"             "$(says "$S" 'never started scanning out')" yes
check "started nothing"            "$(get "$S/rproc/state")" offline
check "left the demo alone"        "$(get "$S/demo_state")" running

case_is "12b. a CMA address still is"
S=$(make_scenario carveout_cma)
run_script "$S"
check "exits 0"                    "$(get "$S/rc")" 0
check "called it Linux"            "$(says "$S" 'Linux is scanning out')" yes

# --- the contender block, which is install_route3.sh's, not this script's ---
# It is tested here because this is where a POSIX shell harness already
# exists, and because the thing it gets wrong is a shell rule rather than
# anything about route 3: `systemctl is-enabled` exits NON-ZERO for a unit
# that is disabled, masked or absent, and a bare `was=$(...)` under `set -e`
# then takes the whole remote script down. That is the ordinary case on every
# reinstall, and it is what killed them on 2026-09-22.
contender_block() {
	# the block as install_route3.sh sends it, with the unit name filled in
	# The installer builds the block by quote-splicing $CONTENDER into it, so
	# the extracted text still refers to $CONTENDER and the harness supplies
	# it -- rather than substituting a name in, which would test a string
	# this script invented instead of the one that is sent.
	sed -n "/^step 'disable the contender'/,/^'$/p" \
		"$ROOT/platform/fw_imx8mp/scripts/install_route3.sh" |
		sed -e "1s/.*/:/" -e "\$s/^'$//"
}

run_contender() {
	cat > "$WORK/contender.sh" <<INNER
set -e
CONTENDER=senko-m7.service
systemctl() {
	case "\$1" in
	list-unit-files) [ "\$PRESENT" = yes ] || return 1 ;;
	is-enabled)      printf '%s\\n' "\$ENABLED"; [ "\$ENABLED" = enabled ] || return 1 ;;
	is-active)       printf '%s\\n' inactive; return 3 ;;
	disable)         echo disabled > "$WORK/contender_disabled" ;;
	esac
}
sudo() { "\$@"; }
INNER
	contender_block >> "$WORK/contender.sh"
	rm -f "$WORK/contender_disabled"
	PRESENT=$1 ENABLED=$2 sh "$WORK/contender.sh" > "$WORK/contender.out" 2>&1
	echo $? > "$WORK/contender.rc"
}

case_is "13. the contender is already disabled: nothing to do, and that is success"
run_contender yes disabled || true
check "exits 0"                 "$(get "$WORK/contender.rc")" 0
check "says nothing to do"      "$(grep -qF 'nothing to do' "$WORK/contender.out" && echo yes || echo no)" yes
check "disabled nothing"        "$(exists "$WORK/contender_disabled")" no

case_is "13b. the contender is absent"
run_contender no disabled || true
check "exits 0"                 "$(get "$WORK/contender.rc")" 0
check "says there is none"      "$(grep -qF "no 'senko-m7.service'" "$WORK/contender.out" && echo yes || echo no)" yes

case_is "13c. the contender is enabled: it gets turned off"
run_contender yes enabled || true
check "exits 0"                 "$(get "$WORK/contender.rc")" 0
check "disabled it"             "$(get "$WORK/contender_disabled")" disabled

# --- the ring before the M7 touches it -----------------------------------
# The contents of the frame ring immediately after a SoC reset are the only
# record of what the A53 run did before it died, and they last exactly until
# something restarts the M7. On 2026-09-22 the M7 reported attached/alive/frame
# on a fresh boot and the ring read all zeros seven minutes later, and nobody
# could say which reset or which firmware had done it.
case_is "14. the ring is recorded before the M7 is started"
S=$(make_scenario ring_dump)
run_script "$S"
check "exits 0"                 "$(get "$S/rc")" 0
check "wrote a ring dump"       "$(exists "$S/ring_at_boot.txt")" yes
check "timestamped and tagged"  "$(grep -qE '^[0-9-]+T[0-9:]+Z boot: ring 0x81005000' "$S/ring_at_boot.txt" && echo yes || echo no)" yes
check "recorded 32 words"       "$(grep -c '^0x81005' "$S/ring_at_boot.txt")" 32
check "kept what was there"     "$(grep -qF '0x374d5246' "$S/ring_at_boot.txt" && echo yes || echo no)" yes
check "said so in the log"      "$(says "$S" 'ring and A53 fault page recorded')" yes
check "dumped the fault page"   "$(grep -c '^0x81006' "$S/ring_at_boot.txt")" 16
check "labelled it"             "$(grep -qE 'boot: a53 fault page 0x81006000' "$S/ring_at_boot.txt" && echo yes || echo no)" yes

case_is "14b. --reload records it too, and appends rather than replacing"
S=$(make_scenario ring_dump_reload)
run_script "$S"
run_script "$S" --reload
check "exits 0"                 "$(get "$S/rc")" 0
check "two dumps now"           "$(grep -c 'ring 0x81005000' "$S/ring_at_boot.txt")" 2
check "the second says reload"  "$(grep -qE 'reload: ring 0x81005000' "$S/ring_at_boot.txt" && echo yes || echo no)" yes

case_is "14c. it keeps only the last few, so a long-lived board does not fill up"
S=$(make_scenario ring_dump_cap)
run_script "$S"
i=0
while [ "$i" -lt 12 ]; do
	run_script "$S" --reload
	i=$((i + 1))
done
check "capped at eight dumps"   "$(grep -c 'ring 0x81005000' "$S/ring_at_boot.txt")" 8
check "and eight fault pages"   "$(grep -c 'a53 fault page' "$S/ring_at_boot.txt")" 8

# --- install_route3.sh's exit status ------------------------------------
# It answers "did the install succeed". It used to answer "did the last
# command return zero", and on 2026-09-22 a clean, verified install of
# 0x9b477d67 reported failure because a report that runs after everything has
# succeeded returned non-zero under set -e, with no message at all.
#
# Extracted from the installer rather than copied, like the contender block.
advisory_block() {
	sed -n "/^advisory() {/,/^}/p" \
		"$ROOT/platform/fw_imx8mp/scripts/install_route3.sh"
}

case_is "15. a report that fails does not fail the install"
cat > "$WORK/advisory.sh" <<'INNER'
set -e
say() { printf '### %s\n' "$*"; }
a_failing_report() { echo "half a report"; return 1; }
INNER
advisory_block >> "$WORK/advisory.sh"
cat >> "$WORK/advisory.sh" <<'INNER'
advisory a_failing_report
echo "### installed."
exit 0
INNER
sh "$WORK/advisory.sh" > "$WORK/advisory.out" 2>&1
echo $? > "$WORK/advisory.rc"
check "exits 0"                 "$(get "$WORK/advisory.rc")" 0
check "reached the end"         "$(grep -qF 'installed.' "$WORK/advisory.out" && echo yes || echo no)" yes
check "said the report failed"  "$(grep -qF 'that report failed' "$WORK/advisory.out" && echo yes || echo no)" yes
check "kept what it did print"  "$(grep -qF 'half a report' "$WORK/advisory.out" && echo yes || echo no)" yes

case_is "15b. and without the guard, the same report kills the script"
sed 's/^advisory a_failing_report$/a_failing_report/' "$WORK/advisory.sh" > "$WORK/advisory_bare.sh"
sh "$WORK/advisory_bare.sh" > "$WORK/bare.out" 2>&1
echo $? > "$WORK/bare.rc"
check "exits non-zero"          "$([ "$(get "$WORK/bare.rc")" != 0 ] && echo yes || echo no)" yes
check "never reached the end"   "$(grep -qF 'installed.' "$WORK/bare.out" && echo yes || echo no)" no

case_is "10. mmio_rd missing: the board is not provisioned"
S=$(make_scenario no_mmio)
rm -f -- "$S/bin/mmio_rd"
run_script "$S"
check "exits 1"                 "$(get "$S/rc")" 1
check "says why"                "$(says "$S" 'not provisioned')" yes

echo
if [ "$fail" -ne 0 ]; then
	echo "what failed:$failed_names"
	echo
fi
echo "$pass passed, $fail failed"
[ "$fail" -eq 0 ]
