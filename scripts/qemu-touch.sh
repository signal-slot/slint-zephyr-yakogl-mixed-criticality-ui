#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Inject a tap at panel coordinates into a QEMU started with run-qemu.sh --headless-gui.
#   scripts/qemu-touch.sh <x 0..1023> <y 0..599> [qmp host:port]
set -euo pipefail
X=${1:?x}; Y=${2:?y}; QMP=${3:-127.0.0.1:4457}
AX=$(( X * 32767 / 1023 )); AY=$(( Y * 32767 / 599 ))
printf '{"execute":"qmp_capabilities"}\n{"execute":"input-send-event","arguments":{"events":[{"type":"abs","data":{"axis":"x","value":%d}},{"type":"abs","data":{"axis":"y","value":%d}},{"type":"btn","data":{"down":true,"button":"left"}}]}}\n{"execute":"input-send-event","arguments":{"events":[{"type":"btn","data":{"down":false,"button":"left"}}]}}\n' "$AX" "$AY" \
  | timeout 4 bash -c "exec 3<>/dev/tcp/${QMP/:/\/}; cat >&3; sleep 1" >/dev/null
echo "tap $X,$Y"
