#!/usr/bin/env bash
# End-to-end smoke test for bloodplayer. Uses only the built binary, the shell, and (to
# generate fixtures) the system ffmpeg CLI. Window tests run off-screen on Hyprland's virtual
# monitor when available; otherwise they are skipped.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
BIN="$ROOT/target/bloodplayer"
MEDIA="$ROOT/target/test-media"
OUT="$ROOT/target/test-out"
SOCK_DIR="$ROOT/target/test-out"
mkdir -p "$MEDIA" "$OUT"
# Keep settings isolated from the user's real ~/.config/bloodplayer/config.
export BLOODPLAYER_CONFIG="$OUT/smoke-config.conf"
rm -f "$BLOODPLAYER_CONFIG"

fail() { echo "SMOKE FAIL: $*" >&2; exit 1; }
expect() { [[ "$1" == *"$2"* ]] || fail "$3 (missing: $2; got: ${1:0:300})"; }
reject() { [[ "$1" != *"$2"* ]] || fail "$3 (unexpected: $2)"; }

[[ -x "$BIN" ]] || "$ROOT/scripts/bloodplayer" build >&2

if [[ ! -f "$MEDIA/clip.mp4" || ! -f "$MEDIA/still.png" || ! -f "$MEDIA/still.jpg" || ! -f "$MEDIA/av_clip.mp4" || ! -f "$MEDIA/multi.mp4" || ! -f "$MEDIA/av_clip.mkv" || ! -f "$MEDIA/av_clip.srt" || ! -f "$MEDIA/audio.wav" || ! -f "$MEDIA/audio.m4a" ]]; then
  command -v ffmpeg >/dev/null 2>&1 || fail "system ffmpeg CLI is required to generate test media"
  ffmpeg -v error -y -f lavfi -i testsrc2=size=640x360:rate=30 -t 2 \
    -c:v libx264 -preset ultrafast -pix_fmt yuv420p -g 30 -movflags +faststart "$MEDIA/clip.mp4"
  ffmpeg -v error -y -f lavfi \
    -i "color=c=0x1e88e5:size=320x200,drawbox=x=40:y=40:w=80:h=60:color=orange:t=fill" \
    -frames:v 1 "$MEDIA/still.png"
  ffmpeg -v error -y -f lavfi -i testsrc=size=256x192:rate=1 -frames:v 1 "$MEDIA/still.jpg"
  ffmpeg -v error -y -f lavfi -i testsrc2=size=320x180:rate=30 \
    -f lavfi -i "sine=frequency=440:sample_rate=48000" -t 2 \
    -c:v libx264 -preset ultrafast -pix_fmt yuv420p -g 30 -c:a aac -b:a 96k \
    -movflags +faststart "$MEDIA/av_clip.mp4"
  cat > "$MEDIA/sample.srt" <<'SRT'
1
00:00:00,000 --> 00:00:01,000
Embedded subtitle one

2
00:00:01,100 --> 00:00:02,000
Embedded subtitle two
SRT
  cat > "$MEDIA/av_clip.srt" <<'SRT'
1
00:00:00,200 --> 00:00:01,000
Hello from the <i>blood</i> sidecar!

2
00:00:01,200 --> 00:00:01,900
Second line
wraps well
SRT
  ffmpeg -v error -y -f lavfi -i testsrc2=size=320x180:rate=30 \
    -f lavfi -i "sine=frequency=440:sample_rate=48000" \
    -f lavfi -i "sine=frequency=880:sample_rate=48000" -i "$MEDIA/sample.srt" -t 2 \
    -map 0:v -map 1:a -map 2:a -map 3:s -c:v libx264 -preset ultrafast -pix_fmt yuv420p -g 30 \
    -c:a aac -b:a 96k -c:s mov_text -metadata:s:a:0 language=eng -metadata:s:a:1 language=fra \
    -metadata:s:s:0 language=eng -movflags +faststart "$MEDIA/multi.mp4"
  ffmpeg -v error -y -i "$MEDIA/av_clip.mp4" -i "$MEDIA/sample.srt" -map 0:v -map 0:a -map 1:s \
    -c:v copy -c:a copy -c:s srt -metadata:s:a:0 language=eng -metadata:s:s:0 language=eng \
    "$MEDIA/av_clip.mkv"
  # Audio-only + extra container fixtures for the full (system FFmpeg) flavour.
  ffmpeg -v error -y -f lavfi -i "sine=frequency=440:sample_rate=48000:duration=1.5" \
    -c:a pcm_s16le "$MEDIA/audio.wav"
  ffmpeg -v error -y -i "$MEDIA/audio.wav" -c:a aac -b:a 128k "$MEDIA/audio.m4a"
  ffmpeg -v error -y -i "$MEDIA/audio.wav" -c:a flac "$MEDIA/audio.flac" || rm -f "$MEDIA/audio.flac"
  ffmpeg -v error -y -i "$MEDIA/audio.wav" -c:a libmp3lame -b:a 128k "$MEDIA/audio.mp3" || rm -f "$MEDIA/audio.mp3"
  ffmpeg -v error -y -i "$MEDIA/audio.wav" -c:a libvorbis "$MEDIA/audio.ogg" || rm -f "$MEDIA/audio.ogg"
  ffmpeg -v error -y -i "$MEDIA/clip.mp4" -c:v mpeg4 -qscale:v 5 "$MEDIA/clip.avi" || rm -f "$MEDIA/clip.avi"
  ffmpeg -v error -y -i "$MEDIA/clip.mp4" -c:v flv -qscale:v 5 "$MEDIA/clip.flv" || rm -f "$MEDIA/clip.flv"
fi

# Extra fixtures for newer features (created once; safe if encoders are unavailable).
if [[ ! -f "$MEDIA/style.ass" ]]; then
  cat > "$MEDIA/style.ass" <<'ASS'
[Script Info]
ScriptType: v4.00+
PlayResX: 1280
PlayResY: 720

[V4+ Styles]
Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding
Style: Default,DejaVu Sans,54,&H0000FFFF,&H000000FF,&H00000000,&H80000000,-1,0,0,0,100,100,0,0,1,3,1,2,30,30,40,1

