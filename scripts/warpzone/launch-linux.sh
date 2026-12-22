#!/bin/sh
# Warpzone launcher entry: start OpenTTD from its own folder (bundled libs in lib/).
cd "$(dirname "$0")" || exit 1
exec ./openttd "$@"
