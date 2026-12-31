#!/usr/bin/env bash
# Generate the benchmark media used in docs/TTFF.md (requires the system ffmpeg CLI; dev only).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MEDIA="$ROOT/target/media"
mkdir -p "$MEDIA"
cd "$MEDIA"
ffmpeg -v error -y -f lavfi -i testsrc2=size=1280x720:rate=30 -t 3 \
  -c:v libx264 -preset veryfast -pix_fmt yuv420p -g 30 -movflags +faststart clip.mp4
ffmpeg -v error -y -f lavfi -i testsrc2=size=1920x1080:rate=60 -t 4 \
  -c:v libx264 -preset veryfast -pix_fmt yuv420p -g 120 -movflags +faststart clip1080.mp4
ffmpeg -v error -y -f lavfi -i testsrc2=size=3840x2160:rate=30 -t 2 \
  -c:v libx264 -preset ultrafast -pix_fmt yuv420p -g 30 -movflags +faststart clip4k.mp4
ffmpeg -v error -y -f lavfi -i testsrc2=size=640x360:rate=24 -t 2 \
  -c:v libx265 -preset ultrafast -pix_fmt yuv420p -tag:v hvc1 clip_hevc.mp4
ffmpeg -v error -y -f lavfi \
  -i "color=c=0x1e88e5:size=800x600,drawbox=x=100:y=100:w=200:h=150:color=orange:t=fill" \
  -frames:v 1 still.png
ffmpeg -v error -y -f lavfi -i testsrc=size=1024x768:rate=1 -frames:v 1 still.jpg
ffmpeg -v error -y -f lavfi -i testsrc2=size=320x240:rate=10 -t 1 anim.gif
ffmpeg -v error -y -f lavfi -i testsrc2=size=320x240:rate=24 -t 1 \
  -c:v libvpx-vp9 -b:v 300k clip_vp9.webm
ffmpeg -v error -y -f lavfi -i testsrc2=size=320x240:rate=24 -t 1 \
  -c:v libsvtav1 -preset 12 -b:v 0 -crf 50 clip_av1.mp4
ls -1 "$MEDIA"