[Events]
Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text
Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,,{\c&H00FFFF&}Styled {\c&HFF6060&}ASS{\c&HFFFFFF&} subtitle!
ASS
fi
if [[ ! -f "$MEDIA/chapters.mkv" ]]; then
  cat > "$OUT/chapters.txt" <<'CH'
;FFMETADATA1
[CHAPTER]
TIMEBASE=1/1000
START=0
END=1000
title=Intro
[CHAPTER]
TIMEBASE=1/1000
START=1000
END=2000
title=Finale
CH
  ffmpeg -v error -y -i "$MEDIA/clip.mp4" -i "$OUT/chapters.txt" -map_metadata 1 -map_chapters 1 \
    -c copy "$MEDIA/chapters.mkv" || rm -f "$MEDIA/chapters.mkv"
fi
if [[ ! -f "$MEDIA/audio_art.mp3" && -f "$MEDIA/audio.mp3" && -f "$MEDIA/still.png" ]]; then
  ffmpeg -v error -y -i "$MEDIA/audio.mp3" -i "$MEDIA/still.png" -map 0:a -map 1:v -c:a copy \
    -c:v png -id3v2_version 3 -metadata:s:v title="Album cover" -metadata:s:v comment="Cover (front)" \
    -disposition:v attached_pic "$MEDIA/audio_art.mp3" || rm -f "$MEDIA/audio_art.mp3"
fi

wait_for_socket() {
  local sock="$1" tries=0
  while [[ ! -S "$sock" && $tries -lt 100 ]]; do
    sleep 0.02
    tries=$((tries + 1))
  done
  [[ -S "$sock" ]] || fail "control socket $sock never appeared"
}

echo "== UI layout/draw unit test"
gcc -O2 -std=c23 -Wall -Wextra -Werror -Isrc/linux tests/ui_test.c src/linux/bp_ui.c -lm -o "$ROOT/target/ui_test"
"$ROOT/target/ui_test" >/dev/null || fail "ui_test"

echo "== probe"
out="$("$BIN" probe "$MEDIA/clip.mp4")"
expect "$out" '"ok":true' "probe clip"
expect "$out" '"kind":"video"' "probe clip kind"
expect "$out" '"width":640' "probe clip width"
expect "$out" '"fps_num":30' "probe clip fps"
expect "$out" '"codec":"h264"' "probe clip codec"
out="$("$BIN" probe "$MEDIA/still.png")"
expect "$out" '"kind":"image"' "probe png kind"
expect "$out" '"width":320' "probe png width"
out="$("$BIN" probe "$MEDIA/still.jpg")"
expect "$out" '"kind":"image"' "probe jpg kind"
expect "$out" '"codec":"mjpeg"' "probe jpg codec"
if out="$("$BIN" probe "$MEDIA/does-not-exist.mp4" 2>&1)"; then
  fail "probe missing file should exit nonzero"
fi
expect "$out" '"ok":false' "probe missing file error JSON"

echo "== frame dump"
out="$("$BIN" frame "$MEDIA/clip.mp4" --at 1.0 --out "$OUT/frame_1s.png")"
expect "$out" '"ok":true' "frame 1s"
expect "$out" '"pts_ms":1000.000' "frame 1s pts"
expect "$out" '"frame_index":30' "frame 1s index"
[[ "$(head -c 8 "$OUT/frame_1s.png" | od -An -tx1 | tr -d ' \n')" == "89504e470d0a1a0a" ]] || fail "frame PNG magic"
out="$("$BIN" frame "$MEDIA/still.png" --at 0.5 --out "$OUT/still.png")"
expect "$out" '"ok":true' "frame image ignores time"
[[ -s "$OUT/still.png" ]] || fail "still frame written"
out="$("$BIN" frame "$MEDIA/clip.mp4" --at f45 --out "$OUT/frame_f45.png")"
expect "$out" '"frame_index":45' "frame by frame number"
echo "== hardware decode path (VAAPI, transparent fallback)"
out="$("$BIN" frame "$MEDIA/clip.mp4" --at 0.5 --hw vaapi --out "$OUT/hw_frame.png")"
expect "$out" '"ok":true' "vaapi frame"
[[ -s "$OUT/hw_frame.png" ]] || fail "vaapi frame file"
out="$("$BIN" play "$MEDIA/clip.mp4" --headless --once --no-socket --hw vaapi)"
expect "$out" '"event":"ready"' "vaapi headless once"
expect "$out" '"ttff_commit_ms":' "vaapi headless timing"

