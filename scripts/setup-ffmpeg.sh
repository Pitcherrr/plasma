#!/usr/bin/env bash
# Build the minimal static FFmpeg used by bloodplayer (only the containers/decoders/protocols we
# use: video + audio + subtitle decode, HTTP(S)/HLS network input, no system FFmpeg shared-
# library closure) and copy its headers + archives into src/vendor/.
#
#   scripts/setup-ffmpeg.sh [--force]
#
# Requires: gcc or cc, make, tar, curl or wget, zlib headers. If `nasm` is installed the build
# enables x86 assembly (faster decode); otherwise it falls back to --disable-x86asm.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
VER="8.1.4"
SHA256="8155bdaf6640bfcec206d543a152832d1737a225eb64edf7d9e4f912f0f04bac"
URL="https://ffmpeg.org/releases/ffmpeg-${VER}.tar.xz"
PREFIX="$ROOT/.toolchain/ffmpeg-min"
VENDOR="$ROOT/src/vendor/ffmpeg-min"
FORCE=0
[[ "${1:-}" == "--force" ]] && FORCE=1

sync_vendor() {
  mkdir -p "$VENDOR/lib" "$VENDOR/include"
  cp -a "$PREFIX/include/." "$VENDOR/include/"
  for lib in libavformat.a libavcodec.a libswscale.a libswresample.a libavutil.a; do
    cp -f "$PREFIX/lib/$lib" "$VENDOR/lib/$lib"
  done
  printf '%s\n' "$VER" > "$VENDOR/VERSION"
  printf 'audio\nnet\nsubs\n' > "$VENDOR/features"
}

if [[ $FORCE == 0 && -s "$VENDOR/lib/libavformat.a" && -s "$VENDOR/lib/libavcodec.a" && -s "$VENDOR/lib/libavutil.a" && -s "$VENDOR/lib/libswresample.a" ]] && grep -qx net "$VENDOR/features" && grep -qx subs "$VENDOR/features" 2>/dev/null; then
  echo "setup-ffmpeg: already built ($VENDOR)" >&2
  exit 0
fi

if [[ $FORCE == 0 && -s "$PREFIX/lib/libavformat.a" && -s "$PREFIX/lib/libavcodec.a" && -s "$PREFIX/lib/libavutil.a" && -s "$PREFIX/lib/libswresample.a" ]] && grep -qx net "$PREFIX/features" && grep -qx subs "$PREFIX/features" 2>/dev/null; then
  sync_vendor
  echo "setup-ffmpeg: staged $PREFIX -> $VENDOR" >&2
  exit 0
fi

TMP="$(mktemp -d "${TMPDIR:-/tmp}/bloodplayer-ffmpeg.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT
ARCHIVE="$TMP/ffmpeg-${VER}.tar.xz"
echo "setup-ffmpeg: downloading ffmpeg-${VER}..." >&2
if command -v curl >/dev/null 2>&1; then
  curl -fsSL -o "$ARCHIVE" "$URL"
else
  wget -qO "$ARCHIVE" "$URL"
fi
if command -v sha256sum >/dev/null 2>&1; then
  printf '%s  %s\n' "$SHA256" "$ARCHIVE" | sha256sum -c - >/dev/null
else
  printf '%s  %s\n' "$SHA256" "$ARCHIVE" | shasum -a 256 -c - >/dev/null
fi
tar -xf "$ARCHIVE" -C "$TMP"
cd "$TMP/ffmpeg-${VER}"

CC_BIN="${CC:-gcc}"
command -v "$CC_BIN" >/dev/null 2>&1 || CC_BIN=cc
ASM_FLAG=(--disable-x86asm)
if command -v nasm >/dev/null 2>&1; then
  ASM_FLAG=()
  echo "setup-ffmpeg: nasm found, enabling x86 assembly" >&2
else
  echo "setup-ffmpeg: nasm not found, building without x86 assembly (install nasm and rerun with --force for faster decode)" >&2
fi

# Only the containers, decoders, parsers and tools bloodplayer uses. PNG encoding powers
# `bloodplayer frame`/`ctl frame`; swscale scales straight into the Wayland shm buffer.
# Subtitles + HTTP(S)/HLS are enabled for sidecar/embedded subs and network URLs.
# NVDEC/CUDA needs only the small ffnvcodec headers (FFmpeg loads libcuda/libnvcuvid
# dynamically). Prefer a system ffnvcodec, otherwise stage the Arch ffnvcodec-headers package
# locally under .toolchain/ffnvcodec (no root needed) and expose it via pkg-config.
FFNV_PREFIX="$ROOT/.toolchain/ffnvcodec"
FFNV_CFLAGS=""
if pkg-config --exists ffnvcodec 2>/dev/null; then
  echo "setup-ffmpeg: using system ffnvcodec $(pkg-config --modversion ffnvcodec)" >&2
elif [[ -s "$FFNV_PREFIX/include/ffnvcodec/dynlink_cuda.h" && -f "$FFNV_PREFIX/lib/pkgconfig/ffnvcodec.pc" ]]; then
  export PKG_CONFIG_PATH="$FFNV_PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
  FFNV_CFLAGS="-I$FFNV_PREFIX/include"
