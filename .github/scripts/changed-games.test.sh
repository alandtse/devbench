#!/usr/bin/env bash
set -euo pipefail

script="$(dirname "$0")/changed-games.sh"
failed=0

check() {
	local want="$1" got
	shift
	got=$(printf '%s\n' "$@" | bash "$script" | tr '\n' ' ')
	if [ "$got" != "$want " ]; then
		echo "FAIL: $* -> $got(want $want)"
		failed=1
	fi
}

check "skyrim=true fallout4=false" src/platform/skyrim/Tools.cpp
check "skyrim=true fallout4=false" lib/commonlibsse-ng default_recordings/index.json
check "skyrim=false fallout4=true" src/platform/fallout4/main.cpp extern/FO4-CommonLib
check "skyrim=false fallout4=true" vcpkg.json CMakeLists.txt
check "skyrim=true fallout4=true" src/platform/skyrim/Tools.cpp src/platform/fallout4/main.cpp
check "skyrim=true fallout4=true" src/core/Config.cpp
check "skyrim=true fallout4=true" bridge/src/index.ts
check "skyrim=true fallout4=true" something/new.txt
check "skyrim=false fallout4=false" README.md docs/FALLOUT4.md tests/Format_test.cpp clients/python/pyproject.toml

[ "$failed" = 0 ] && echo "changed-games: all cases passed"
exit "$failed"