echo "== audio decode + output (PulseAudio/PipeWire via libpulse-simple)"
out="$("$BIN" probe "$MEDIA/av_clip.mp4")"
expect "$out" '"ok":true' "probe audio clip"
expect "$out" '"has_audio":true' "probe has_audio flag"
# --once / --no-audio never touch an audio device and report an inactive audio section.
out="$("$BIN" play "$MEDIA/av_clip.mp4" --headless --once --no-socket)"
expect "$out" '"event":"ready"' "audio --once"
expect "$out" '"audio":{"active":false,"volume":1.0,"muted":false,"position_ms":null,"error":""}' "audio once inactive"
# With an unreachable Pulse server the video still plays silently and the reason is exposed.
out="$(PULSE_SERVER="unix:$OUT/no-pulse.sock" "$BIN" play "$MEDIA/av_clip.mp4" --headless --no-socket --auto-exit-ms 150 2>/dev/null | head -1)"
expect "$out" '"playing":true' "audio fallback keeps playing"
expect "$out" '"audio":{"active":false' "audio fallback inactive"
expect "$out" '"error":"audio:' "audio fallback error recorded"
if command -v pactl >/dev/null 2>&1 && pactl info >/dev/null 2>&1; then
  SINK="bp_smoke_$$"
  MOD="$(pactl load-module module-null-sink sink_name="$SINK" sink_properties=device.description=BloodplayerSmoke 2>/dev/null || true)"
  if [[ -n "$MOD" ]]; then
    SOCK="$SOCK_DIR/audio.sock"
    rm -f "$SOCK"
    BLOODPLAYER_AUDIO_SINK="$SINK" "$BIN" play "$MEDIA/av_clip.mp4" --headless --paused \
      --socket "$SOCK" > "$OUT/audio.jsonl" 2>"$OUT/audio.err" &
    PID=$!
    trap 'pactl unload-module "$MOD" >/dev/null 2>&1 || true; kill "$PID" 2>/dev/null || true' EXIT
    wait_for_socket "$SOCK"
    out="$("$BIN" ctl "$SOCK" play)"
    expect "$out" '"playing":true' "audio play"
    expect "$out" '"audio":{"active":true' "audio active on play"
    sleep 0.45
    out="$("$BIN" ctl "$SOCK" state)"
    expect "$out" '"audio":{"active":true' "audio still active"
    APOS="$(printf '%s' "$out" | sed -n 's/.*"audio":{[^}]*"position_ms":\([0-9][0-9.]*\).*/\1/p')"
    [[ -n "$APOS" ]] || fail "audio position advancing (got: $out)"
    out="$("$BIN" ctl "$SOCK" volume 0.4)"
    expect "$out" '"volume":0.4' "audio volume command"
    out="$("$BIN" ctl "$SOCK" speed 2)"
    expect "$out" '"speed":2' "audio speed command"
    expect "$out" '"preserve_pitch":true' "pitch-preserving speed default"
    expect "$out" '"audio":{"active":true' "audio active after speed change"
    out="$("$BIN" ctl "$SOCK" pitch off)"
    expect "$out" '"preserve_pitch":false' "pitch off (resample) command"
    expect "$out" '"audio":{"active":true' "audio active after pitch mode change"
    out="$("$BIN" ctl "$SOCK" pitch on)"
    expect "$out" '"preserve_pitch":true' "pitch on command"
    out="$("$BIN" ctl "$SOCK" volume 1.5)"
    expect "$out" '"volume":1.5' "audio volume boost above 100%"
    expect "$out" '"audio":{"active":true' "audio active after boost"
    out="$("$BIN" ctl "$SOCK" volume 0.4)"
    expect "$out" '"volume":0.4' "audio volume back to 40%"
    out="$("$BIN" ctl "$SOCK" seek 1.0)"
    expect "$out" '"position_ms":1000.000' "audio seek"
    expect "$out" '"audio":{"active":true' "audio active after seek"
    out="$("$BIN" ctl "$SOCK" pause)"
    expect "$out" '"audio":{"active":false' "audio inactive on pause"
    out="$("$BIN" ctl "$SOCK" quit)"
    expect "$out" '"quitting":true' "audio quit"
    wait "$PID" || true
    PID=""
    trap 'kill "$PID" 2>/dev/null || true' EXIT
    pactl unload-module "$MOD" >/dev/null 2>&1 || true
    MOD=""
  fi
fi

echo "== multi-track audio, subtitles, playlist, pitch preserve"
# Multi-track audio + embedded mov_text subtitles (headless, no audio device).
SOCK="$SOCK_DIR/multi.sock"
rm -f "$SOCK"
BLOODPLAYER_CONFIG="$OUT/multi-settings.conf" "$BIN" play "$MEDIA/multi.mp4" --headless --paused \
  --socket "$SOCK" --no-audio > "$OUT/multi.jsonl" 2>"$OUT/multi.err" &
PID=$!
trap 'kill "$PID" 2>/dev/null || true' EXIT
wait_for_socket "$SOCK"
out="$("$BIN" ctl "$SOCK" state)"
expect "$out" '"audio_tracks":2,"audio_track":0' "two audio tracks discovered"
expect "$out" '"tracks":1' "embedded subtitle track discovered"
out="$("$BIN" ctl "$SOCK" audio_track next)"
expect "$out" '"audio_track":1' "audio_track next"
out="$("$BIN" ctl "$SOCK" audio_track prev)"
expect "$out" '"audio_track":0' "audio_track prev"
out="$("$BIN" ctl "$SOCK" audio_lang fra)"
expect "$out" '"audio_track":1' "audio_lang preference selects fra track"
out="$("$BIN" ctl "$SOCK" audio_lang eng)"
expect "$out" '"audio_track":0' "audio_lang preference selects eng track"
out="$("$BIN" ctl "$SOCK" audio_lang any)"
expect "$out" '"audio_lang":"any"' "audio_lang back to any"
if out="$("$BIN" ctl "$SOCK" audio_track 5 2>&1)"; then fail "audio_track out of range"; fi
expect "$out" '"ok":false' "audio_track range error"
out="$("$BIN" ctl "$SOCK" sub embedded 0)"
expect "$out" '"subtitles":{"active":true,"source":"embedded:0","cues":2' "embedded mov_text subtitles"
out="$("$BIN" ctl "$SOCK" sub off)"
expect "$out" '"subtitles":{"active":false' "subtitles off"
out="$("$BIN" ctl "$SOCK" sub next)"
expect "$out" '"subtitles":{"active":true,"source":"embedded:0"' "sub next re-enables embedded track"
out="$("$BIN" ctl "$SOCK" sub next)"
expect "$out" '"subtitles":{"active":false' "sub next cycles to off"
out="$("$BIN" ctl "$SOCK" volume 1.75)"
expect "$out" '"volume":1.75' "ctl volume boost 1.75"
expect "$(cat "$OUT/multi-settings.conf")" 'volume=1.75' "boost volume saved to config"
out="$("$BIN" ctl "$SOCK" quit)"
expect "$out" '"quitting":true' "multi session quit"
wait "$PID" || true
PID=""
trap 'kill "$PID" 2>/dev/null || true' EXIT

# Auto-detected sidecar SRT, explicit --sub, --no-subs and embedded mkv subrip.
SOCK="$SOCK_DIR/subs.sock"
rm -f "$SOCK"
BLOODPLAYER_CONFIG="$OUT/subs-settings.conf" "$BIN" play "$MEDIA/av_clip.mp4" --headless --paused \
  --socket "$SOCK" --no-audio > "$OUT/subs.jsonl" 2>"$OUT/subs.err" &