else
  echo "setup-ffmpeg: staging ffnvcodec-headers for NVDEC..." >&2
  if command -v pacman >/dev/null 2>&1; then
    ffnv_url="$(pacman -Sp ffnvcodec-headers 2>/dev/null || true)"
    if [[ -n "$ffnv_url" ]]; then
      mkdir -p "$TMP/ffnv_extract" "$FFNV_PREFIX/include" "$FFNV_PREFIX/lib/pkgconfig"
      (cd "$TMP/ffnv_extract" && curl -fsSLO "$ffnv_url" && bsdtar -xf ffnvcodec-headers-*.pkg.tar.zst)
      cp -a "$TMP/ffnv_extract/usr/include/ffnvcodec" "$FFNV_PREFIX/include/"
      cat > "$FFNV_PREFIX/lib/pkgconfig/ffnvcodec.pc" <<PC
prefix=$FFNV_PREFIX
includedir=\${prefix}/include

Name: ffnvcodec
Description: FFmpeg version of Nvidia Codec SDK headers
Version: 13.1.15.0.1
Cflags: -I\${includedir}
PC
      export PKG_CONFIG_PATH="$FFNV_PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
      FFNV_CFLAGS="-I$FFNV_PREFIX/include"
    fi
  fi
  if ! pkg-config --exists ffnvcodec 2>/dev/null; then
    echo "setup-ffmpeg: ffnvcodec headers are required for NVDEC (install ffnvcodec-headers)" >&2
    exit 1
  fi
fi
mkdir -p "$ROOT/src/vendor/ffnvcodec/include/ffnvcodec"
cp -a "$(pkg-config --variable=includedir ffnvcodec)/ffnvcodec/." "$ROOT/src/vendor/ffnvcodec/include/ffnvcodec/"

DECODERS="h264,hevc,av1,vp9,vp8,mpeg4,mpeg2video,png,apng,mjpeg,webp,gif,bmp,tiff,rawvideo"
# Audio: AAC (MP4/TS), MP3, Opus/Vorbis (WebM/MKV), FLAC, ALAC, AC-3/E-AC-3, DTS and PCM.
DECODERS="$DECODERS,aac,aac_fixed,mp3,mp3float,opus,vorbis,flac,alac,ac3,eac3,dca"
DECODERS="$DECODERS,pcm_s16le,pcm_s16be,pcm_s24le,pcm_s24be,pcm_s32le,pcm_s32be,pcm_f32le,pcm_f32be,pcm_u8,pcm_u16le,pcm_u16be,pcm_alaw,pcm_mulaw"
# Subtitles: sidecar SRT/VTT plus embedded SubRip/ASS/SSA/WebVTT/MP4 timed text.
DECODERS="$DECODERS,srt,subrip,ass,ssa,mov_text,webvtt,text"
EXTRA_FLAGS=()
if ! pkg-config --exists dav1d 2>/dev/null; then
  echo "setup-ffmpeg: dav1d development files are required (pkg-config dav1d)" >&2
  exit 1
fi
DECODERS="$DECODERS,libdav1d"
EXTRA_FLAGS+=(--enable-libdav1d)
./configure \
  --prefix="$PREFIX" --cc="$CC_BIN" \
  --disable-everything --disable-doc --disable-htmlpages --disable-manpages \
  --disable-podpages --disable-txtpages --disable-autodetect \
  --disable-debug --disable-stripping "${ASM_FLAG[@]}" \
  --enable-static --disable-shared --enable-pic \
  --enable-network --enable-openssl \
  --enable-protocol=file,http,https,tcp,tls,udp \
  --enable-demuxer=mov,matroska,image2,png_pipe,jpeg_pipe,webp_pipe,bmp_pipe,tiff_pipe,gif,apng,hls,mpegts \
  --enable-decoder="$DECODERS" \
  --enable-encoder=png \
  --enable-parser=h264,hevc,av1,vp9,mjpeg,mpeg4video,mpegvideo,gif,png,bmp,aac,aac_latm,ac3,flac,mpegaudio,opus,vorbis,dca \
  --enable-vaapi --enable-libdrm \
  --enable-hwaccel=h264_vaapi,hevc_vaapi,vp9_vaapi,vp8_vaapi,av1_vaapi,mpeg2_vaapi,mpeg4_vaapi,mjpeg_vaapi \
  --enable-ffnvcodec --enable-cuda --enable-nvdec \
  --enable-hwaccel=h264_nvdec,hevc_nvdec,av1_nvdec,vp9_nvdec,vp8_nvdec,mpeg2_nvdec,mpeg4_nvdec,mjpeg_nvdec \
  --enable-swscale --enable-swresample --enable-zlib "${EXTRA_FLAGS[@]}" \
  --extra-cflags="-O2 $FFNV_CFLAGS" > "$TMP/configure.log" 2>&1 || { tail -20 "$TMP/configure.log" >&2; exit 1; }
JOBS="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"
make -j"$JOBS" > "$TMP/make.log" 2>&1 || { tail -30 "$TMP/make.log" >&2; exit 1; }
make install > "$TMP/install.log" 2>&1 || { tail -20 "$TMP/install.log" >&2; exit 1; }
printf 'audio\nnet\nsubs\n' > "$PREFIX/features"
sync_vendor
echo "setup-ffmpeg: built minimal FFmpeg ${VER} -> $VENDOR" >&2
