#!/bin/bash
# Download the bundled AIs (and the libraries they need) from OpenTTD's content
# service (BaNaNaS) into packaging/warpzone/ai-bundle, with a headless OpenTTD's console.
# All GPL v2: SimpleAI, AdmiralAI, LuDiAI AfterFix, WrightAI. Needs a built
# build/linux/openttd and .deps/basesets/opengfx-7.1.tar (scripts/warpzone/build-release.sh linux).
set -e
P=$(cd "$(dirname "$0")/../.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
mkdir -p "$T/data/openttd/baseset" && cp "$P"/.deps/basesets/opengfx-*.tar "$T/data/openttd/baseset/"
mkfifo "$T/in"
(HOME=$T XDG_DATA_HOME=$T/data XDG_CONFIG_HOME=$T/cfg timeout 200 "$P/build/linux/openttd" -D -x < "$T/in" > "$T/out.txt" 2>&1 &)
exec 3>"$T/in"
sleep 10; echo "content update" >&3; sleep 20; echo "content state" >&3; sleep 5
for name in SimpleAI AdmiralAI "LuDiAI AfterFix" WrightAI; do
  id=$(grep ", AI, .*, $name, " "$T/out.txt" | head -1 | cut -d, -f1)
  [ -n "$id" ] && echo "content select $id" >&3
done
sleep 2; echo "content download" >&3; sleep 30; echo quit >&3; exec 3>&-; sleep 2
mkdir -p "$P/packaging/warpzone/ai-bundle/library"
cp "$T"/data/openttd/content_download/ai/*.tar "$P/packaging/warpzone/ai-bundle/"
cp "$T"/data/openttd/content_download/ai/library/*.tar "$P/packaging/warpzone/ai-bundle/library/"
ls -R "$P/packaging/warpzone/ai-bundle"