PID=$!
wait_for_socket "$SOCK"
out="$("$BIN" ctl "$SOCK" state)"
expect "$out" '"subtitles":{"active":true,"source":"sidecar","cues":' "auto sidecar SRT subtitles"
out="$("$BIN" ctl "$SOCK" sub "$MEDIA/sample.srt")"
expect "$out" '"subtitles":{"active":true,"source":"sidecar","cues":2' "explicit sub path"
out="$("$BIN" ctl "$SOCK" quit)"
wait "$PID" || true
PID=""
out="$("$BIN" play "$MEDIA/av_clip.mp4" --headless --once --no-socket --no-audio --no-subs)"
expect "$out" '"subtitles":{"active":false' "--no-subs disables sidecar"
SOCK="$SOCK_DIR/mkv.sock"
rm -f "$SOCK"
BLOODPLAYER_CONFIG="$OUT/mkv-settings.conf" "$BIN" play "$MEDIA/av_clip.mkv" --headless --paused \
  --socket "$SOCK" --no-audio > "$OUT/mkv.jsonl" 2>"$OUT/mkv.err" &
PID=$!
wait_for_socket "$SOCK"
out="$("$BIN" ctl "$SOCK" sub embedded 0)"
expect "$out" '"subtitles":{"active":true,"source":"embedded:0","cues":2' "embedded mkv subrip subtitles"
out="$("$BIN" ctl "$SOCK" sub_lang off)"
expect "$out" '"subtitles":{"active":false' "sub_lang off disables subtitles"
expect "$out" '"sub_lang":"off"' "sub_lang state off"
out="$("$BIN" ctl "$SOCK" sub_lang eng)"
expect "$out" '"subtitles":{"active":true,"source":"embedded:0"' "sub_lang eng picks embedded eng subtitle"
expect "$out" '"sub_lang":"eng"' "sub_lang state eng"
out="$("$BIN" ctl "$SOCK" quit)"
wait "$PID" || true
PID=""
trap 'kill "$PID" 2>/dev/null || true' EXIT

# Playlist: queue/add/next/prev/remove, --playlist file, and automatic advance at EOF.
SOCK="$SOCK_DIR/playlist.sock"
rm -f "$SOCK"
BLOODPLAYER_CONFIG="$OUT/playlist-settings.conf" "$BIN" play "$MEDIA/clip.mp4" --queue "$MEDIA/av_clip.mp4" \
  --headless --paused --socket "$SOCK" --no-audio > "$OUT/playlist.jsonl" 2>"$OUT/playlist.err" &
PID=$!
wait_for_socket "$SOCK"
out="$("$BIN" ctl "$SOCK" state)"
expect "$out" '"playlist":{"index":0,"count":2' "initial queue"
out="$("$BIN" ctl "$SOCK" track next)"
expect "$out" '"path":"'"$MEDIA"'/av_clip.mp4"' "track next opens queued path"
expect "$out" '"playlist":{"index":1,"count":2' "track next index"
out="$("$BIN" ctl "$SOCK" track prev)"
expect "$out" '"playlist":{"index":0,"count":2' "track prev index"
out="$("$BIN" ctl "$SOCK" queue "$MEDIA/still.png")"
expect "$out" '"count":3' "queue appends"
out="$("$BIN" ctl "$SOCK" playlist remove 2)"
expect "$out" '"count":2' "playlist remove"
if out="$("$BIN" ctl "$SOCK" track 9 2>&1)"; then fail "track out of range"; fi
expect "$out" '"ok":false' "track index error"
out="$("$BIN" ctl "$SOCK" quit)"
wait "$PID" || true
PID=""
printf '#EXTM3U\n%s\n# comment\n%s\n' "$MEDIA/clip.mp4" "$MEDIA/av_clip.mp4" > "$OUT/list.m3u"
SOCK="$SOCK_DIR/playlist2.sock"
rm -f "$SOCK"
BLOODPLAYER_CONFIG="$OUT/playlist-settings.conf" "$BIN" play "$MEDIA/still.png" --playlist "$OUT/list.m3u" \
  --headless --paused --socket "$SOCK" --no-audio > "$OUT/playlist2.jsonl" 2>"$OUT/playlist2.err" &
PID=$!
wait_for_socket "$SOCK"
out="$("$BIN" ctl "$SOCK" state)"
expect "$out" '"playlist":{"index":0,"count":3' "--playlist loads entries"
out="$("$BIN" ctl "$SOCK" quit)"
wait "$PID" || true
PID=""
trap 'kill "$PID" 2>/dev/null || true' EXIT
out="$("$BIN" play "$MEDIA/clip.mp4" "$MEDIA/av_clip.mp4" --headless --events --no-audio --speed 4 --no-socket)"
expect "$out" '"event":"track","index":1,"path":"'"$MEDIA"'/av_clip.mp4"' "playlist auto-advances at EOF"
expect "$out" '"event":"eof"' "playlist finishes with eof"
out="$("$BIN" play "$MEDIA/clip.mp4" --headless --once --no-socket --no-audio --speed 2 --no-pitch)"
expect "$out" '"preserve_pitch":false' "--no-pitch selects resampling"

# Network URL (HTTP) via the tiny test-only C static-file server (no external runtime).
gcc -O2 -std=c23 -Wall -Wextra -Werror "$ROOT/tests/http_serve.c" -o "$ROOT/target/http_serve"
"$ROOT/target/http_serve" "$MEDIA" 0 > "$OUT/http.port" 2>"$OUT/http.err" &
HTTP_PID=$!
trap 'kill "${PID:-0}" "${HTTP_PID:-0}" 2>/dev/null || true' EXIT
tries=0
while [[ ! -s "$OUT/http.port" && $tries -lt 100 ]]; do
  sleep 0.02
  tries=$((tries + 1))
done
PORT="$(head -1 "$OUT/http.port")"
[[ -n "$PORT" ]] || fail "test HTTP server did not start"
out="$("$BIN" probe "http://127.0.0.1:$PORT/av_clip.mp4")"
expect "$out" '"ok":true' "probe HTTP URL"
expect "$out" '"duration_ms":2000.000' "probe HTTP duration"
out="$("$BIN" play "http://127.0.0.1:$PORT/av_clip.mp4" --headless --once --no-socket --no-audio)"
expect "$out" '"event":"ready"' "open HTTP URL headless"
expect "$out" '"path":"http://127.0.0.1:'"$PORT"'/av_clip.mp4"' "HTTP path in state"
kill "$HTTP_PID" 2>/dev/null || true
wait "$HTTP_PID" 2>/dev/null || true
HTTP_PID=""

