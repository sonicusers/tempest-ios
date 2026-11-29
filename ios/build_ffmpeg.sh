#!/bin/bash
# Builds a minimal static FFmpeg for iOS arm64 (AVI demuxer + Indeo 5 video + common audio decoders (PCM/ADPCM/MP3/AAC) + swscale/swresample) into ios/ffmpeg-ios.
# This lets the app play the game's .zmp videos directly, with no PC-side mp4 conversion. Run on macOS with Xcode tools.
set -euo pipefail
cd "$(dirname "$0")"
FFVER=6.1.1
DEST="$(pwd)/ffmpeg-ios"
if [ -f "$DEST/lib/libavcodec.a" ] && [ -f "$DEST/lib/libswscale.a" ] && [ -f "$DEST/lib/libswresample.a" ]; then echo "ffmpeg-ios already built"; exit 0; fi
SDK=$(xcrun --sdk iphoneos --show-sdk-path)
CLANG=$(xcrun --sdk iphoneos -f clang)
SRC=ffmpeg-src; rm -rf "$SRC" "$DEST"; mkdir -p "$SRC"
curl -fL "https://ffmpeg.org/releases/ffmpeg-$FFVER.tar.xz" -o "$SRC/ff.tar.xz"
tar -xf "$SRC/ff.tar.xz" -C "$SRC" --strip-components=1
cd "$SRC"
FLAGS="-arch arm64 -isysroot $SDK -miphoneos-version-min=14.0"
./configure --prefix="$DEST" --enable-cross-compile --target-os=darwin --arch=arm64 \
  --cc="$CLANG" --extra-cflags="$FLAGS" --extra-ldflags="$FLAGS" \
  --disable-everything --disable-autodetect --disable-programs --disable-doc --disable-debug --disable-network \
  --disable-asm --disable-avdevice --disable-avfilter --disable-postproc \
  --enable-static --disable-shared --enable-pic \
  --enable-avcodec --enable-avformat --enable-swscale --enable-swresample \
  --enable-demuxer=avi --enable-decoder=indeo5 --enable-protocol=file \
  --enable-decoder=pcm_u8,pcm_s16le,pcm_s16be,pcm_alaw,pcm_mulaw,adpcm_ima_wav,adpcm_ms,mp2float,mp3float,aac --enable-parser=mpegaudio,aac
make -j"$(sysctl -n hw.ncpu)"
make install
cd ..; rm -rf "$SRC"
echo "built: $DEST"
