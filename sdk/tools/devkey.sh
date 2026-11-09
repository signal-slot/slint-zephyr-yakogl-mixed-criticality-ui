#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# The development signing key of this checkout: sdk/keys/dev_ed25519.pem and
# its public half dev_ed25519.pub, made here on first use and never committed
# (.gitignore). A board built from this checkout trusts this checkout's key
# only. Prints the private key's path.
#   sdk/tools/devkey.sh [keys dir]
set -euo pipefail
DIR=${1:-$(cd "$(dirname "$0")/../keys" && pwd)}
KEY=$DIR/dev_ed25519.pem PUB=$DIR/dev_ed25519.pub
if [ ! -e "$KEY" ]; then
	[ ! -e "$PUB" ] || { echo "devkey: $PUB without $KEY; remove it or put its key back" >&2; exit 1; }
	mkdir -p "$DIR"
	(umask 077 && python3 "$(dirname "$0")/pkgtool.py" keygen --out-key "$KEY" --out-pub "$PUB" >&2)
	echo "devkey: made a development key for this checkout: $KEY" >&2
fi
echo "$KEY"