echo "== full (system FFmpeg) flavour + audio-only media"
# Core can already play audio-only AAC in MP4 (audio backdrop + wall clock when silent).
out="$("$BIN" probe "$MEDIA/audio.m4a")"
expect "$out" '"kind":"audio"' "probe audio-only m4a (core)"
out="$(BLOODPLAYER_CONFIG="$OUT/audio-core.conf" "$BIN" play "$MEDIA/audio.m4a" --headless --events --no-audio --speed 4 --no-socket)"
expect "$out" '"kind":"audio"' "core audio-only session kind"
expect "$out" '"event":"eof"' "core audio-only reaches eof on wall clock"
if pkg-config --exists libavformat libavcodec libswscale libswresample libavutil 2>/dev/null; then
  "$ROOT/scripts/bloodplayer" build-full >&2
  FULL="$ROOT/target/bloodplayer-full"
  [[ -x "$FULL" ]] || fail "build-full did not produce bloodplayer-full"
  for f in audio.wav audio.flac audio.mp3 audio.ogg; do
    [[ -f "$MEDIA/$f" ]] || continue
    out="$("$FULL" probe "$MEDIA/$f")"
    expect "$out" '"ok":true' "full probe $f"
    expect "$out" '"kind":"audio"' "full probe $f kind audio"
    expect "$out" '"duration_ms":1500.000' "full probe $f duration"
    out="$(BLOODPLAYER_CONFIG="$OUT/full-audio.conf" "$FULL" play "$MEDIA/$f" --headless --events --no-audio --speed 4 --no-socket)"
    expect "$out" '"event":"ready"' "full play $f"
    expect "$out" '"event":"eof"' "full play $f eof"
  done
  # Audio-only session control: seek/step/pause/play and timeline duration.
  SOCK="$SOCK_DIR/audioonly.sock"
  rm -f "$SOCK"
  BLOODPLAYER_CONFIG="$OUT/full-audio.conf" "$FULL" play "$MEDIA/audio.mp3" --headless --paused \
    --socket "$SOCK" --no-audio > "$OUT/audioonly.jsonl" 2>"$OUT/audioonly.err" &
  PID=$!
  wait_for_socket "$SOCK"
  out="$("$BIN" ctl "$SOCK" state)"
  expect "$out" '"kind":"audio"' "audio-only state kind"
  expect "$out" '"duration_ms":1500.000' "audio-only duration"
  expect "$out" '"width":0,"height":0' "audio-only has no video dimensions"
  out="$("$BIN" ctl "$SOCK" seek 0.5)"
  expect "$out" '"position_ms":500.000' "audio-only seek"
  out="$("$BIN" ctl "$SOCK" step)"
  expect "$out" '"position_ms":1500.000' "audio-only step clamps to duration"
  out="$("$BIN" ctl "$SOCK" seek 0)"
  out="$("$BIN" ctl "$SOCK" play)"
  expect "$out" '"playing":true' "audio-only play without audio output"
  sleep 0.22
  out="$("$BIN" ctl "$SOCK" pause)"
  expect "$out" '"playing":false' "audio-only pause"
  POS="$(printf '%s' "$out" | sed -n 's/.*"position_ms":\([0-9.]*\),.*$/\1/p' | head -1)"
  awk -v p="${POS:-0}" 'BEGIN { exit !(p > 0.0) }' || fail "audio-only wall clock did not advance (got ${POS:-unset})"
  out="$("$BIN" ctl "$SOCK" quit)"
  wait "$PID" || true
  PID=""
  # Album art detection: audio with attached cover still reports kind audio.
  if [[ -f "$MEDIA/audio_art.mp3" ]]; then
    out="$("$FULL" probe "$MEDIA/audio_art.mp3")"
    expect "$out" '"kind":"audio"' "audio with cover art stays kind audio"
    expect "$out" '"width":0,"height":0' "cover-art audio has no video dimensions"
  fi
  # Chapters, repeat/shuffle, zoom fill, subtitle style controls and ASS sidecar.
  if [[ -f "$MEDIA/chapters.mkv" ]]; then
    SOCK="$SOCK_DIR/chapters.sock"
    rm -f "$SOCK"
    BLOODPLAYER_CONFIG="$OUT/full-audio.conf" "$FULL" play "$MEDIA/chapters.mkv" --headless --paused \
      --socket "$SOCK" --no-audio > "$OUT/chapters.jsonl" 2>"$OUT/chapters.err" &
    PID=$!
    wait_for_socket "$SOCK"
    out="$("$BIN" ctl "$SOCK" state)"
    expect "$out" '"chapters":{"count":2,"current":0' "chapters discovered"
    expect "$out" '"title":"Intro"' "chapter title"
    out="$("$BIN" ctl "$SOCK" chapter next)"
    expect "$out" '"position_ms":1000.000' "chapter next seeks to chapter start"
    expect "$out" '"chapters":{"count":2,"current":1' "current chapter updated"
    out="$("$BIN" ctl "$SOCK" chapter prev)"
    expect "$out" '"position_ms":0.000' "chapter prev"
    if out="$("$BIN" ctl "$SOCK" chapter 9 2>&1)"; then fail "chapter out of range"; fi
    expect "$out" '"ok":false' "chapter range error"
    out="$("$BIN" ctl "$SOCK" repeat all)"
    expect "$out" '"repeat":"all"' "repeat all state"
    out="$("$BIN" ctl "$SOCK" shuffle on)"
    expect "$out" '"shuffle":true' "shuffle state"
    out="$("$BIN" ctl "$SOCK" zoom fill)"
    expect "$out" '"zoom":"fill"' "zoom fill state"
    out="$("$BIN" ctl "$SOCK" sub_scale 1.4)"
    expect "$out" '"scale":1.4' "sub_scale state"
    out="$("$BIN" ctl "$SOCK" sub_pos 35)"
    expect "$out" '"pos":35.0' "sub_pos state"
    out="$("$BIN" ctl "$SOCK" quit)"
    wait "$PID" || true
    PID=""
  fi
  # ASS sidecar: styled via libass in full build (cues count may be 0), plain fallback in core.
  SOCK="$SOCK_DIR/ass.sock"
  rm -f "$SOCK"
  BLOODPLAYER_CONFIG="$OUT/full-audio.conf" "$FULL" play "$MEDIA/clip.mp4" --headless --paused \
    --socket "$SOCK" --no-audio --sub "$MEDIA/style.ass" > "$OUT/ass.jsonl" 2>"$OUT/ass.err" &
  PID=$!
  wait_for_socket "$SOCK"
  out="$("$BIN" ctl "$SOCK" state)"
  expect "$out" '"active":true,"source":"sidecar"' "ASS sidecar active"
  out="$("$BIN" ctl "$SOCK" quit)"
  wait "$PID" || true
  PID=""
  # Extra containers + codecs provided by system FFmpeg.
  for f in clip.avi clip.flv; do
    [[ -f "$MEDIA/$f" ]] || continue
    out="$("$FULL" probe "$MEDIA/$f")"
    expect "$out" '"kind":"video"' "full probe $f"
    out="$(BLOODPLAYER_CONFIG="$OUT/full-audio.conf" "$FULL" play "$MEDIA/$f" --headless --events --no-audio --speed 4 --no-socket)"
    expect "$out" '"event":"eof"' "full play $f eof"
  done
