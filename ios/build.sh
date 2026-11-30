#!/bin/bash
# Builds an UNSIGNED Tempest.ipa (re-sign with AltStore / Sideloadly / your own certificate).
# Run on macOS with Xcode command line tools installed.
set -euo pipefail
cd "$(dirname "$0")"

SDK=$(xcrun --sdk iphoneos --show-sdk-path)
OUT=build
APP=$OUT/Tempest.app
rm -rf "$OUT"; mkdir -p "$APP"

COMMON="-arch arm64 -isysroot $SDK -miphoneos-version-min=14.0 -O3 -fno-strict-aliasing -w -I../core -DTMU_LIB -DTMU_IOS"
xcrun clang $COMMON -c ../core/x86.c  -o $OUT/x86.o
xcrun clang $COMMON -c ../core/main.c -o $OUT/main.o
FFLAGS=""; FFLINK=""; FFOBJ=""
if [ -f ffmpeg-ios/lib/libavcodec.a ] && [ -f ffmpeg-ios/lib/libswresample.a ]; then      # built by ./build_ffmpeg.sh: play .zmp videos directly
  echo "FFmpeg found: enabling direct .zmp playback"
  FFLAGS="-DTMU_FFMPEG -Iffmpeg-ios/include"
  FFLINK="-Lffmpeg-ios/lib -lavformat -lavcodec -lswscale -lswresample -lavutil"
  xcrun clang $COMMON $FFLAGS -c video_ffmpeg.c -o $OUT/video_ffmpeg.o
  FFOBJ="$OUT/video_ffmpeg.o"
fi
xcrun clang $COMMON $FFLAGS -fobjc-arc -c host_ios.m -o $OUT/host_ios.o

xcrun clang -arch arm64 -isysroot "$SDK" -miphoneos-version-min=14.0 \
  $OUT/x86.o $OUT/main.o $OUT/host_ios.o $FFOBJ $FFLINK \
  -framework UIKit -framework Foundation -framework CoreGraphics -framework QuartzCore \
  -framework AVFoundation -framework CoreMedia -framework CoreVideo -framework UniformTypeIdentifiers -lm \
  -o "$APP/Tempest"

cp Info.plist "$APP/Info.plist"
cp launch_bg.jpg "$APP/"   # launcher background
cp icons/AppIcon60x60@*.png icons/AppIcon76x76@*.png icons/AppIcon83.5x83.5@*.png "$APP/"   # app icon (loose PNGs, no asset catalog)
codesign --force --sign - "$APP" 2>/dev/null || true   # ad-hoc only; sideloaders replace it

mkdir -p "$OUT/Payload"
cp -R "$APP" "$OUT/Payload/"
(cd "$OUT" && zip -qry Tempest.ipa Payload)
echo "built: $(pwd)/$OUT/Tempest.ipa"
