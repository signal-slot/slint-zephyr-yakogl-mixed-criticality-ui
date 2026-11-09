#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Run a shell script on the board with root rights; sourced by the other
# scripts here.
#
#   . "$(dirname "$0")/board_sh.sh"
#   board_sh 'sudo fw_printenv tdxargs'
#
# The script text goes in ssh's command argument and the sudo password goes on
# its standard input, so the password never appears in this repository, in the
# board's process list, or in a shell history. The remote side reads it once
# into $P and gets a `sudo` wrapper that feeds it to the real sudo on every
# call. Torizon's sudo does not keep a usable credential cache here -- `sudo -v`
# followed by `sudo -n` was measured failing on the third call -- so every call
# has to carry the password itself.
#
# RULE: never pipe data into that wrapper. It gives sudo its own standard
# input, so `printf ... | sudo tee file` has its data eaten as the password and
# writes an empty file. Write to /tmp as the ordinary user and `sudo cp` it, or
# use `sudo sh -c "... > file"`.
#
# This board is shared with sessions that kexec it, so it disappears for
# minutes at a time without warning, and it may go away in the middle of a
# call. Without the timeouts below ssh waits essentially for ever on both: a
# read-only status check was measured hanging past 90 s because the board went
# down between the connect and the reply. 10 s to connect, and three missed
# 5 s keepalives to notice a board that vanished mid-session, so every script
# here fails in well under a minute instead of blocking the caller.
#
# Environment: BOARD_HOST (ssh destination, torizon@<board>; HOST overrides
# it) and BOARD_PW.

HOST=${HOST:-${BOARD_HOST:?set BOARD_HOST=torizon@<board>}}

board_sh() {
	: "${BOARD_PW:?set BOARD_PW to the board sudo password}"
	printf '%s\n' "$BOARD_PW" | ssh -o BatchMode=yes \
		-o ConnectTimeout="${BOARD_CONNECT_TIMEOUT:-10}" \
		-o ServerAliveInterval=5 -o ServerAliveCountMax=3 "$HOST" "
set -e
read -r P
sudo() { printf '%s\n' \"\$P\" | command sudo -S -p '' \"\$@\"; }
$*
"
}
