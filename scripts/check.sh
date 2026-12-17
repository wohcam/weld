#!/bin/bash
# Builds and tests, before a commit, the Linux presets that catch most problems: GCC, and Clang with clang-tidy. Run it
# in the dev container, or anywhere with the tools of BUILDING.md. Pass preset names to run others.
set -e
cd "$(dirname "$0")/.."
presets=("$@")
[ ${#presets[@]} -gt 0 ] || presets=(gcc-debug clang-debug)
for preset in "${presets[@]}"; do
	if ! cmake --workflow --preset "$preset"; then
		echo "$preset failed; reproduce with: cmake --workflow --preset $preset" >&2
		exit 1
	fi
done
