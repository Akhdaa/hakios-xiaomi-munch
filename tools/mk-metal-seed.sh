#!/bin/bash
# Copyright © 2026 Darwin on redwood contributors
# SPDX-License-Identifier: MIT
set -euo pipefail

if [ "$#" != 2 ] || [ -e "$2" ]; then
	echo "Usage: $0 ROOTFS NEW_SEED_DIR" >&2
	exit 2
fi

ROOT=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
frameworks=$1/System/Library/Frameworks
scene=$frameworks/SceneKit.framework/default.metallib
test -s "$scene"
libs=("$scene")
for lib in "$frameworks"/{SpriteKit,CoreImage,MetalPerformanceShaders}.framework/default.metallib \
	"$frameworks"/CoreImage.framework/{CoreImage,ci_stdlib}.metallib \
	"$frameworks"/MetalPerformanceShaders.framework/Frameworks/*.framework/default.metallib; do
	[ ! -f "$lib" ] || libs+=("$lib")
done

# AIR_METAL_SEED_TOOL: a translator already built (a kit's prebuilt/tools/air_metal_seed), else built here
if [ -n "${AIR_METAL_SEED_TOOL:-}" ]; then
	tool=$AIR_METAL_SEED_TOOL
else
	bash "$ROOT/tools/mk-mesa-metal.sh" --seed-tool
	tool=$ROOT/xnu-deps/build/mesa-metal/build-seed/src/freedreno/ir3/air_metal_seed
fi
mkdir -p "$(dirname "$2")"
work=$(mktemp -d "${2}.tmp.XXXXXX")
trap 'rm -rf "$work"' EXIT
mkdir "$work/seed" "$work/app"

env -u IR3_SHADER_DEBUG -u FD_DEV_FEATURES "$tool" --write "$work/seed" "${libs[@]}"
env -u IR3_SHADER_DEBUG -u FD_DEV_FEATURES -u MESA_SHADER_CACHE_DISABLE -u HAKIOS_AIR_DISK \
	MESA_SHADER_CACHE_DIR="$work/app" "$tool" --verify "$work/seed" "${libs[@]}"
if find "$work/app" -type f -print -quit | read -r; then
	echo "mk-metal-seed.sh: verification wrote to the empty app cache" >&2
	exit 1
fi
mv "$work/seed" "$2"
echo "mk-metal-seed.sh: $(find "$2" -type f | wc -l) entries, $(du -sb "$2" | cut -f1) bytes in $2"
