#!/usr/bin/env bash
# Builds the PPSSPP libretro core (PSP) for arm64-v8a with the Android NDK,
# copies it into app/src/main/jniLibs and packs the system files the core
# reads from <system>/PPSSPP (fonts, compat.ini, ...) into
# app/src/main/assets/ppsspp_system.zip. Kept apart from the other build
# scripts so CI caches this long build separately.
#
# Usage: ANDROID_NDK_HOME=/path/to/ndk ./cores/build-ppsspp.sh
set -euo pipefail

PPSSPP_REPO=https://github.com/hrydgard/ppsspp.git
PPSSPP_COMMIT=facf1f401c5fe1cf56c66463352c80ec1f2f7419  # v2.0.2

HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/.." && pwd)"
WORK="${WORK:-$HERE/build}"
OUT="$REPO/app/src/main/jniLibs/arm64-v8a"
ASSETS="$REPO/app/src/main/assets"
NDK="${ANDROID_NDK_HOME:?set ANDROID_NDK_HOME to the NDK directory}"
JOBS="${JOBS:-$(nproc)}"
DIR="$WORK/ppsspp"

mkdir -p "$WORK"
if [ ! -d "$DIR/.git" ]; then
    git init -q "$DIR"
    git -C "$DIR" remote add origin "$PPSSPP_REPO"
fi
if [ "$(git -C "$DIR" rev-parse HEAD 2>/dev/null || true)" != "$PPSSPP_COMMIT" ]; then
    git -C "$DIR" fetch -q --depth 1 origin "$PPSSPP_COMMIT"
    git -C "$DIR" checkout -q --force FETCH_HEAD
fi
# Everything the libretro build uses; test suites, other platforms' SDKs and the
# debugger UI are left out.
SKIP=" pspautotests frametests ios/MoltenVK SDL/macOS assets/debugger ext/discord-rpc ext/oboe "
for path in $(git -C "$DIR" config --file .gitmodules --get-regexp '\.path$' | awk '{print $2}'); do
    case "$SKIP" in *" $path "*) continue ;; esac
    git -C "$DIR" submodule update -q --init --recursive --depth 1 -- "$path"
done

# Fixes on top of the pinned commit (each says what it fixes):
#   korean-text: Hangul showed as missing-character marks. Games that draw a Korean
#     keyboard with the Japanese or Latin font they opened now get those characters from
#     kr0.pgf, and system dialog text the PPGe atlas lacks (the libretro build has no
#     system text drawer) is drawn with the PSP's own fonts: a real firmware's from
#     flash0: if there, else the ones in assets/flash0.
# (0.0.452, v2.0.2: vulkan-features is gone; PPSSPP now makes the libretro Vulkan device itself
# and leaves pEnabledFeatures NULL when it chains VkPhysicalDeviceFeatures2.)
for PATCH in "$HERE"/patches/ppsspp-*.patch; do
    if ! git -C "$DIR" apply --reverse --check "$PATCH" 2>/dev/null; then
        git -C "$DIR" apply "$PATCH"
    fi
done

echo "== building ppsspp"
"$NDK/ndk-build" -C "$DIR/libretro/jni" APP_ABI=arm64-v8a APP_PLATFORM=android-24 \
    "APP_CPPFLAGS=-frtti -fexceptions" "APP_CFLAGS=-DPNG_ARM_NEON_OPT=0" "APP_LDFLAGS=-Wl,-z,max-page-size=16384" -k -j"$JOBS" > "$WORK/ppsspp.log" 2>&1 || {
    grep -n "error:\|Error [0-9]" "$WORK/ppsspp.log" | head -n 60 || true
    tail -n 60 "$WORK/ppsspp.log"
    exit 1
}
mkdir -p "$OUT" "$ASSETS"
cp "$DIR/libretro/libs/arm64-v8a/libretro.so" "$OUT/libppsspp_libretro_android.so"
echo "   -> $OUT/libppsspp_libretro_android.so ($(du -h "$OUT/libppsspp_libretro_android.so" | cut -f1))"

rm -f "$ASSETS/ppsspp_system.zip"
(cd "$DIR/assets" && find flash0 shaders compat.ini knownfuncs.ini langregion.ini adhoc-servers.json infra-dns.json ppge_atlas.zim ppge_atlas.meta -type f | sort \
    | TZ=UTC zip -q -X -D "$ASSETS/ppsspp_system.zip" -@)
echo "   -> $ASSETS/ppsspp_system.zip ($(du -h "$ASSETS/ppsspp_system.zip" | cut -f1))"