else
  echo "== skipping full-flavour tests (system FFmpeg development files not found)"
fi
trap 'kill "$PID" 2>/dev/null || true' EXIT

echo "== settings page state + config persistence"
CFG="$OUT/settings.conf"
rm -f "$CFG"
SOCK="$SOCK_DIR/settings.sock"
rm -f "$SOCK"
BLOODPLAYER_CONFIG="$CFG" "$BIN" play "$MEDIA/clip.mp4" --headless --paused --socket "$SOCK" \
  > "$OUT/settings.jsonl" 2>"$OUT/settings.err" &
PID=$!
trap 'kill "$PID" 2>/dev/null || true' EXIT
wait_for_socket "$SOCK"
out="$("$BIN" ctl "$SOCK" state)"
expect "$out" '"ui_scale":0.7' "default ui_scale 0.7"
expect "$out" '"auto_hide_ms":2500' "default auto_hide_ms"
expect "$out" '"saved":false' "not saved before a change"
out="$("$BIN" ctl "$SOCK" ui_scale 0.85)"
expect "$out" '"ui_scale":0.85' "ctl ui_scale"
expect "$out" '"saved":true' "ctl ui_scale saves config"
out="$("$BIN" ctl "$SOCK" auto_hide 3000)"
expect "$out" '"auto_hide_ms":3000' "ctl auto_hide"
out="$("$BIN" ctl "$SOCK" volume 0.4)"
expect "$out" '"volume":0.4' "ctl volume in settings"
out="$("$BIN" ctl "$SOCK" audio off)"
expect "$out" '"audio":false' "ctl audio off"
out="$("$BIN" ctl "$SOCK" mute on)"
expect "$out" '"muted":true' "ctl mute on"
out="$("$BIN" ctl "$SOCK" scaler bilinear)"
expect "$out" '"scaler":"bilinear"' "ctl scaler bilinear"
out="$("$BIN" ctl "$SOCK" scaler cubic)"
expect "$out" '"scaler":"cubic"' "ctl scaler cubic"
out="$("$BIN" ctl "$SOCK" zoom fill)"
expect "$out" '"zoom":"fill"' "ctl zoom fill"
out="$("$BIN" ctl "$SOCK" audio_lang jpn)"
expect "$out" '"audio_lang":"jpn"' "ctl audio_lang"
out="$("$BIN" ctl "$SOCK" sub_lang off)"
expect "$out" '"sub_lang":"off"' "ctl sub_lang"
out="$("$BIN" ctl "$SOCK" sub_scale 1.2)"
expect "$out" '"sub_scale":1.2' "ctl sub_scale"
out="$("$BIN" ctl "$SOCK" sub_pos 20)"
expect "$out" '"sub_pos":20.0' "ctl sub_pos"
if out="$("$BIN" ctl "$SOCK" settings open 2>&1)"; then
  fail "settings panel should need a window"
fi
expect "$out" '"error":"no window' "settings panel needs a window"
if out="$("$BIN" ctl "$SOCK" ui_scale 2.0 2>&1)"; then
  fail "ui_scale out of range should fail"
fi
expect "$out" '"ok":false' "ui_scale range error"
CFGTXT="$(cat "$CFG")"
expect "$CFGTXT" 'ui_scale=0.85' "config file ui_scale"
expect "$CFGTXT" 'volume=0.40' "config file volume"
expect "$CFGTXT" 'auto_hide_ms=3000' "config file auto_hide_ms"
expect "$CFGTXT" 'audio=0' "config file audio"
expect "$CFGTXT" 'muted=1' "config file muted"
expect "$CFGTXT" 'scaler=cubic' "config file scaler"
expect "$CFGTXT" 'zoom=fill' "config file zoom default"
expect "$CFGTXT" 'audio_lang=jpn' "config file audio_lang"
expect "$CFGTXT" 'sub_lang=off' "config file sub_lang"
expect "$CFGTXT" 'sub_scale=1.20' "config file sub_scale"
expect "$CFGTXT" 'sub_pos=20.00' "config file sub_pos"
out="$("$BIN" ctl "$SOCK" quit)"
expect "$out" '"quitting":true' "settings session quit"
wait "$PID" || true
PID=""
trap 'kill "$PID" 2>/dev/null || true' EXIT
# A new session reloads the saved settings; CLI --volume/--no-audio override without saving.
SOCK="$SOCK_DIR/settings2.sock"
rm -f "$SOCK"
BLOODPLAYER_CONFIG="$CFG" "$BIN" play "$MEDIA/clip.mp4" --headless --paused --socket "$SOCK" \
  --volume 0.2 --no-audio > "$OUT/settings2.jsonl" 2>"$OUT/settings2.err" &
