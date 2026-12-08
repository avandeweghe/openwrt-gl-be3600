#!/bin/sh
# Apply the fork's patches to the pinned feeds. Run after
# ./scripts/feeds update -a and before ./scripts/feeds install -a.
# Patches live in feeds-patches/<feed>/*.patch; each is applied once
# (skipped when it is already in place), so re-running is safe.
set -e
top=$(cd "$(dirname "$0")/../.." && pwd)
for dir in "$top"/feeds-patches/*/; do
	feed=$(basename "$dir")
	[ -d "$top/feeds/$feed" ] || { echo "feed $feed not checked out" >&2; exit 1; }
	for p in "$dir"*.patch; do
		[ -f "$p" ] || continue
		if git -C "$top/feeds/$feed" apply --reverse --check "$p" 2>/dev/null; then
			echo "already applied: $feed/$(basename "$p")"
		else
			git -C "$top/feeds/$feed" apply "$p"
			echo "applied: $feed/$(basename "$p")"
		fi
	done
done
