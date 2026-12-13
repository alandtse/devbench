#!/usr/bin/env bash
# Prints which games changed between each one's last Nexus upload and the release tag given.
# A successful upload leaves the tag nexus-<game>-vX.Y.Z (nexus-upload.yaml), so a release
# that failed to upload stays counted. A game with no such tag counts as changed.
set -euo pipefail

tag="$1"
script="$(dirname "$0")/changed-games.sh"

for game in skyrim fallout4; do
	if ! since=$(git describe --tags --match "nexus-$game-v*" --abbrev=0 "$tag" 2>/dev/null); then
		echo "$game=true"
		continue
	fi
	# Release commits are left out: the version bump edits both games' build files.
	paths=$(git log --first-parent --diff-merges=first-parent --no-renames --name-only --format= \
		--invert-grep --grep='^chore(release):' "$since..$tag")
	printf '%s\n' "$paths" | bash "$script" | grep "^$game="
done