PID=$!
wait_for_socket "$SOCK"
out="$("$BIN" ctl "$SOCK" state)"
expect "$out" '"ui_scale":0.85' "reloaded ui_scale"
expect "$out" '"auto_hide_ms":3000' "reloaded auto_hide_ms"
expect "$out" '"volume":0.2' "CLI volume override"
expect "$out" '"audio":false' "CLI --no-audio override"
expect "$out" '"muted":false' "CLI volume > 0 unmutes for the session"
expect "$(cat "$CFG")" 'volume=0.40' "CLI overrides do not rewrite config"
out="$("$BIN" ctl "$SOCK" quit)"
expect "$out" '"quitting":true' "settings reload session quit"
wait "$PID" || true
PID=""
trap 'kill "$PID" 2>/dev/null || true' EXIT

echo "== headless session + control protocol"
SOCK="$SOCK_DIR/session.sock"
rm -f "$SOCK" "$OUT/headless.jsonl"
"$BIN" play "$MEDIA/clip.mp4" --paused --headless --socket "$SOCK" --events \
  > "$OUT/headless.jsonl" 2>"$OUT/headless.err" &
PID=$!
trap 'kill "$PID" 2>/dev/null || true' EXIT
wait_for_socket "$SOCK"
out="$("$BIN" ctl "$SOCK" ping)"
expect "$out" '"pong":true' "ctl ping"
out="$("$BIN" ctl "$SOCK" state)"
expect "$out" '"playing":false' "starts paused"
expect "$out" '"kind":"video"' "state kind"
out="$("$BIN" ctl "$SOCK" seek 1.0)"
expect "$out" '"position_ms":1000.000' "seek 1.0"
expect "$out" '"frame_index":30' "seek frame 30"
out="$("$BIN" ctl "$SOCK" step 2)"
expect "$out" '"frame_index":32' "step 2"
out="$("$BIN" ctl "$SOCK" back)"
expect "$out" '"frame_index":31' "back 1"
out="$("$BIN" ctl "$SOCK" seek +100ms)"
expect "$out" '"position_ms":1133.333' "relative seek"
out="$("$BIN" ctl "$SOCK" seek 50%)"
expect "$out" '"position_ms":1000.000' "percent seek"
out="$("$BIN" ctl "$SOCK" speed 2.5)"
expect "$out" '"speed":2.5' "speed set"
out="$("$BIN" ctl "$SOCK" loop toggle)"
expect "$out" '"loop":true' "loop toggle"
out="$("$BIN" ctl "$SOCK" zoom actual)"
expect "$out" '"zoom":"actual"' "zoom actual"
out="$("$BIN" ctl "$SOCK" frame "$OUT/session_frame.png")"
expect "$out" '"ok":true' "ctl frame"
[[ -s "$OUT/session_frame.png" ]] || fail "ctl frame file"
out="$("$BIN" ctl "$SOCK" play)"
expect "$out" '"playing":true' "play"
sleep 0.25
out="$("$BIN" ctl "$SOCK" pause)"
expect "$out" '"playing":false' "pause"
POS="$(printf '%s' "$out" | sed -n 's/.*"position_ms":\([0-9.]*\),"position_ns".*/\1/p')"
[[ -n "$POS" ]] || fail "position after play"
awk -v p="$POS" 'BEGIN { exit !(p > 1000.0) }' || fail "position did not advance while playing (got $POS)"
out="$("$BIN" ctl "$SOCK" help)"
expect "$out" '"commands"' "ctl help"
if out="$("$BIN" ctl "$SOCK" bogus)"; then
  fail "ctl unknown command should exit nonzero"
fi
expect "$out" '"ok":false' "unknown command error"
out="$("$BIN" ctl "$SOCK" quit)"
expect "$out" '"quitting":true' "ctl quit"
wait "$PID" || true
trap - EXIT
[[ ! -e "$SOCK" ]] || fail "socket not cleaned up"
expect "$(cat "$OUT/headless.jsonl")" '"event":"ready"' "ready event"
expect "$(cat "$OUT/headless.jsonl")" '"event":"closed"' "closed event"

echo "== start-at and eof"
out="$("$BIN" play "$MEDIA/clip.mp4" --headless --paused --start-at f30 --once --no-socket)"
expect "$out" '"position_ms":1000.000' "start-at frame 30"
expect "$out" '"frame_index":30' "start-at index"
out="$("$BIN" play "$MEDIA/clip.mp4" --headless --paused --start-at 50% --once --no-socket)"
expect "$out" '"position_ms":1000.000' "start-at percent"
out="$("$BIN" play "$MEDIA/clip.mp4" --headless --once --no-socket)"
expect "$out" '"event":"ready"' "headless once"
expect "$out" '"ttff_commit_ms":' "headless timing"
out="$("$BIN" play "$MEDIA/clip.mp4" --headless --events --no-socket)"
expect "$out" '"event":"eof"' "eof event"
expect "$out" '"event":"closed"' "closed after eof"
out="$("$BIN" image "$MEDIA/still.png" --headless --once --no-socket)"
expect "$out" '"kind":"image"' "image once"

echo "== loop playback (headless, auto exit)"
out="$("$BIN" play "$MEDIA/clip.mp4" --headless --loop --events --no-socket --auto-exit-ms 500 --speed 4)"
expect "$out" '"event":"ready"' "loop ready"
expect "$out" '"event":"closed"' "loop auto exit"

VDISPLAY=0
if command -v hyprctl >/dev/null 2>&1 && hyprctl version >/dev/null 2>&1; then
  VDISPLAY=1
else
  echo "== skipping window tests (no Hyprland/hyprctl; use a Wayland session for window coverage)"
fi

