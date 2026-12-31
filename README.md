# Plasma

**A media player written in [Blood](https://github.com/anomalyco/blood).**

Plasma is a native Wayland video/audio player and image displayer built to be driven entirely
by agents and optimised for time to first frame (TTFF).  The binary, package and config
identifiers remain `bloodplayer` (so it does not collide with KDE Plasma's names); `Plasma` is
the project's display name and tagline.

- **Minimal dependencies.** Runtime deps are Wayland client, the C runtime, zlib, libdav1d,
  libffi, and OpenSSL (only pulled in by the static FFmpeg for HTTPS/TLS network
  streams).  Video decoding, subtitle extraction and scaling come from a minimal static FFmpeg
  (only the decoders and demuxers we use, linked into the binary), so there is no system FFmpeg
  shared-library closure and no toolkit, GL, font or compositor library startup cost.
- **Two builds, like Linux VLC plus a bundled fallback.** `target/bloodplayer` (default) is
  self-contained: minimal static FFmpeg bundled into the binary, no FFmpeg install needed,
  built for lowest TTFF. `target/bloodplayer-full` (`scripts/bloodplayer build-full`,
  `run-full`, or `BLOODPLAYER_FLAVOR=full`) links the **system FFmpeg** shared libraries instead
  — the way distro VLC packages work on Linux — so it inherits every container, codec and
  protocol the system FFmpeg was built with (AVI/FLV/WMV, MP3/FLAC/WAV/OGG, etc.). The full
  binary is ~1 MB plus the system libs; the core is ~13 MB with no FFmpeg runtime dependency.
- **Audio-only playback.** MP3, AAC/M4A, FLAC, WAV, Ogg and any other audio-only file the
  active FFmpeg backend can demux plays with a synthetic background frame, so the same
  timeline, play fluid, volume flyout, wheel, playlist, subtitles and control protocol work
  unchanged; controls stay visible while audio plays. Embedded cover art (`attached_pic`, e.g.
  MP3/FLAC album art) is decoded and shown as the fitted backdrop; without art a deep-ink
  backdrop with a faint wine-red glow is used. Audio files stay `"kind":"audio"` even when
  they carry cover art.
- **Native Wayland.** xdg-shell toplevel with wl_shm buffers, keyboard input and optional
  `wp_presentation` feedback for true presented-frame timing.  No X11 compatibility layer.
- **Video, images and network streams on one path.** H.264, HEVC, VP8, VP9, AV1 (dav1d),
  MPEG-4/2 video; MP4/MOV, Matroska/WebM, MPEG-TS; PNG, JPEG, WebP, BMP, TIFF, GIF and APNG
  stills/animations.  Local files or `http://`, `https://` and HLS (`.m3u8`) URLs; dropped
  network reads reconnect and resume at the last displayed frame, and `state.recoveries`
  counts player-level reopen recoveries.
- **Audio playback.** AAC, MP3, Opus, Vorbis, FLAC, ALAC, AC-3/E-AC-3, DTS and PCM decoded by
  the same minimal FFmpeg and streamed through PipeWire/PulseAudio (`libpulse-simple.so.0` is
  dlopen'ed at runtime, so there is no extra link dependency). The audible audio clock drives
  video frame scheduling for A/V sync; audio starts with playback (never while paused, or for
  `--once`/`probe`/`frame`/`bench`), and pause/seek/speed/loop keep it aligned. Multi-track
  files expose every audio track (`audio_track <n|next|prev>`); volume goes to **200%** (above
  100% boosts with clipping); non-1x speeds are **pitch-preserving** by default via a built-in
  WSOLA time-stretcher (`--no-pitch` switches back to resampling/pitch-shift). If the server,
  library or stream is unavailable the video keeps playing silently and `state.audio.error`
  says why. `--volume 0..2`, `ctl volume <x>` and `--no-audio` control it.
- **Subtitles.** Sidecar SRT/WebVTT files are auto-detected next to the media (or chosen with
  `--sub FILE`); embedded SubRip/ASS/SSA/WebVTT and MP4 timed-text tracks are decoded/extracted
  too (`sub embedded N`). Plain text cues render in the Anton ink style on a rough subtitle
  plate above the controls. In the full build, `.ass`/`.ssa` sidecars and embedded ASS/SSA
  tracks are rendered with **libass** (colours, fonts, outlines, styles, positioning; optional
  libass link if installed when `build-full` runs). Bitmap subtitle rects (PGS/VobSub/DVB) are
  composited into a scaled RGBA layer for both builds. `ctl sub_scale <0.5..2.5>` and
  `ctl sub_pos <0..100>` resize/raise subtitles; `--no-subs` disables them; `ctl sub
  <on|off|next|path|embedded N>`, the `c` key and the context menu cycle them.
- **Playlists, repeat/shuffle, chapters.** Pass extra paths or `--queue PATH` / `--playlist
  FILE` (one path per line, `.m3u` comments ignored); the playlist auto-advances at EOF, and
  `ctl playlist`, `ctl queue PATH`, `ctl track <n|next|prev>`, the `n`/`b` keys or the context
  menu switch entries without restarting the process (window, socket and settings stay alive).
  `ctl repeat off|one|all|toggle` (repeat-all wraps at EOF; `loop on` remains repeat-one) and
  `ctl shuffle on|off|toggle` (random non-repeating next at EOF) control queue behaviour.
  Container chapters are exposed in state (`chapters.items/current`) and navigable with
  `ctl chapter <n|next|prev>` or PageUp/PageDown.
- **Desktop-grade controls.** Mouse wheel adjusts volume (±5% per notch, up to 200%,
  shift+wheel seeks ±5 s; horizontal wheel seeks too), right-click opens a compact ink context
  menu (play/pause, mute, next track, subtitles, fullscreen, settings), dragging a media file
  onto the window opens it (Wayland `wl_data_device_manager` `text/uri-list`), and in fullscreen
  the controller still auto-hides after pointer inactivity.
- **On-screen controls in the blood-lang.org ink style.** Not just the palette (`#0a0a0c` ink,
  `#f4f1ea` paper, `#e0201e` blood red): the typeface is the site's **Anton** (SIL OFL), baked
  into anti-aliased alpha-mask glyphs at build time (`src/linux/bp_ui_glyphs.h`) so there is no
  font library or font file at runtime; the play/pause button is a **living blood-fluid drop**
  styled after the site's WebGL finale fluid — a glossy ruby metaball blob with wine-dark
  shadows, bright blood-red rim light, a wet paper-coloured specular streak, granular
  particle sparkle, floating shaded droplets and ember dust — the play/pause glyph is punched
  out of the liquid as a real hole showing the bar/video behind, with a dark wet bevel around
  the cut: hover to wake it, click/press to splash, hold and drag to pull/stretch it, release
  to let it spring back.  The timeline scrubber is a **glossy liquid blood stream**: a dark
  wine glass groove filled by undulating ruby liquid with a wet paper specular streak, grain
  sparkles, little glossy beads clinging to the edges and a small glossy blood-drop handle.
  The main bar carries an ink-stamp speaker/mute button whose glossy blood **volume slider**
  pops up **vertically above it** only while the speaker icon is hovered (or the flyout is
  being used), so no horizontal bar space is wasted on it.  No UI toolkit — glyphs, fluid,
  drops, context menu and ink-stamp edges are rasterized in software (blended into the shm
  buffer, or uploaded as a premultiplied RGBA strip in GPU mode).  Controls default to 70% of
  the original size and are resizable in-app.
- **Settings page + config file.** Click the sliders stamp (far right of the bar) to open the
  ink-style settings panel: **UI SIZE** (50–150%), **VOLUME** (0–200%), **AUTO-HIDE**
  (0.5–10 s), **SCALER** (CUBIC/BILINEAR), **ZOOM** default (FIT/FILL/ACTUAL), **SUB SIZE**
  (50–250%), **SUB POS** (0–100), **AUDIO LANG** (ANY/ENG/JPN/…) and **SUB LANG**
  (AUTO/OFF/ANY/ENG/JPN/…).  Audio on/off is intentionally not a setting there — use the
  speaker/mute control (or `--no-audio` for silent/benchmark runs).  Every change applies live
  and is saved immediately to
  `~/.config/bloodplayer/config` (or `$XDG_CONFIG_HOME/bloodplayer/config`,
  `$BLOODPLAYER_CONFIG`, or `--config PATH`); the main bar also has its own volume slider and
  mute button.  The same settings can be driven through the control socket (`ui_scale`,
  `volume`, `mute`, `auto_hide`, `audio`, `settings open|close`).
- **Hardware decoding, platform autodetect.** VAAPI (AMD/Intel) and NVIDIA NVDEC through CUDA
  (`--hw auto` detects the GPU driving the connected display: NVIDIA → NVDEC, AMD/Intel → VAAPI;
  `--hw vaapi`, `--hw nvdec`/`cuda`, `--hw none` override). H.264, HEVC, VP8, VP9, MPEG-2/4 and
  MJPEG with automatic software fallback. Off by default on the shm path because hardware
  init adds 14–160 ms to the first frame; `--present dmabuf` defaults to `--hw auto`.
- **GPU / zero-copy presentation.** Optional `--present dmabuf` (alias `--gpu`) renders the
  video (YUV→RGB, scaling) and the control bar with EGL/GLES3 into a dmabuf wl_buffer committed
  through `linux-dmabuf`, so the compositor scans out a GPU buffer with no wl_shm copy. The GPU
  scaler is authored in Blood (`src/scaler.blood`) and handed to C as GLSL: default **cubic**
  (Catmull-Rom 4x4 bicubic for Y/U/V/RGBA) with a 4x4 stratified prefilter when downscaling by
  more than 2x (kills shimmer on 4K to small-window); `bilinear` is the cheaper fast path.
  Switch live with `ctl scaler bilinear|cubic|toggle`, `--scaler`, or config `scaler=`;
  changing it rebuilds the shader at runtime. NVDEC
  frames are copied GPU-to-GPU into CUDA-registered GL textures (CUDA↔GL interop); VAAPI frames
  are mapped to DRM_PRIME and imported as NV12 dmabuf textures when the presentation GPU can
  import them. Either way there is no CPU pixel copy — `zero_copy:true` (verified on this hybrid
  box with Hyprland on NVIDIA + NVDEC via CUDA-GL). If a hardware frame cannot be shared with
  the presentation GPU, it falls back to download + GPU upload. EGL/GLES/GBM/libcuda are loaded
  lazily only when needed, so the default shm path keeps its startup cost.
- **Smooth high-speed playback.** Default `--threads auto` decodes frame 0 single-threaded
  (fast TTFF), then switches to a frame-threaded decoder for playback frames. A 60 fps
  1600×900 24 Mbps clip plays at 4x (240 fps) with zero dropped frames on a 480 Hz output.
- **Agent-first.** Every command prints one JSON line; a running player is controlled through
  a Unix socket with informational JSON replies; `probe`, `frame`, `bench` and `--once` cover
  inspection, deterministic frame dumps and TTFF measurement without touching a GUI.
- **Off-screen testing.** `scripts/vdisplay.sh` routes `bloodplayer` windows to a silent
  headless monitor in Hyprland so tests never appear on (or disturb) your desktop.

See [docs/TTFF.md](docs/TTFF.md) for measured startup numbers and the optimisation log.

## Quick start

```sh
./scripts/bloodplayer setup          # Blood 0.0.23 toolchain + minimal static FFmpeg (nasm optional)
./scripts/bloodplayer build          # -> target/bloodplayer (bundled minimal static FFmpeg)
./scripts/bloodplayer build-full     # -> target/bloodplayer-full (links system FFmpeg, plays anything it can)

# Display a video or image on your real Wayland desktop
./scripts/bloodplayer run play clip.mp4
./scripts/bloodplayer run-full play song.mp3          # system-FFmpeg full flavour (AVI/FLV/MP3/FLAC/...)
BLOODPLAYER_FLAVOR=full ./scripts/bloodplayer run play clip.avi
./scripts/bloodplayer run play clip.mp4 --hw vaapi   # use hardware decoding
./scripts/bloodplayer run play clip.mp4 --present dmabuf   # GPU + dmabuf, auto NVDEC/VAAPI zero-copy
./scripts/bloodplayer run play clip.mp4 --hw nvdec        # force NVIDIA NVDEC
./scripts/bloodplayer run image photo.png

# ...or off-screen on Hyprland's headless virtual monitor (recommended for agents/tests)
./scripts/bloodplayer vrun play clip.mp4 --paused --socket /tmp/bp.sock

# Drive it from another shell
./scripts/bloodplayer ctl /tmp/bp.sock state
./scripts/bloodplayer ctl /tmp/bp.sock seek 1.5s
./scripts/bloodplayer ctl /tmp/bp.sock step 3
./scripts/bloodplayer ctl /tmp/bp.sock frame shot.png
./scripts/bloodplayer ctl /tmp/bp.sock quit

# Non-interactive helpers
./scripts/bloodplayer probe clip.mp4
./scripts/bloodplayer frame clip.mp4 --at 1.0 --out frame.png
./scripts/bloodplayer bench clip.mp4 --repeat 5 --warm 2
```

`play`/`image` open a window, play video or audio-only media (images display statically), listen on a control socket
and print a `ready` JSON line containing the socket path, media metadata, state and TTFF
breakdown.  Add `--events` for JSONL `presented`/`eof`/`closed` lines, `--once` to wait for the
first compositor presentation feedback and exit, or `--headless` for decode-only sessions.

### Controls

On screen (mouse): the play button is a floating glossy blood-fluid drop, with the play
triangle / pause bars cut out as holes in the blood (the bar or video shows through). Pressing
it does not resize anything on the click frame: a soft, viscous volume-pulse spring makes
the blob swell gently to a peak around 0.3–0.5 s and relax over ~1 s while 12 splash beads are
emitted one by one over ~0.25 s, each growing from a tiny bead as it leaves the surface. A short click (under 350 ms, no drag)
toggles play/pause when released. Holding it longer than 350 ms or dragging pulls the blob
toward the pointer — a
stretchy blood neck follows, satellite droplets orbit tighter and the drop leans/wobbles — and
releasing springs it back with a jelly-like settle without toggling playback. Hovering wakes
it up with a slow wobble, drifting droplets and twinkling ember dust; while paused, UI-only
animation frames (~50 fps) run only while it is awake and stop when it settles. Clicking
anywhere else on the video toggles playback.
Drag the liquid timeline to scrub (pauses while dragging, resumes if it was playing); click
the speed stamp to open the speed list (`0.25x, 0.5x, 0.75x, 1x, 1.5x, 2x, 4x`) and click an
entry to switch to it (Esc, clicking elsewhere or leaving the window closes the list).  Click
the sliders stamp at the far right to open the settings panel:

| Setting | Range | Notes |
| --- | --- | --- |
| UI SIZE | 50%–150% (5% steps) | Scales the whole control bar, menu and settings panel live; default 70%. |
| VOLUME | 0%–200% (5% steps) | Applies live to the running audio stream; above 100% boosts with clipping. |
| AUTO-HIDE | 0.5–10.0 s (0.5 s steps) | How long controls linger after pointer activity while playing; default 2.5 s. |
| SCALER | CUBIC / BILINEAR | GPU dmabuf scaler quality (Blood-authored GLSL); default cubic. |
| ZOOM | FIT / FILL / ACTUAL | Default zoom for new sessions and applies immediately to the current one. |
| SUB SIZE | 50%–250% (10% steps) | Subtitle text/bitmap scale; saved for future sessions. |
| SUB POS | 0–100 (10 steps) | Raises subtitles above the controls; saved for future sessions. |
| AUDIO LANG | ANY / ENG / JPN / SPA / FRE / GER / ITA / POR / RUS / KOR / CHI | Preferred audio track language; selects the matching track now and on future opens (falls back to the best track). |
| SUB LANG | AUTO / OFF / ANY / ENG / JPN / … | Subtitle preference: AUTO loads a sidecar, OFF disables, ANY prefers embedded then sidecar, a language prefers the matching embedded track then sidecar. |

Use `-` / `+` on each row; `SAVED` lights up after the change has been
written to the config file.  **CLOSE**, Esc, the settings stamp, or a click outside the panel
closes it (clicking inside the panel never toggles playback).

**Main-bar audio controls.** On the main control bar (left of the speed stamp) there is a
speaker ink-stamp **mute** button, with the duration readout sitting directly next to it — no
horizontal space is reserved for a volume slider.  Hovering the speaker pops up a narrow
ink-stamp **volume flyout vertically above it**, shaped like a little blood vial: a dark-wine
glass tube filled from the bottom with glossy ruby liquid (specular streak, grain glints,
glossy drop handle at the level; the liquid dims when muted).  Moving the pointer up onto the
flyout keeps it open so you can click or drag it vertically; once open it has a padded hover
margin around the flyout + speaker (roughly 14 px at 720p, scaling with UI size), so it only
hides after the pointer moves a bit farther away or onto another control.  Click the speaker
to mute/unmute (red stamp with a slash when muted; sound arcs grow with volume otherwise).
Click or drag in the flyout to set **0–200%** in 1% steps (top = 200%, bottom = 0%; a tiny
paper notch marks the 100% unity line, above it is boost); dragging above 0 unmutes.  Both
apply live to playing audio; the volume is saved when the drag ends and mute is saved
immediately, and both stay in sync with the settings page and config file.

**Wheel, context menu, drag-and-drop.** The mouse wheel changes volume by 5% per notch; hold
Shift (or use a horizontal wheel) to seek ±5 s.  Right-click anywhere for a compact context
menu (Play/Pause, Mute, Next Track, Audio Track, Subtitles, Fullscreen, Settings); Esc or a
click outside closes it.  Dropping a media file onto the window appends it to the playlist
and opens it.  Zoom modes are `fit` (aspect-preserving), `fill` (stretch to window) and
`actual` (1:1); `z` cycles them (`ctl zoom fit|fill|actual`).

While playing, the controls fade out `auto_hide_ms` after the pointer stops moving and
reappear on pointer activity (in fullscreen the controller auto-hides the same way and the
pointer hides while the controller is gone); while paused or while a menu/settings panel is
open they stay visible.  Still images show no control bar.

### Config file

Settings live in `--config PATH`, else `$BLOODPLAYER_CONFIG`, else
`$XDG_CONFIG_HOME/bloodplayer/config`, else `~/.config/bloodplayer/config`:

```ini
# bloodplayer settings (edited by the in-window settings page)
ui_scale=0.70
volume=1.00
auto_hide_ms=2500
audio=1
muted=0
scaler=cubic
zoom=fit
audio_lang=any
sub_lang=auto
sub_scale=1.00
sub_pos=0.00
```

`ui_scale` is the control-size factor (0.5–1.5; 0.70 = 70% of the original controls, 1.00 =
original), `volume` is 0.0–2.0 (above 1.0 boosts), `muted` is the main-bar mute toggle,
`scaler` is `cubic` (default) or `bilinear` for the GPU presenter path, `zoom` is the default
`fit`/`fill`/`actual` mode, `audio_lang`/`sub_lang` are language preferences, and
`sub_scale`/`sub_pos` control subtitle size/raise. CLI `--zoom` overrides the saved default
for one session; switching zoom via the settings panel/`ctl zoom` saves the default.
Invalid or unknown keys are ignored and missing files use defaults.  The settings panel, the
main-bar mute/volume controls, wheel volume and the `ui_scale` / `volume` / `mute` /
`auto_hide` / `audio` / `scaler` / `zoom` / `audio_lang` / `sub_lang` / `sub_scale` /
`sub_pos` control commands write the whole file on change (creating the directory
if needed; volume slider drags save on release).  `--volume` (values > 0 unmute for that
session), `--no-audio`, `--speed` and `--no-pitch` are per-session overrides and do not
rewrite the file.

While the window is focused:

| Key | Action |
| --- | --- |
| Space | play / pause |
| Left / Right | seek -5 s / +5 s |
| `,` / `.` | step one frame back / forward |
| Home / End | jump to start / end |
| `f` | toggle fullscreen |
| `1` / `0` | fit window / actual pixels |
| `z` | cycle zoom fit → fill → actual |
| `r` | restart from the beginning |
| `n` / `b` | next / previous playlist track |
| `a` | next audio track |
| `c` | cycle subtitles (off → sidecar → embedded tracks) |
| PageUp / PageDown | previous / next chapter |
| `m` | mute / unmute |
| `[` / `]` | volume -5% / +5% (up to 200%) |
| `q` / Esc | quit (Esc closes menus/fullscreen first) |

### GPU / dmabuf presentation

`--present dmabuf` (or `--gpu`) selects the EGL/GLES3 presenter:

1. It probes DRM render nodes and picks one that can export dmabufs accepted by the compositor
   (on a hybrid AMD+NVIDIA machine where Hyprland renders on NVIDIA, it picks the NVIDIA node;
   override with `BLOODPLAYER_GPU_DEVICE=/dev/dri/renderD129`).
2. Decoded frames are sampled as YUV textures in a shader that converts to RGB, scales into the
   letterboxed video rect and composites the premultiplied RGBA control strip.
3. The result is rendered into a GL texture exported with `eglExportDMABUFImageMESA` and
   committed as a `linux-dmabuf` wl_buffer (`glFinish` before commit; four output slots ring).
4. With hardware decode, NVDEC/CUDA frames are copied GPU-to-GPU into CUDA-registered GL
   textures (CUDA↔GL interop, zero CPU copy); VAAPI frames are mapped via
   `AV_PIX_FMT_DRM_PRIME` and their R8/GR88 layers imported as EGLImages when the GPU supports
   importing them. Otherwise frames are downloaded to NV12 and uploaded. `state.zero_copy` and
   `media.hw_api` tell you which path was used.

`--present dmabuf` without an explicit `--hw` defaults to `--hw auto` (NVDEC on NVIDIA, VAAPI on
AMD/Intel). This path is opt-in because GPU initialization adds ~85–170 ms to first frame on this
machine (`--once` commit ~103 ms with software decode, ~175 ms with autodetected NVDEC/CUDA, vs
~9–18 ms on shm). Once running, per-frame latency at 1600×900 on a 480 Hz output is comparable
to shm (dmabuf software ~0.56 ms/frame, dmabuf NVDEC zero-copy ~0.72 ms/frame, shm ~0.26 ms)
and all keep 4x (240 fps) at zero dropped frames. Default `--present shm` keeps TTFF at its
measured minimum.

### Audio

Audio is enabled by default for media with an audio stream and follows the playback state:
paused windows are silent until play; resume, seek, loop, timeline scrubs and speed changes
restart the audio stream at the displayed video frame so it stays in sync. The output goes to
the default PipeWire/PulseAudio sink; set `BLOODPLAYER_AUDIO_SINK=<sink>` to choose a sink by
name, or use `PULSE_SERVER` / `PULSE_SINK` as usual. Use `--no-audio` (or `--volume 0`) for
silent runs and benchmarks. By default non-1x speeds are **pitch-preserving**: decoded audio
is resampled to 48 kHz at its original pitch and passed through a built-in streaming WSOLA
time-stretcher (10 ms synthesis hops, ±10 ms similarity search), so speech and music stay at
the original pitch while the audible clock still advances at the playback speed.
`--no-pitch` (or `ctl pitch off`) selects the old resampling path that shifts pitch with
speed. Volume accepts 0.0–2.0 (`ctl volume 1.5`, `--volume 1.5`, settings page up to 200%);
values above 1.0 apply gain and clip at S16 limits. Files with several audio streams expose
`audio_tracks` / `audio_track` in state and switch live with `ctl audio_track <n|next|prev>`.
The audio position is exposed as `state.audio.position_ms`. `tests/smoke.sh` plays to a
temporary null sink, never to speakers.

### Hardware decoding

`--hw auto` picks the platform API for the GPU driving the connected display: NVIDIA → NVDEC
(`libnvcuvid`/CUDA driver, loaded dynamically), AMD/Intel → VAAPI. `--hw vaapi`, `--hw nvdec`
(alias `--hw cuda`) and `--hw none` override it; failed hardware init/first decode falls back to
software. The default is `--hw none` on the `shm` path (lowest TTFF); selecting
`--present dmabuf` without an explicit `--hw` defaults to `--hw auto` so the GPU pipeline is
used end to end. `BLOODPLAYER_HW_BACKEND=vaapi|nvdec|none`, `BLOODPLAYER_VAAPI_DEVICE`,
`BLOODPLAYER_CUDA_DEVICE=0` and `BLOODPLAYER_GPU_DEVICE` override detection.
`--threads auto` (the default) uses the fast single-thread decoder for the first frame and
switches to frame-threaded decoding before playback frames, resetting the cadence for that one
transition; `--threads single` keeps one thread throughout (lowest decode cost for easy clips,
but cannot sustain 240 fps on 24 Mbps 900p H.264), `--threads frame` uses frame threads from
frame 0 (higher TTFF, full throughput immediately), `--threads slice` uses slice threads.
State reports `media.hw`, `media.hw_api` (`"vaapi"`, `"nvdec"` or `"software"`) and
`zero_copy`; `frame` and `bench` accept the same `--hw` flag. NVDEC init costs ~120–150 ms
(first frame on `--present dmabuf` defaulting to NVDEC on NVIDIA commits in ~175 ms); VAAPI
init is ~15 ms. AV1 currently falls back to libdav1d software on this setup.

## Build and test

```sh
./scripts/bloodplayer check          # Blood typecheck + lint (0 findings)
./scripts/bloodplayer test           # Blood unit tests
./tests/smoke.sh                     # end-to-end CLI/control/window/bench smoke test
./scripts/bloodplayer build-full     # optional: system-FFmpeg full build (the VLC Linux model)
```

`scripts/package.sh` produces release artifacts under `dist/`: a source tarball, a binary
tarball (core + full when system FFmpeg is available) with desktop entry, SVG icon, man page,
`install.sh`, license/notice files and `licenses/`, plus `SHA256SUMS`.  The project is MIT
licensed (`LICENSE`); third-party notices are in `THIRD-PARTY-NOTICES.md`, with full texts in
`licenses/` and the FFmpeg source/relinking offer in `licenses/FFMPEG-SOURCE-OFFER.md`.

```sh
./scripts/package.sh                 # build + dist/*.tar.gz + SHA256SUMS
./scripts/package.sh --no-build      # package existing target binaries
./scripts/package.sh --source-only   # source tarball only
```

To install a binary tarball system-wide (default prefix `/usr/local`, honours `PREFIX` and
`DESTDIR`): unpack it and run `sudo ./install.sh`.  It installs `bloodplayer` (and
`bloodplayer-full` if present), the desktop file, scalable icon, man page and documentation.
A GitHub Actions workflow (`.github/workflows/ci.yml`) runs build/check/tests/packaging in an
Arch Linux container.

`build-full` copies the Blood manifest and host sources into `target/sysws`, drops the
vendored FFmpeg include path, and builds against the system `libavformat`/`libavcodec`/… so the
full binary automatically has every demuxer, decoder and protocol the installed FFmpeg
provides. It needs FFmpeg development headers (`pkg-config libavformat libavcodec libswscale
libswresample libavutil`). `run-full`/`vrun-full` and `BLOODPLAYER_FLAVOR=full` select it;
the core build remains the TTFF-optimised default. `tests/smoke.sh` builds and exercises the
full flavour too when system FFmpeg development files are present.

`scripts/vdisplay.sh start|stop|status|run -- CMD...` manages the off-screen Hyprland monitor.
`run` creates `BP-VIRTUAL` (2560x1600@60 headless by default; override with `BLOODPLAYER_VMODE`), binds workspace `bp-agent` to it, adds a
runtime window rule (`class ^bloodplayer$ -> bp-agent silent, no_focus, no_anim, float`) and
sets that workspace active on the virtual monitor only.  It removes the rule and output when the
command exits and never changes the active workspace on your physical monitor.  Without
Hyprland, `scripts/bloodplayer vrun` simply runs the player normally; use `--headless` for
display-free checks.

Build dependencies: `clang` 19+ (C23), `gcc`/`make`, `curl`, `pkg-config`, `zlib` headers,
`dav1d` headers, `libva`/`libva-drm` headers, OpenSSL headers (for FFmpeg's
HTTPS/TLS support), Wayland client + wayland-protocols headers; for `build-full` also the
system FFmpeg development files (`libavformat`, `libavcodec`, `libswscale`, `libswresample`,
`libavutil`). `nasm` is optional but
recommended (x86 assembly in FFmpeg; rerun `scripts/setup-ffmpeg.sh --force` after installing
it).  Audio needs no build dependency: `libpulse-simple.so.0` (shipped by PipeWire/PulseAudio)
is loaded at runtime.  `ffmpeg` CLI and `jq` are only needed by the dev/test scripts (the HTTP
test server is the test-only C helper `tests/http_serve.c`).  Tests isolate settings with
`BLOODPLAYER_CONFIG` in `target/test-out/` so they never touch your real config file.

## Layout

```
src/                      Blood code (CLI, state machine, control protocol, JSON, bench)
  host.blood              extern service Host: the only FFI boundary
  session.blood           playback session loop, commands, keys, events, track/subtitle switching
  playlist.blood          playlist/M3U loading and sidecar path helpers
  config.blood            settings struct, config load/parse/save (~/.config/bloodplayer/config)
  options.blood           CLI flag parsing
  media.blood             metadata, audio-track/subtitle labels and decode wrappers
  scaler.blood            GPU quality-scaler policy + GLSL shader source (bilinear/cubic)
  util.blood              time/size parsing, JSON/ms formatting
  bench.blood             TTFF benchmark harness (cold spawned + warm in-process runs)
  cli/main.blood          command dispatch
src/linux/                native host
  bp_window.c             Wayland xdg-shell + wl_shm + keyboard/pointer/wheel + drag-and-drop + cursor + outputs
  bp_ui.c                 software control bar + settings + context menu + subtitles (Anton masks, ink, drops)
  bp_ui_glyphs.h          Anton Regular alpha-mask glyphs (OFL; see THIRD-PARTY-NOTICES.md)
  bp_media.c              FFmpeg probe/open/decode/seek/render/PNG dump + VAAPI/NVDEC decode
  bp_audio.c              audio decode thread, resampling, WSOLA stretch, PCM gain, PulseAudio/PipeWire output
  bp_stretch.c            streaming WSOLA pitch-preserving time-stretcher
  bp_subs.c               sidecar SRT/WebVTT parser + embedded FFmpeg subtitle extraction
  bp_present.c            scale current frame into a shm buffer, clear bars, commit
  bp_sock.c               Unix socket byte plumbing
  host.c                  boot/now clock, error channel, slice helpers
  protocol/               generated xdg-shell + presentation-time protocol code
scripts/                  agent CLI wrapper, setup/package/display helpers
packaging/                desktop entry, SVG icon, man page, install.sh
licenses/                 third-party license texts + FFmpeg source/relinking offer
tests/smoke.sh            end-to-end checks (headless + off-screen window + bench)
docs/                     ARCHITECTURE.md, PROTOCOL.md, TTFF.md
skills/bloodplayer/       skill for coding agents
.github/workflows/ci.yml  Arch Linux container CI (build, lint, tests, package)
```

## Current limits

- Audio output is Linux-only and needs a PulseAudio-compatible server (PipeWire's Pulse layer
  or PulseAudio) with `libpulse-simple.so.0`. Without it, playback continues silently and
  reports `audio.error`. `--no-pitch` still resamples (pitch-shifted); the default WSOLA path
  preserves pitch; audio beyond 100% is clipped to S16.
- The settings page and config file are Linux-desktop oriented (XDG paths); the UI text is
  English and the Anton glyph set covers A–Z, 0–9 and `: . x % + -` (enough for the labels and
  numeric readouts). Plain subtitle cues are uppercased into the Anton glyph set (non-ASCII
  becomes spaces and sidecar text is SRT/WebVTT); styled ASS/SSA is rendered by libass in the
  full build, and bitmap cues (PGS/VobSub/DVB) are drawn as scaled RGBA layers in both builds.
  One subtitle track is active at a time; subtitle scale/position are session-only settings.
- Network support in the core build is HTTP/HTTPS/HLS via the bundled FFmpeg without custom
  headers, cookies, authentication UI or DRM. The full build inherits every protocol the
  system FFmpeg provides (typically RTSP/RTP, RTMP/RTMPS, FTP/SFTP, SRT, UDP/MPEG-TS, HLS,
  HTTP/HTTPS); URLs are passed through unchanged. Reconnect recovery resumes VOD streams that
  support seeking; non-seekable live streams start fresh after a drop. Playlists are simple
  path lists (no per-entry subtitle metadata). Drag-and-drop opens local files only.
- AV1 hardware decode falls back to libdav1d software decode; VAAPI zero-copy display requires
  the presentation GPU to import the decoder's dmabufs (hybrid AMD decode + NVIDIA display falls
  back to download + upload; NVDEC uses CUDA↔GL interop). `dmabuf` presentation still pays
  ~85–175 ms of one-time GPU init on the first frame.
- Linux/Wayland only for now.  The Blood session/protocol layer is platform-neutral; a macOS
  (CoreVideo/Metal/AVFoundation) or Windows host would implement the same `Host` functions
  (including the `audio_*` calls). The core build's codec/container/protocol list is the
  curated static FFmpeg subset; broad format coverage comes from the full system-FFmpeg
  flavour (which depends on the distro's FFmpeg build and its ABI/update cycle, like VLC
  packaged by a distro). Audio-only media currently renders a plain ink/glow backdrop (no
  album art or audio visualizer yet).
- The quality scaler (`scaler=cubic`) applies to the GPU `dmabuf` presenter; the `shm` path
  keeps swscale bilinear for TTFF, and HDR/deinterlacing/rotation are still not implemented.
- No rotation transform or HiDPI buffer scaling (rotation is reported in metadata; scale is
  1:1 physical pixels). No per-entry subtitle pairing or context-menu submenus yet; chapters
  and repeat/shuffle are agent/keyboard driven (no on-screen pickers yet); audio-only media has
  no real-time spectrum visualizer (album art or ink backdrop only). DVD/Blu-ray navigation
  and capture devices are not implemented; those need libdvdread/libbluray/V4L2 host modules.
