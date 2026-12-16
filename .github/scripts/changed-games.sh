#!/usr/bin/env bash
# Reads changed paths on stdin and prints which games' archives they affect.
# A path listed for neither game counts for both, so a new path can't silently skip an upload.
set -euo pipefail

skyrim=false
fallout4=false

while IFS= read -r path; do
	case "$path" in
		src/platform/skyrim/* | xmake.lua | xmake/* | xmake-pkgs/* | xmake-requires.lock | \
			lib/commonlibsse-ng | default_recordings/*)
			skyrim=true
			;;
		src/platform/fallout4/* | CMakeLists.txt | CMakePresets.json | vcpkg.json | \
			cmake/cpp-mcp.cmake | extern/*)
			fallout4=true
			;;
		# Not in either archive.
		"" | docs/* | tests/* | tools/* | clients/* | .github/* | *.md) ;;
		*)
			skyrim=true
			fallout4=true
			;;
	esac
done

echo "skyrim=$skyrim"
echo "fallout4=$fallout4"
