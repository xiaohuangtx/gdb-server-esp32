#!/bin/sh
# Packs the skill for the release without its tests: dist/mcu-debug-skill.zip
# with a mcu-debug/ directory, to unpack into ~/.claude/skills or ~/.codex/skills
set -e
cd "$(dirname "$0")"

rm -rf build dist
mkdir -p build/mcu-debug dist
cp -R SKILL.md README.md references scripts build/mcu-debug/
find build/mcu-debug -name __pycache__ -type d -prune -exec rm -rf {} +
(cd build && zip -qr ../dist/mcu-debug-skill.zip mcu-debug)
echo "dist/mcu-debug-skill.zip"
