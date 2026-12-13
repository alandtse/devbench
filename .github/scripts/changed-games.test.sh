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

# changed-since-upload.sh, on a throwaway repository
since="$(cd "$(dirname "$0")" && pwd)/changed-since-upload.sh"
repo=$(mktemp -d)
trap 'rm -rf "$repo"' EXIT
cd "$repo"
git init -q
git config user.name test
git config user.email test@example.invalid
change() {
	local subject="$1" path
	shift
	for path in "$@"; do
		mkdir -p "$(dirname "$path")"
		echo "$subject" >>"$path"
	done
	git add -A
	git commit -qm "$subject"
}
release() {
	change "chore(release): $1 [skip ci]" xmake.lua CMakeLists.txt
	git tag "v$1"
}
uploaded() { git tag "nexus-$1-v$2" "v$2"; }
expect() {
	local want="$1" got
	got=$(bash "$since" "$2" | tr '\n' ' ')
	if [ "$got" != "$want " ]; then
		echo "FAIL: since upload at $2 -> $got(want $want)"
		failed=1
	fi
}

change "feat: first" src/core/a.cpp
release 1.0.0
expect "skyrim=true fallout4=true" v1.0.0
uploaded skyrim 1.0.0
uploaded fallout4 1.0.0

# Fallout's upload of 1.1.0 fails, so 1.2.0 still counts its change
change "fix: fallout" src/platform/fallout4/a.cpp
release 1.1.0
expect "skyrim=false fallout4=true" v1.1.0
change "fix: skyrim" src/platform/skyrim/a.cpp
release 1.2.0
expect "skyrim=true fallout4=true" v1.2.0
uploaded skyrim 1.2.0
uploaded fallout4 1.2.0

# the bump commits of skipped releases count for no game
change "fix: skyrim again" src/platform/skyrim/a.cpp
release 1.3.0
uploaded skyrim 1.3.0
change "fix: skyrim more" src/platform/skyrim/a.cpp
release 1.4.0
expect "skyrim=true fallout4=false" v1.4.0

# a merge commit counts what it brought to the branch
git checkout -qb side
change "feat: side" src/platform/fallout4/b.cpp
git checkout -q -
git merge -q --no-ff side -m "merge: side"
release 1.5.0
expect "skyrim=true fallout4=true" v1.5.0

[ "$failed" = 0 ] && echo "changed-games: all cases passed"
exit "$failed"
