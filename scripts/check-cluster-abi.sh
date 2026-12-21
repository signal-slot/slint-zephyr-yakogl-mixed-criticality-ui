#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# The protocol headers of include/cluster/ are defined here; yakogl's samples
# carry a copy (driver/samples/zephyr/cluster/include/cluster/) for its
# loader and its route-3 board code. This compares the two with the comments
# removed, so the copy cannot fall behind unnoticed.
#
#   scripts/check-cluster-abi.sh [<yakogl checkout>]     (default: $YAKOGL_DIR)
#
# ui_layout.h is not compared: yakogl's example lays out its own medical
# monitor. spl_stamps.h exists only here.
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
yk=${1:-${YAKOGL_DIR:?give the yakogl checkout, or set YAKOGL_DIR}}
theirs=$yk/driver/samples/zephyr/cluster/include/cluster
code() { ${CC:-cc} -w -fpreprocessed -dD -E -P "$1" | grep -v '^[[:space:]]*$'; }
rc=0
for h in abi.h ipc.h frame_ring.h a53_power.h boot_timeline.h; do
	code "$root/include/cluster/$h" > "${TMPDIR:-/tmp}/abi.$$.ours"
	code "$theirs/$h" > "${TMPDIR:-/tmp}/abi.$$.theirs"
	if ! diff -u "${TMPDIR:-/tmp}/abi.$$.theirs" "${TMPDIR:-/tmp}/abi.$$.ours" > "${TMPDIR:-/tmp}/abi.$$.diff"; then
		echo "$h: yakogl's copy differs from include/cluster/$h (- yakogl, + here):" >&2
		sed 1,2d "${TMPDIR:-/tmp}/abi.$$.diff" >&2
		rc=1
	fi
done
rm -f "${TMPDIR:-/tmp}/abi.$$.ours" "${TMPDIR:-/tmp}/abi.$$.theirs" "${TMPDIR:-/tmp}/abi.$$.diff"
[ $rc -eq 0 ] && echo "include/cluster: yakogl's copy of the five protocol headers matches"
exit $rc