if [[ $VDISPLAY == 1 ]]; then
  echo "== window session on virtual monitor"
  USER_WS_BEFORE="$(hyprctl activeworkspace -j 2>/dev/null | grep '"name"' | head -1 || true)"
  "$ROOT/scripts/vdisplay.sh" start >&2
  trap '"$ROOT/scripts/vdisplay.sh" stop >/dev/null 2>&1 || true; kill "${PID:-0}" 2>/dev/null || true' EXIT
  SOCK="$SOCK_DIR/window.sock"
  rm -f "$SOCK" "$OUT/window.jsonl"
  "$BIN" play "$MEDIA/clip.mp4" --paused --size 640x360 --socket "$SOCK" --events \
    > "$OUT/window.jsonl" 2>"$OUT/window.err" &
  PID=$!
  wait_for_socket "$SOCK"
  # Wait for presentation feedback from the compositor.
  tries=0
  while ! grep -q '"event":"presented"' "$OUT/window.jsonl" && [[ $tries -lt 100 ]]; do
    sleep 0.02
    tries=$((tries + 1))
  done
  grep -q '"event":"presented"' "$OUT/window.jsonl" || fail "no presentation feedback on virtual monitor"
  out="$("$BIN" ctl "$SOCK" state)"
  expect "$out" '"open":true' "window open"
  expect "$out" '"width":640' "window width"
  expect "$out" '"ttff_presented_ms":' "presented timing recorded"
  out="$("$BIN" ctl "$SOCK" settings open)"
  expect "$out" '"ok":true' "ctl settings open"
  out="$("$BIN" ctl "$SOCK" ui_scale 0.85)"
  expect "$out" '"ui_scale":0.85' "ctl ui_scale in window"
  out="$("$BIN" ctl "$SOCK" settings close)"
  expect "$out" '"ok":true' "ctl settings close"
  if command -v jq >/dev/null 2>&1; then
    mon="$(hyprctl clients -j 2>/dev/null | jq -r --argjson pid "$PID" '.[] | select(.class == "bloodplayer" and .pid == $pid) | .workspace.name' | head -1)"
    [[ "$mon" == "bp-agent" ]] || fail "bloodplayer window not routed to virtual workspace (got: $mon)"
  fi
  out="$("$BIN" ctl "$SOCK" resize 480x270)"
  expect "$out" '"width":480' "ctl resize"
  out="$("$BIN" ctl "$SOCK" fullscreen on)"
  expect "$out" '"fullscreen":true' "fullscreen on"
  out="$("$BIN" ctl "$SOCK" fullscreen off)"
  expect "$out" '"fullscreen":false' "fullscreen off"
  out="$("$BIN" ctl "$SOCK" quit)"
  expect "$out" '"quitting":true' "window quit"
  wait "$PID" || true
  PID=""
  sleep 0.1
  USER_WS_AFTER="$(hyprctl activeworkspace -j 2>/dev/null | grep '"name"' | head -1 || true)"
  [[ "$USER_WS_BEFORE" == "$USER_WS_AFTER" ]] || fail "user's active workspace changed during window test"

  echo "== image window and --once on virtual monitor"
  out="$("$ROOT/scripts/vdisplay.sh" run -- "$BIN" play "$MEDIA/still.png" --once --no-socket)"
  expect "$out" '"ok":true' "image --once"
  expect "$out" '"kind":"image"' "image once kind"
  expect "$out" '"ttff_presented_ms":' "image presented timing"
  [[ "$out" != *'"ttff_presented_ms":null'* ]] || fail "image presented timing missing"
  out="$("$ROOT/scripts/vdisplay.sh" run -- "$BIN" play "$MEDIA/clip.mp4" --once --no-socket)"
  expect "$out" '"ok":true' "video --once"
  [[ "$out" != *'"ttff_presented_ms":null'* ]] || fail "video presented timing missing"
  if [[ -x "$ROOT/target/bloodplayer-full" && -f "$MEDIA/audio.mp3" ]]; then
    out="$("$ROOT/scripts/vdisplay.sh" run -- "$ROOT/target/bloodplayer-full" play "$MEDIA/audio.mp3" --once --no-socket --no-audio --present dmabuf)"
    expect "$out" '"ok":true' "audio-only window --once dmabuf (full)"
    expect "$out" '"kind":"audio"' "audio-only window kind"
    [[ "$out" != *'"ttff_presented_ms":null'* ]] || fail "audio-only presented timing missing"
  fi
  echo "== GPU dmabuf presentation on virtual monitor"
  out="$("$ROOT/scripts/vdisplay.sh" run -- "$BIN" play "$MEDIA/clip.mp4" --once --no-socket --present dmabuf)"
  expect "$out" '"ok":true' "dmabuf --once"
  expect "$out" '"present":"dmabuf"' "dmabuf present mode"
  [[ "$out" != *'"ttff_presented_ms":null'* ]] || fail "dmabuf presented timing missing"
  out="$("$ROOT/scripts/vdisplay.sh" run -- "$BIN" play "$MEDIA/clip.mp4" --once --no-socket --present dmabuf --hw vaapi)"
  expect "$out" '"ok":true' "dmabuf + vaapi --once"
  expect "$out" '"present":"dmabuf"' "dmabuf hw present mode"
  # Regression: opening the full-window context menu while playing on dmabuf (the overlay
  # buffer height must be computed after the context state is published).
  SOCK="$SOCK_DIR/dmabuf_ctx.sock"
  rm -f "$SOCK"
  BLOODPLAYER_CONFIG="$OUT/dmabuf-ctx.conf" "$BIN" play "$MEDIA/clip.mp4" --paused --present dmabuf \
    --size 640x360 --no-audio --socket "$SOCK" > "$OUT/dmabuf_ctx.jsonl" 2>"$OUT/dmabuf_ctx.err" &
  PID=$!
  wait_for_socket "$SOCK"
  out="$("$BIN" ctl "$SOCK" context 320 180)"
  expect "$out" '"ok":true' "dmabuf context menu open"
  sleep 0.1
  out="$("$BIN" ctl "$SOCK" context close)"
  expect "$out" '"ok":true' "dmabuf context menu close"
  out="$("$BIN" ctl "$SOCK" quit)"
  wait "$PID" || true
  PID=""
  "$ROOT/scripts/vdisplay.sh" stop >/dev/null 2>&1 || true
  trap - EXIT

  echo "== bench"
  out="$("$ROOT/scripts/bloodplayer" bench "$MEDIA/clip.mp4" --repeat 1 --warm 1 --size 640x360)"
  expect "$out" '"ok":true' "bench ok"
  expect "$out" '"cold":{"runs":[{' "bench cold runs"
  expect "$out" '"ttff_commit_ms":{"min_ms":' "bench summary"
  expect "$out" '"warm":{"runs":[{' "bench warm runs"
fi

echo "SMOKE OK"
