#!/bin/sh
# Copyright 2026+ the openage authors. See copying.md for legal info.

set -eu

root=$(git rev-parse --show-toplevel)
cd "$root"

if [ "${1-}" = --install ]; then
	if git config --get core.hooksPath >/dev/null; then
		echo "Custom Git hooks path is configured. Add 'sh scripts/check_mouse_selection.sh' to its pre-commit and pre-push hooks." >&2
		exit 1
	fi
	hooks_dir=$(git rev-parse --path-format=absolute --git-path hooks)
	wrapper='#!/bin/sh
set -eu
root=$(git rev-parse --show-toplevel)
exec sh "$root/scripts/check_mouse_selection.sh" </dev/null'
	for hook in pre-commit pre-push; do
		path="$hooks_dir/$hook"
		if [ -e "$path" ] || [ -L "$path" ]; then
			if [ -L "$path" ] || [ ! -f "$path" ] || [ "$(cat "$path")" != "$wrapper" ]; then
				echo "Existing hook at $path. Add 'sh scripts/check_mouse_selection.sh' to it." >&2
				exit 1
			fi
		fi
	done
	mkdir -p "$hooks_dir"
	for hook in pre-commit pre-push; do
		path="$hooks_dir/$hook"
		if [ ! -f "$path" ]; then
			(set -C; printf '%s\n' "$wrapper" >"$path")
		fi
		chmod +x "$path"
	done
	echo "Installed mouse selection checks for pre-commit and pre-push."
	exit 0
fi

if [ "$#" -ne 0 ]; then
	echo "Usage: sh scripts/check_mouse_selection.sh [--install]" >&2
	exit 2
fi

if [ ! -f bin/CMakeCache.txt ]; then
	echo "Set up the openage build with ./configure before running the mouse selection check." >&2
	exit 1
fi

echo "Checking mouse selection regression..."
cmake --build bin
if [ -x bin/run.exe ]; then
	exec bin/run.exe test testing::mouse_selection_regression
fi
exec bin/run test testing::mouse_selection_regression
