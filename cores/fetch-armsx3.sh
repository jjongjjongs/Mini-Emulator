#!/usr/bin/env bash
# Fetches the PS3 engine from an ARMSX3 release (RPCS3 for Android, GPL-2.0,
# https://github.com/ARMSX2/ARMSX3) instead of building it: the build compiles
# LLVM from source and takes longer than a CI job may run. The release APK is
# pinned by tag and checksum; from it come
#   libarmsx3-core.so  the engine (dlopen()ed by the glue below)
#   libarmsx3-jni.so   its JNI glue, bound to com.armsx3.core.ARMSX3 (app/src/main/java/com/armsx3/core)
#   assets/Icons       pictures the engine's save-data list and dialogs draw with
# The source for this exact build is tag 1.10.4.
# (0.0.456: from 1.9.8 to 1.10.4; the glue's and the core's functions, the Java callbacks, NEEDED
# and assets/Icons are the same. What 1.10.4 does for single games in its own app's Kotlin code and
# canary_patches.yml (Skyrim's crash, freeze and red menu, Gran Turismo 5's SPU setting, Uncharted's
# and Sonic Unleashed's patches on by default) is not in these two libraries and is not taken.)
# (0.0.451: from 1.9.2 to 1.9.8; two functions more in the glue and the core, gameMusicEnded and
# padReadCount, which this app doesn't call. The core also looks for com.armsx2.GameMusic, the
# player for a game's custom soundtracks (cellMusic); without that class it keeps the silent
# handler it had before. NEEDED is the same. The release's new assets/drivers/turnip-*.zip is
# its own app's default driver and is not taken.)
# (0.0.447: from 1.8.2 to 1.9.2; the release's a11 APK is now built for SDK 29 (…-sdk29.apk).
# The glue's and the core's functions, the Java callbacks and NEEDED are the same as 1.8.2's.)
# (0.0.442: from 1.7.6 to 1.8.2; five functions more in the glue and the core, takeDriverHint and
# four for voice chat (voiceChatMembers, voiceChatMicMuted, voiceChatSetMemberMuted,
# voiceChatToggleMic), which this app doesn't call; the Java callbacks and NEEDED are the same.
# The release's new assets/arcade and assets/deepspace belong to its own app's arcade mode and
# XMB visualizer and are not taken.)
# (0.0.438: from 1.7.4 to 1.7.6; one function more, setVerticalStretch, in the glue and the
# core; the rest and the Java callbacks are the same.)
# (0.0.435: from 1.7.2 to 1.7.4; one function more again, getPresentedFrames, in the glue and
# the core; the rest and the Java callbacks are the same.)
# (0.0.433: from 1.7.1 to 1.7.2; the JNI glue adds one function, zeroFgUnavailable, and the
# core one _armsx3_* function to go with it; the other 151 and the Java callbacks are the same.)
# (0.0.430: from 1.6.7 to 1.7.1; libarmsx3-jni.so is byte for byte the same and the core's
# _armsx3_* functions are the same 148, so the Java side stays as it is.)
# (0.0.391: from 1.3.2 to 1.6.7; the JNI class moved from net.rpcsx.RPCSX to com.armsx3.core.ARMSX3.)
#
# Usage: GH_TOKEN=... ./cores/fetch-armsx3.sh
set -euo pipefail

TAG=1.10.4
APK=ARMSX3-1.10.4-a11-armv8.2-sdk29.apk
SHA256=aa8abf25521dca95a9395bfc88f821094b70e1dde469148100e03fc00db13a33

HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/.." && pwd)"
WORK="${WORK:-$HERE/build}/armsx3"
LIBS="$REPO/app/src/main/jniLibs/arm64-v8a"
ASSETS="$REPO/app/src/main/assets/ps3"

mkdir -p "$WORK" "$LIBS"
if [ ! -f "$WORK/$APK" ] || ! echo "$SHA256  $WORK/$APK" | sha256sum -c --quiet; then
    rm -f "$WORK/$APK"
    curl -fsSL -o "$WORK/$APK" "https://github.com/ARMSX2/ARMSX3/releases/download/$TAG/$APK" \
        || gh release download "$TAG" -R ARMSX2/ARMSX3 -p "$APK" -D "$WORK"
fi
echo "$SHA256  $WORK/$APK" | sha256sum -c

rm -rf "$WORK/x"
unzip -q "$WORK/$APK" 'lib/arm64-v8a/libarmsx3-core.so' 'lib/arm64-v8a/libarmsx3-jni.so' -d "$WORK/x"
cp "$WORK/x/lib/arm64-v8a/libarmsx3-core.so" "$WORK/x/lib/arm64-v8a/libarmsx3-jni.so" "$LIBS/"

echo "== top-level assets in the release:"
unzip -l "$WORK/$APK" 'assets/*' | awk 'NR>3 {print $4}' | cut -d/ -f2 | sort | uniq -c || true
rm -rf "$ASSETS"
mkdir -p "$ASSETS"
if unzip -q "$WORK/$APK" 'assets/Icons/*' -d "$WORK/x" 2>/dev/null; then
    cp -r "$WORK/x/assets/Icons" "$ASSETS/Icons"
    echo "   Icons: $(find "$ASSETS/Icons" -type f | wc -l) files"
else
    echo "::warning::no assets/Icons in $APK"
fi
ls -lh "$LIBS/libarmsx3-core.so" "$LIBS/libarmsx3-jni.so"
