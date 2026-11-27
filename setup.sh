#!/usr/bin/env bash
# FoxSearch setup - safe to run more than once
set -euo pipefail
cd "$(dirname "$0")"

echo "Setting up FoxSearch project structure..."
mkdir -p source cia_assets romfs

# Legacy layout: move loose files next to this script into place (if any)
for f in main.c browser.c browser.h js_engine.c js_engine.h \
         net.c net.h bookmarks.c bookmarks.h html.c html.h js.h url.c url.h; do
    if [ -f "$f" ]; then mv "$f" source/ && echo "  moved $f -> source/"; fi
done
for f in build_cia.sh gen_assets.py gen_binaries.py FoxSearch.rsf; do
    if [ -f "$f" ]; then mv "$f" cia_assets/ && echo "  moved $f -> cia_assets/"; fi
done

echo ""
if [ -f source/quickjs/quickjs.c ]; then
    echo "QuickJS already present - skipping clone."
else
    echo "Cloning QuickJS (required for JS engine)..."
    rm -rf source/quickjs
    git clone --depth 1 https://github.com/bellard/quickjs.git source/quickjs
fi

echo ""
if [ -f cia_assets/gen_assets.py ]; then
    echo "Generating icon and banner..."
    python3 cia_assets/gen_assets.py
else
    echo "cia_assets/gen_assets.py not found - skipping icon/banner (only needed for 'make cia')."
fi

echo ""
echo "Done! Run: make        (builds FoxSearch.3dsx)"
echo "      or:  make cia    (needs cia_assets/)"
