# Architecture

bloodplayer is a small Blood program over a native Linux host.  Blood owns everything that is
policy, protocol or state; C owns Wayland, pixels and FFmpeg.  The boundary is one `extern
service Host` declared in `src/host.blood` and implemented by `src/linux/*.c` with plain
`u64`/`i64` arguments and byte slices.  No pointers or structs cross the FFI.

```
                    ┌──────────────────────────── Blood (src/*.blood) ───────────────────────────┐
 CLI argv ─────────▶│ cli/main.blood  options.blood                                              │
                    │      │                                                                     │
                    │      ▼                                                                     │
                    │ session.blood ──▶ state machine │ JSON state │ keys │ socket protocol     │
                    │      │                    │                                                │
                    │      ├── util.blood, media.blood                                           │
                    │      └── bench.blood (spawned cold + warm in-process TTFF runs)            │
                    └──────┼─────────────────────────────────────────────────────────────────────┘
                           │ Host (FFI)
                    ┌──────▼──────────────────── Native C host (src/linux) ──────────────────────┐
                    │ bp_window.c   Wayland xdg-shell, wl_shm buffers, wl_seat keyboard+pointer,  │
                    │               cursor-shape/fallback cursor, wp_presentation feedback,        │
                    │               wl_output modes (screen fit), control-bar gesture state      │
                    │ bp_ui.c       blood-ink control bar + settings panel: Anton glyph        │
                    │               masks, drops/ink stamps, premult RGBA overlay, hit testing    │
                    │ bp_ui_glyphs.h Anton Regular alpha-mask glyphs (OFL, pre-rasterized)       │
                    │ bp_gpu.c      optional EGL/GLES3 + linux-dmabuf presenter (dlopen'ed):     │
                    │               YUV shader, VAAPI/NVDEC-CUDA imports, GPU dmabuf export/commit│
                    │ bp_media.c    FFmpeg probe/open/decode/seek/save-PNG/render-current         │
                    │               + VAAPI/NVDEC hwdec + hardware-frame download                 │
                    │ bp_audio.c    audio decode worker, resample/WSOLA/volume, PulseAudio/      │
                    │               PipeWire (libpulse-simple.so.0 dlopen'ed) output + clock      │
                    │ bp_stretch.c  streaming WSOLA pitch-preserving time-stretcher              │
                    │ bp_subs.c     sidecar SRT/WebVTT parser + embedded subtitle extraction     │
                    │ bp_present.c  acquire shm buffer, sws_scale into it, clear bars, commit    │
                    │ bp_sock.c     Unix socket listen/accept/read/write/connect                  │
                    │ host.c        boot/now monotonic clock, last_error channel, slice copies    │
                    └──────────────────────────────────────────────────────────────────────────────┘
```

## Session loop

`run_session` (src/session.blood) runs one player per process.  Window creation and media
opening are started concurrently:

0. Resolve the settings path and load the config file (defaults < config < `--volume` /
   `--no-audio`), apply the UI scale factor, then start prefetch.
1. Start `Host.media_prefetch(path, flags, start_hint)` — a pthread opens the media, optionally
   seeks, and decodes the first frame.
2. Unless `--size` was given, run a fast `probe` on the main thread to learn native dimensions.
3. Open the Wayland window (registry roundtrips, xdg-shell configure, optional screen-fit).
4. Join the prefetch thread; present the first frame directly into a wl_shm buffer and commit.
5. Create the control socket (unless `--no-socket`) and print the `ready` JSON line.
6. Loop: drain compositor events (keys, resize, close, presentation feedback), serve control
   connections, advance the playback clock when due, then `Host.window_poll(listener_fd,
   timeout)` to sleep until the next frame deadline or control request.

The playback clock has two modes.  Without active audio it schedules each next frame from the
previous presentation time (not from decode completion), so late decodes do not accumulate
drift; if more than one frame late, `tick_playback` decodes and drops frames without presenting
until back on schedule (`stats.frames_dropped`).  With audio active, the audible audio position
(`audio_position_ns`) is the master clock: after presenting a frame the session immediately
recomputes the wait until the next frame's PTS, minus a small display-latency lead
(`min(frame_dur/2, 10 ms)` media time), and present time is subtracted from that wait so video
cannot drift behind audio.  Frames already more than 1.5 frame durations behind the audio clock
are dropped to catch up.  `--speed` scales the frame interval and time-stretches audio (pitch-preserving WSOLA by
default, resampling with `--no-pitch`).  Pausing stops decoding and audio; seeks and
single-frame steps decode synchronously and repaint.  At EOF the last frame stays on screen
(`eof: true, playing: false`); `--loop` restarts the current entry from 0 (restarting audio
too), otherwise a playlist with a following entry auto-advances (`open_track`, emitting a
`track` event), and `play` after EOF also restarts.  `--once` and paused starts never open an
audio device.

A presentation feedback object (`wp_presentation_feedback`) is attached to every commit.  Its
`presented` event timestamp is converted to an age since process boot using the compositor's
advertised clock and surfaced as `timing.ttff_presented_ms` and `window.last_presented_ms`.
`timing.ttff_commit_ms` (the `wl_surface.commit` time) is the deterministic metric that does not
depend on compositor frame scheduling.

## Native presentation

`bp_window.c` binds `wl_compositor` (v4), `wl_shm`, `xdg_wm_base`, `wl_seat`, `wp_presentation`
(optional) and `wl_output` (modes only; used to fit oversized media onto the smallest active
screen while preserving aspect ratio).  Buffers are `memfd_create` + `mmap` shm pools in
`WL_SHM_FORMAT_XRGB8888`, created lazily and reused through `wl_buffer.release`; up to four are
kept in flight.  A release listener points at stable slot storage (slots are never moved).
When all buffers are busy the window pumps the display until one is released.

`bp_media.c` keeps decoded frames as `AVFrame`s with one lookahead frame:
- `media_next` returns the next display-order frame (or the lookahead).
- `media_seek(t)` seeks to the preceding keyframe, flushes, and decodes forward to the latest
  frame with `pts <= t` (keeping the following frame as lookahead).  If the container cannot
  seek (GIF), the stream is reopened and decoded forward from the start.  Still images ignore
  `t` and return their single frame.
- `bp_media_render_current` selects the fit rect (contain; or 1:1 when `zoom=actual` and the
  media is smaller than the window) and calls `sws_scale` once directly into the mapped shm
  pixel area.  `bp_present.c` clears only the letterbox bars, then calls
  `bp_window_draw_ui` to blend the control bar over the frame when visible, before commit —
  there is no intermediate RGB buffer copy.
- `bloodplayer_media_save_png` converts the current `AVFrame` to RGBA and encodes it with the
  bundled PNG encoder.

Decode threading is selectable with `--threads`: `auto` (default), `single`, `slice`,
`frame`.  Frame threading adds `threads-1` frames of output latency, which is why `single`
(first prefetch decode) gives the lowest TTFF, but single-thread decode cannot keep up with
240–480 fps presentation on 24 Mbps 900p/1080p H.264.  `auto` resolves this with a hybrid:
the prefetch decodes frame 0 with a single-threaded decoder, and when playback starts
(`media_playback` + `media_prepare_playback`) the decoder is reopened with frame threading, seeks
to the current frame's keyframe, discards frames up to the displayed frame, stores the next
frame as the lookahead, and sets `just_switched`.  `media_prepare_playback` performs this switch
*before* audio output and the playback clock start, so the switch latency does not let audio
run ahead and force dropped frames; `media_next` then returns the lookahead and
`media_take_switched` lets `session.blood` present it as the first playback frame.  The same
hybrid applies to VAAPI (`--hw vaapi`/`auto`) when using `auto` threads.  If the reopen fails,
the old single-thread decoder is restored and playback continues.  `single` stays
single-threaded; `frame` uses frame threads from frame 0; `slice` uses slice threads.

Hardware decode has two backends behind FFmpeg hwaccels:
- **VAAPI** (`--hw vaapi`, AMD/Intel): `AV_HWDEVICE_TYPE_VAAPI` on a render node (preferring
  the node matched to the connected display's card, or `BLOODPLAYER_VAAPI_DEVICE`).
- **NVDEC via CUDA** (`--hw nvdec`/`cuda`, NVIDIA): FFmpeg's nvdec hwaccels plus
  `AV_HWDEVICE_TYPE_CUDA` (created with `primary_ctx=1` so the GPU presenter's CUDA-GL interop
  shares the same primary context). FFmpeg dlopens `libcuda.so.1`/`libnvcuvid.so.1` at runtime;
  the build only needs the tiny ffnvcodec headers, which `setup-ffmpeg.sh` stages locally from
  the `ffnvcodec-headers` package when not installed system-wide.

`--hw auto` reads `/sys/class/drm/card*-*/status` to find a connected display connector, maps
its card driver (`nvidia` → NVDEC, `amdgpu`/`radeon`/`i915`/`xe` → VAAPI) and, for VAAPI,
matches the card's device symlink to its `renderD*` node. `BLOODPLAYER_HW_BACKEND` overrides
the choice. Both backends use `thread_count=1` for NVDEC and the hybrid thread logic for VAAPI.
By default `decode_raw` downloads hardware frames to NV12 into the reusable `hw_pool` for the
swscale/shm path; with `OPEN_ZEROCOPY` (set when `--present dmabuf` uses hardware) the raw
hardware frame is kept for the GPU presenter instead. Device creation, decoder open or first
decode failure falls back transparently to software (`fallback_to_software`).

## Audio playback

Audio lives in `bp_audio.c` and is lazy: nothing is opened for `--once`, `probe`, `frame`,
`bench`, while paused, or for media without an audio stream.  When playback starts with audio
enabled (`--no-audio` disables it), `audio_start(handle, pos_ns, speed_milli, volume_milli)`:

1. Stops/joins any previous worker and spawns a dedicated audio thread with its own
   `AVFormatContext` (opened separately from the video demuxer, so seeking/reading video and
   audio never share a demuxer handle; URL opens carry reconnect options).  The thread selects
   the requested 0-based audio track ordinal (or the best stream when none was specified,
   `audio_start` legacy path), opens its FFmpeg decoder (AAC, MP3, Opus, Vorbis, FLAC, ALAC,
   AC-3/E-AC-3, DTS, PCM), seeks to `pos_ns` and trims the first frame to start exactly at the
   displayed video frame's PTS.
2. Resamples decoded frames with `libswresample` to S16, 48 kHz.  With the default
   pitch-preserving mode the resampler always outputs 48 kHz at the original pitch and the PCM
   passes through `bp_stretch.c` when `speed != 1` (except when `--no-pitch`/`pitch off`):
   streaming WSOLA with a 20 ms Hann window, fixed 10 ms synthesis hop (480 frames), analysis
   hop `round(480 * speed)` and a ±10 ms (480-sample) similarity search around the ideal
   analysis position; candidates are scored by interleaved cross-correlation against the
   previous frame's natural continuation (coarse step 2 then ±2 refinement) and overlap-added
   so adjacent frames stay phase-coherent.  The output stream is still 48 kHz but has `speed`
   times as many samples, so the device plays `speed`× faster media while pitch stays original.
   Channel layout follows the source (exotic layouts > 8 channels downmix to stereo).  The
   legacy resampling path (`--no-pitch`) sets the `swr` output rate to `48000 / speed` and
   still pitch-shifts with speed.
3. Opens `libpulse-simple.so.0` with `dlopen`/`dlsym` (no link/runtime dependency unless audio
   is used) using ABI-compatible structs, a 50 ms target buffer (`tlength`), 200 ms max, zero
   prebuffer, and streams 20 ms chunks with `pa_simple_write`, applying live `volume_milli`
   scaling.  `volume_milli` spans 0–2000: 1000 = unity, above 1000 boosts and clips to S16.
   `BLOODPLAYER_AUDIO_SINK` selects a sink name; otherwise the Pulse default
   (`PULSE_SERVER`/`PULSE_SINK`) applies.
4. After each chunk it publishes the audible media position
   `origin + written_media - pa_simple_get_latency * speed`, clamped by the wall-time upper
   bound `origin + elapsed_since_first_chunk * speed` so startup buffer bursts cannot push the
   clock ahead.  `written_media` is `frames_written * speed_eff * 1e9 / 48000`, where
   `speed_eff` is `speed` for WSOLA (and `48000/out_rate` for the legacy path), so the clock
   advances in media time at the correct rate for both.  `audio_position_ns` extrapolates
   between snapshots by wall time × speed.
5. `audio_start` / `audio_start_ex` block until the worker has accepted the first PCM chunk
   and published the playing clock (or failed, typically within a few ms).  On failure the
   error is stored in `state.audio.error` and the session runs on its local frame clock with
   silent video.

`session.blood` stops/restarts audio on pause, resume, seek, timeline scrubbing, speed changes,
audio-track switches, pitch-mode changes, loop restarts and EOF; the main-bar volume
slider/mute stamp, wheel volume, `volume <0..2>`, `mute`, the settings page and `audio on|off`
apply live (and persist to the config file).  While muted the
audio worker keeps running on zeroed PCM so unmuting is instant and the audio clock stays the
master clock.  When the audio track
ends before the video, the worker drains the Pulse stream, marks itself `ENDED`, and the clock
keeps extrapolating from the track end at the playback speed so the last video frames still
play in real time.  If the audio stream fails mid-playback, `audio_position_ns` returns -1 and
the session falls back to the local clock.  `media_close` and session cleanup join the worker
before the media slot is freed; the audio thread holds its own copy of the path.

## Build flavours: bundled core + system-FFmpeg full

Like VLC packaging on Linux, bloodplayer can either bundle its media stack or lean on the
system FFmpeg:

- **Core (`target/bloodplayer`, `scripts/bloodplayer build`)**: the vendored minimal static
  FFmpeg (`src/vendor/ffmpeg-min/`), linked through `target/bp-cc`; zero FFmpeg runtime
  dependency, smallest loader/TTFF, curated codec/demuxer/protocol subset.
- **Full (`target/bloodplayer-full`, `build-full`/`run-full`/`BLOODPLAYER_FLAVOR=full`)**:
  the same Blood + C sources compiled against the system's shared FFmpeg libraries (using
  `pkg-config` headers, no `-Ivendor/ffmpeg-min/include`, no `bp-cc` static injection). It
  gets every demuxer, decoder, subtitle decoder and protocol the distro FFmpeg was built with
  (AVI/FLV/WMV/MP3/FLAC/WAV/OGG/…), at the cost of FFmpeg shared-library startup
  (~17 ms loader closure) and dependency on the distro ABI. Because Blood's package manifest
  hard-codes its FFmpeg include/lib paths, `build-full` copies the manifest, Blood sources,
  `linux/` and the ffnvcodec headers into `target/sysws`, removes the vendor include path,
  builds there, and deletes the temporary workspace.
- **Audio-only (`kind == 2`)** shares the whole session path: `media_open_impl` accepts a file
  with no main video stream when it has an audio stream (ignoring `AV_DISPOSITION_ATTACHED_PIC`
  cover art), decodes an attached cover-art picture into `cur` RGBA when present (otherwise
  allocates a 320×180 RGBA ink/glow background frame) so shm, dmabuf, PNG and UI overlay code
  all work unchanged, and reports width/height 0. `session.blood`
  treats kind 2 as playable: `tick_audio_playback` (~30 fps) follows the audible audio position
  (or a wall-clock anchor when audio is off/failed), repaints the timeline/UI, and triggers
  EOF/loop/playlist advancement at the duration. Controls stay visible via the `audio_only`
  UI word; `do_play`/`do_seek`/`do_step` seek the audio clock (±1 s for `step`), and the
  default window size is 960×540. `MediaMeta.kind_name` reports `"audio"`.

## Media opening and fast paths

`media_open_impl` sets `probesize=256 KiB` and `max_analyze_duration=250 ms` (unless
`--slow-open`) and skips `avformat_find_stream_info` when the container already supplied all
required data: video stream present, codec id known, width/height > 0, extradata present for
codecs that need it (H.264/HEVC/AV1/VP8/VP9/MPEG-4/2), and valid fps/duration (or a still-image
pipe).  Otherwise it falls back to `avformat_find_stream_info`.  The `probe` CLI command forces
full stream info (`OPEN_FULL_INFO`) so its metadata stays complete; playback paths use the fast
path and report the actual pixel format once the first frame is decoded.  AV1 always selects
`libdav1d` when available.

## Subtitles, playlists, network and recovery

- **Subtitles (`bp_subs.c`, `session.blood`, `bp_ui.c`).** `bloodplayer_subtitle_load_sidecar`
  reads an SRT or WebVTT file (UTF-8 BOM tolerant, `HH:MM:SS,mmm`/`MM:SS.mmm` timestamps, cue
  identifiers, `-->` cue settings, multiline text) into sorted cue slots (`start_ns`, `end_ns`,
  cleaned UTF-8 text: `{...}` ASS overrides, `<...>` tags, common HTML entities and literal
  `\N` converted to newlines).  `bloodplayer_subtitle_load_embedded` opens a second demuxer on
  the media path, picks the nth subtitle stream (ordinal list from the media handle), finds its
  FFmpeg subtitle decoder (`subrip`, `ass`, `ssa`, `webvtt`, `text`) and decodes packets with
  `avcodec_decode_subtitle2` into cues; MP4 `mov_text` is decoded directly from its big-endian
  u16-length-prefixed packet strings (the minimal FFmpeg build omits that codec).  The session
  keeps one active subtitle handle; `auto_load_sidecar` probes sibling `.srt`/`.vtt` for local
  media, `--sub` loads an explicit file, and `sub on|off|next|path|embedded N` / key `c` /
  context-menu Subtitles cycle choices `0=off, 1=sidecar, 2+N=embedded N`.  On every present,
  `Host.subtitle_apply(handle_or_0, cur_pts_ns)` pushes the active cue into the UI: plain text
  goes to `bp_ui_set_subtitle` (Anton plate), bitmap cues go to `bp_ui_set_subtitle_bitmap`
  (scaled RGBA layer), and handle 0 clears both.  `bp_ui.c` strips tags/UTF-8 non-ASCII,
  uppercases into the Anton glyph set, word-wraps to ~82% window width (up to 4 lines) and
  draws a rough ink plate with red rules above the control bar; the overlay height computation
  includes the plate or bitmap band so the GPU overlay strip covers it.  In the full build,
  optional **libass** (`-DBP_HAVE_LIBASS`, `-lass` added by `build-full` when pkg-config finds
  libass) loads ASS/SSA sidecars with `ass_read_file` and feeds embedded ASS/SSA packets via
  `ass_process_codec_private`/`ass_process_chunk`; `subtitle_apply` renders with
  `ass_render_frame`, composites `ASS_Image` alpha bitmaps by colour into a tight RGBA canvas
  and hands it to the bitmap layer.  Bitmap subtitle rects (`SUBTITLE_BITMAP`: PGS/VobSub/DVB)
  are converted from indexed bitmap + 0xAARRGGBB palette into RGBA cue canvases in both builds.
  `bp_ui_set_subtitle_style` controls scale (50–250%) and vertical raise (0–100) for both
  layers (`ctl sub_scale`/`sub_pos`); core ASS sidecars fall back to a small Dialogue-line
  parser rendered in the Anton plate.
- **Playlists (`playlist.blood`, `session.blood`).** `Session.playlist` is a `Vec<str>` of paths
  with `playlist_idx`; `run_session` seeds it with the main path plus extra positional/`--queue`
  arguments and lines from `--playlist FILE`.  `open_track(idx, autoplay)` opens a new media
  handle with the session's open flags while keeping the Wayland window, socket and settings
  alive, stops old audio and frees subtitle state before closing the old handle, updates
  meta/cur position/audio track count/subtitle track count and auto-detects the new sidecar,
  updates the window title, optionally starts playback (media_playback/audio) and presents.
  `step_track` wraps for manual `track`/`playlist next|prev`/keys `n`/`b`/context menu while
  preserving the current playing state; `advance_after_eof` advances at EOF (after the
  repeat-one/`--loop` single-entry branch), wraps to 0 for `repeat all`, and in `shuffle` mode
  picks a random different entry with a wrapping 64-bit LCG seeded from `now_ns`; it emits a
  `track` event.  Commands: `playlist` state, `playlist add/remove/clear/next/prev/goto`,
  `queue <path>`, `track <n|next|prev>`, `repeat off|one|all|toggle`, `shuffle on|off|toggle`.
  `loop_play` remains the repeat-one flag (`loop` syncs with `repeat one/off`).  Chapters:
  `bp_media.c` copies up to 64 `AVChapter` entries (start/end ns, title metadata) at open;
  `Host.media_chapters/chapter_info/chapter_title` expose them, state includes
  `chapters.items/current`, and `ctl chapter <n|next|prev>` / PageUp/PageDown seek to chapter
  starts.  `zoom fill` maps to mode 2 in both presenters (stretch the frame to the same size
  as the window); key `z` cycles fit→fill→actual.  Locking to one active entry simplifies
  per-entry seek/speed state; playlists are plain path lists.
- **Network and recovery (`bp_media.c`, `bp_audio.c`, `bp_subs.c`).** The minimal FFmpeg is
  configured with `--enable-network --enable-openssl` and
  `file,http,https,tcp,tls,udp` protocols plus `hls,mpegts` demuxers, so local files,
  HTTP(S) and HLS URLs share the same media/audio/subtitle paths.  URL opens set FFmpeg
  options `reconnect=1`, `reconnect_streamed=1`, `reconnect_delay_max=2` and
  `rw_timeout=15000000` (15 s) so dead servers cannot block forever.  `decode_raw` catches
  `av_read_frame` errors other than EOF and, unless already recovering or after 4 consecutive
  attempts, calls `recover_stream`: close/reopen the source with the same URL options, reopen
  the video decoder at the same stream index with saved flags, seek to the last displayed PTS
  (`AVSEEK_FLAG_BACKWARD`), decode forward and stash the first frame at/after that PTS as the
  pending lookahead, then resume; `recoveries` is exposed in state.  A stream whose duration is
  0 (live) still gets controls: `UiInfo.live` is passed as an 11th UI word, the window draws
  controls without a duration, and timeline seek requests are ignored.  Raw protocol errors,
  custom headers/auth/cookies and DRM are not implemented; non-seekable streams cannot resume
  in place.
- **Desktop input (`bp_window.c`).** `wl_data_device_manager` is bound in the registry
  (version up to 3), a `wl_data_device` is created once the seat exists, and offers advertise
  `text/uri-list`/`text/plain`; on `drop` the host reads the pipe, takes the first URI line,
  strips `file://` authority and percent-decodes into `g_win.pending_drop`, then pushes event
  20.  The session calls `window_take_drop`, appends the path to the playlist and opens it.
  Mouse wheel axis events accumulate in 15.0 wl_fixed units per notch: vertical wheel emits
  event 18 (`+1` up / `-1` down) for ±5% volume, Shift+vertical and horizontal wheels emit
  event 19 (`+1`/`-1`) for ±5 s seek (modifier state is tracked from `wl_keyboard.modifiers`).
  Right-click (BTN_RIGHT) opens the compact context menu (`ctx_open`, anchored at
  `ctx_x/ctx_y`), hover updates `ctx_hover` via `bp_ui_context_item_at`, left click sends event
  21 with the `BP_UI_CTX_*` action (0 play/pause, 1 mute, 2 next track, 3 next audio track, 4
  subtitle cycle, 5 fullscreen, 6 settings) and closes the menu; Esc/right-click/click-outside/
  leave closes it; key `a` also advances the audio track.
  When the context menu is open the GPU overlay strip is the full window so the menu can be
  drawn anywhere.  Subtitles and the volume flyout likewise extend the overlay strip; the UI
  word list is `[playing, pos_ns, duration_ns, speed_milli, ui_scale_milli, volume_milli,
  auto_hide_ms, audio_on, config_saved, muted, live, audio_only]`.  In fullscreen, `pointer_update_cursor`
  sets a NULL cursor while controls are auto-hidden; any pointer motion wakes the controller
  and restores the cursor.

## Playback controls and pointer input

The control bar is drawn in software by `src/linux/bp_ui.c` (no toolkit, no runtime font
engine) in the blood-lang.org ink idiom, not just its palette (`#0a0a0c` ink, `#f4f1ea` paper,
`#e0201e` blood red):

- **Anton type.** The display glyphs are the site's actual Anton Regular face, rasterized
  offline from the SIL-OFL font into 64-row 8-bit alpha masks in `src/linux/bp_ui_glyphs.h`
  (A–Z, 0–9, `: . x % + -` and space, with true Anton advance widths).  At draw time
  `draw_text_sized` area-averages the masks into the layout's glyph height (7 px at 360p, 14 px
  at 720p, 21 px at 1080p at the default 70% scale), so the text stays officially Anton at any
  UI size with smooth antialiasing and zero font dependency.  See `THIRD-PARTY-NOTICES.md`.
- **UI size factor.** `bp_ui_set_scale` stores `ui_scale` (0.5..1.5, default 0.7 = 70% of the
  original controls).  `bp_ui_layout` computes `unit = ui_scale * clamp(height/360, 1, 3)`;
  every metric (bar height, drop radius, glyph height, gaps, menu rows, settings panel, hit
  boxes) derives from that unit.  Session config load and `ctl ui_scale` set it; every
  `present` also carries `ui_scale_milli` in the UI words so the window updates the global.
- **Ink elements.** Bottom ink scrim with ragged blood-red hairline, the floating blood-fluid
  play/pause button (below), `M:SS` / `H:MM:SS` Anton time readouts, the liquid blood-stream
  timeline (below), an ink-stamp speed pill with drop bullet and displaced red rim, a square
  ink-stamp settings button with a sliders icon, and — on the main bar itself — a speaker
  ink-stamp mute button (duration sits directly beside it; no horizontal volume slot is
  reserved) whose glossy vertical blood volume flyout appears above it on hover (below).  The
  speaker shows blood-red sound arcs (one below 60%, two at ≥60%) on a dark stamp, or an
  ink-speaker-with-slash on a red stamp when muted or volume is 0; the volume fill/handle dim
  while muted.  Rough edges come from deterministic sine-noise column displacement, the
  software equivalent of the site's `feTurbulence` + `feDisplacementMap` ink filters.  The
  subtitle plate and compact right-click context menu (labels PLAY / PAUSE, MUTE, NEXT TRACK,
  SUBTITLES, FULLSCREEN, SETTINGS with drop bullets, hovered row = red stamp) use the same ink
  primitives and Anton glyphs.
- **Play-button blood fluid.** `bp_ui.c` runs a small 2D liquid simulation behind the play
  button, in button-radius units so it scales with the UI.  The main liquid is a metaball field:
  a round body, a slowly orbiting lobe (organic bean/kidney shape), two taper blobs (pointed
  blood-drop tip leaning/wobbling with heat and pull), and a stretchy neck of 5 blobs from the
  button centre to the blob while pulled.  Six floating satellite droplets and up to 24
  ballistic splash droplets (gravity, drag, shrink/fade) are simulated separately and rendered
  as glossy shaded spheres so they stay distinct instead of melting into lumps.
  Nothing snaps to a new size on click: `bp_ui_play_press` sets the pull spring target to the
  pointer offset (clamped to 1.15 radii), kicks the `swell` volume spring (`swell_v += 2.9`) and
  queues 12 splash droplets (`splash_pending`, emitted one per 14–26 ms, each growing from a
  tiny bead over ~120 ms).  `bp_ui_fluid_step` integrates the pull spring (k=150, c=14, centre
  clamped to 1.15 radii), the soft viscous volume pulse spring (k=14, c=6.4, w0≈3.7 rad/s,
  ζ≈0.86), and a first-order `heat` target (grab/hover/|swell|, lag rate 4.5/s), so the blob
  swells gently to a peak around 0.3–0.5 s and relaxes over ~1 s while wobbling and shedding
  droplets (no big/small flicker on the click frame).  `bp_ui_play_move` updates the target;
  `bp_ui_play_release` drops the target (plus a small recoil pulse `swell_v += 0.9*stretch` if
  stretched) so the blob wobbles home.  Blob radii/taper scale by
  `1 + 0.16*swell + 0.025*heat`; hovering raises heat gradually (smooth wobble, faster
  satellites, drifting embers).  `bp_ui_fluid_animating()` reports grab/hover, pending splash,
  heat, swell, offset/velocity or live droplets so the session only animates when needed.
  Rendering follows the look of the site's WebGL finale fluid rather than a flat red icon:
  the field `sum(r^2/(d^2+eps))` is evaluated on a fixed 96x96 grid over a ±3 radius stage and
  bilinearly sampled per pixel; the 0.87–1.13 threshold gives an antialiased contour.  A
  pseudo-3D surface normal comes from the field gradient, then `fluid_shade` does a
  site-inspired lighting pass: deep wine shadow → bright blood red (ruby), a luminous
  red rim/crest, a sharp + broad paper-coloured specular from the upper-left, and dense
  high-frequency stipple sparkles inside the liquid (the site's 2,048-particle granulation).
  Satellites/splash drops use the same shading on sphere normals (with a ruby focus boost for
  tiny drops), 30 ember/star dust specks drift behind the blob, and a soft ink shadow anchors
  it.  The play triangle / pause bars are not composited on top: `fluid_icon_sd` computes an
  antialiased signed-distance mask (a right-pointing triangle or two rounded boxes) around
  the moving blob centre, darkens a 2 px wet bevel just outside the cut, and multiplies the
  liquid alpha by `1 - 0.985*coverage`, punching a real hole through which the bar/video
  shows.  The stage is clipped to the window; layout reserves left/right/top margins so
  liquid, drops, dust and highlights never cover the time readout or leave the overlay strip.
  The same code path feeds shm and GPU overlay.
  Pointer semantics live in `bp_window.c`: pressing the play button starts the hold/splash
  (`event 12` repaint only); motion while held maps pointer offset to `bp_ui_play_move` and
  marks a drag beyond 0.35 radii; release calls `bp_ui_play_release` and emits `event 7`
  (toggle playback) only for a short click (<350 ms, not dragged), so holding/dragging pulls
  the blood without toggling.  `bp_ui_fluid_animating` is exported by `bp_window.c` through
  `Host.ui_animating`, which also requires the controls to be visible.  In the session loop
  (`run_session`), when `ui_animating` is true and `ui_anim_due_ns` has passed, a UI-only
  present (`present_ui_anim`, ~20 ms cadence) repaints the current frame without incrementing
  `stats.frames_presented`; normal ≥50 fps video ticks reset the 20 ms deadline and repaint the
  fluid themselves, while low-fps or paused sessions get the extra UI frames.  Idle paused
  windows never animate and sleep in `window_poll` as before.
- **Liquid blood timeline and volume slider.** `draw_blood_stream` renders a glossy ruby
  liquid column shared by the playback timeline and the volume slider (no flat red bars or
  white-rimmed generic drops): half-height pulses along x with three summed sines of time
  (`wave`, phase-shifted per slider), a Gaussian meniscus bulge before the front, and a rounded
  start cap.  A 1D 129-entry LUT (`tube_lut_init`, filled from `fluid_shade(0, ny, nz, …)`)
  shades the cylinder cross-section cheaply: top bright rim, ruby body, deep wine underside,
  paper-pink specular streak around `ny≈-0.39`; per-pixel grain darkening and sparse glints in
  the highlight band add the particle look (an optional `dim` darkens the stream while muted).
  `draw_blood_timeline` adds a dark-wine glass groove (`fill_round_rect` with top glassy
  highlight and inner bottom shadow; hover brightens it) and the timeline extras below;
  `draw_blood_stream_v` is the vertical variant (fills a tube from bottom to the front; the
  same cylinder LUT sampled across x so the highlight runs down the left); `draw_blood_volume`
  wraps it in a narrow ink-stamp popup with a dark-wine vertical groove and drop handle, and
  is only called when `BpUiSettingsView.volume_open` is set.  The layout reserves no horizontal
  space for it: `vol_x/vol_y/vol_w/vol_h` describe the vertical popup above the mute stamp
  (`vol_w=mute_w`, `vol_h=upx(u,66)`, bottom overlapping the stamp slightly; duration sits
  directly next to the speaker).  `bp_ui_volume_fraction` maps a y coordinate to 0 (bottom) …
  1 (top) inside the tube (pad `upx(u,5)`, extra top headroom `upx(u,6)` for the drop tip at
  200%); the UI maps that fraction to 0–200% volume, draws a tiny paper notch across the tube
  at half height (100% unity; above it is boost), and dims while muted.  Timeline/volume hit
  testing is otherwise unchanged, and `bp_ui_overlay_height` takes a `volume_open` flag so the
  GPU overlay strip includes the popup top (plus subtitle band / full height for the context
  menu).  A tiny metaball drop (`draw_blood_drop`: main bead + taper + tip, relative
  blob centres, field-gradient normals, `fluid_shade`, ink shadow, paper glint) sits at the
  liquid front; up to 10 small glossy spheres (`fluid_draw_sphere`) cling to the stream's top
  or bottom edge at fixed positions and are revealed as the front passes, drifting slightly
  with UI time.  Timeline geometry / drag / hit testing still uses `track_x/track_y/track_w/
  track_h` and the timeline grab band; layout adds 2u end clearance so the drop handle stays
  clear of the time readouts at 0% and 100%.  The stream is driven by the play fluid's UI time
  (`g_fluid.time`), so it flows while playing and while paused animation is active, and stays
  as a static glossy still when a paused window is idle.  The volume slider is a hover flyout:
  `bp_window.c` keeps `g_win.vol_open`, set when `pointer_update_hover` hits the mute speaker
  icon and kept while the pointer is inside the vertical volume popup (so moving up from the
  icon onto the flyout/dragging works) or within `bp_ui_volume_hover_zone` — a sticky padded
  margin of `upx(u,10)` (≈14 px at 720p) around the flyout + speaker union — unless the
  pointer is on another control (play, timeline, speed, settings); otherwise it clears, and
  `pointer_update_hover` reports `vol_open` changes for repaint.  This prevents the flyout
  from disappearing the instant the pointer crosses its edge.  `window_settings_view` passes `volume_open` into the UI
  view; `bp_ui_hit` still knows the popup geometry (returning VOLUME with the vertical
  fraction), but button-press only starts a volume drag when `vol_open` is true (a hidden
  flyout behaves like video/bar click).  While dragging, pointer motion uses
  `bp_ui_volume_fraction` and bypasses hover updates so the flyout stays open; release/leave
  re-evaluates hover.
- **Pop-ups.** Clicking the speed stamp opens the speed-list pop-up above the bar (selected
  row = red ink stamp with drop bullet, hovered row = underlined paper).  Clicking the sliders
  stamp opens the settings panel above the bar: `SETTINGS` header, nine rows (`UI SIZE`,
  `VOLUME`, `AUTO-HIDE`, `SCALER`, `ZOOM`, `SUB SIZE`, `SUB POS`, `AUDIO LANG`, `SUB LANG`)
  with `-`/`+` ink stamps, a red `SAVED` indicator in the footer and a `CLOSE` stamp.  Audio
  on/off is deliberately absent from the panel: the speaker/mute stamp is the user control;
  `ctl audio`/`--no-audio` stay agent/benchmark switches.  `apply_settings_action` maps
  contiguous hit values `UI_MINUS + 2*row` to row +/- actions; scaler/zoom/sub-size/sub-pos
  apply live (shader rebuild, current zoom, UI subtitle style), language preferences choose
  the matching audio track / reload preferred subtitles immediately, and every change saves
  the config (including the default zoom). `lang.blood` holds packed ISO-639 codes and
  AUTO/OFF/ANY specials plus cycle helpers; `bp_media.c` exposes stream language metadata and
  `choose_audio_track`/`load_preferred_subtitles` in `session.blood` apply the saved prefs on
  initial open and on every playlist track switch.  The panel is drawn over
  the video; the overlay strip height grows to include it.  The compact right-click context
  menu is positioned by `bp_ui_context` near the pointer, clamped inside the window, and drawn
  with the same ink panel/red rim/hovered red stamp; it has no submenus and is fully
  agent/hotkey reachable through keys and commands.
- **Two render modes.** The same drawing code blends opaque BGRA into the shm frame or writes
  a premultiplied RGBA overlay strip (`bp_ui_draw_overlay`) uploaded as a texture by the GPU
  presenter.
- **Pointer/state machine (`bp_window.c`).** `motion/enter/leave` drive hover, speed-list row
  selection, settings button hover and the visible window; buttons map to host events
  consumed by `session.blood` (toggle play = 7, seek begin/move/end = 8/9/10 with fraction ppm,
  speed set = 11 with the new milli-speed, UI repaint = 12, settings action = 14 carrying a
  `BP_UI_SETTINGS_HIT_*` value, live volume drag = 15 with fraction ppm, volume release/save =
  16, mute stamp = 17, wheel volume = 18 with ±1, wheel seek = 19 with ±1, file dropped = 20,
  context menu action = 21 with `BP_UI_CTX_*`).  Clicking the speed/settings stamps toggles
  their pop-ups; clicking a speed entry sends event 11; clicking a settings `-`/`+`/ON-OFF
  sends event 14, and the session applies the change, writes the config and repaints with
  `present`.  Pressing/dragging the revealed volume flyout sends event 15 on press and each
  motion (live 0–200% volume and unmute, no disk write), then event 16 on release (final value
  + config save); pointer-leave during a drag also finalises with event 16.  Clicking the
  speaker stamp sends event 17 (toggle mute + save).  Vertical/horizontal wheel events map to
  events 18/19; dropped files map to event 20 + `Host.window_take_drop`; context-menu clicks
  map to event 21 (session handles toggle/mute/next-track/subtitle-cycle/fullscreen/settings).
  Esc/CLOSE/click-outside/pointer-leave close pop-ups.  While the settings panel is open,
  clicks inside it (outside buttons) are swallowed and never toggle playback or scrub.
  Timeline drags pause playback, coalesce rapid motion into one seek per event-loop pass, and
  resume on release if the video was playing.  `wp_cursor_shape_manager_v1` supplies
  default/pointer cursor shapes; compositors without it get a built-in ARGB8888 arrow cursor.
- **Visibility.** UI state is passed on every `Host.present` as UI words: `[playing, pos_ns,
  duration_ns, speed_milli, ui_scale_milli, volume_milli, auto_hide_ms, audio_on,
  config_saved, muted, live]`.  The window owns settings-open/hover state, pop-ups, context
  menu and slider drag state, play-button hold state and volume flyout state; the session owns
  values.  The volume word (0–2000) drives the flyout fill/handle and speaker arc count; the
  muted word drives the red slash stamp; `live` keeps controls visible for duration-0 video
  streams.  Controls are always visible while paused or while a pop-up/context menu is open;
  while playing they linger for `auto_hide_ms` (default 2500 ms) after pointer activity.
  Auto-playing video with no pointer activity pays zero overlay cost on its first frame; the
  static rest pose of the fluid is drawn in software on the first frame like the rest of the
  bar.

## Settings and config

`src/config.blood` owns the `Settings` struct (`ui_scale`, `volume`, `muted`, `audio`,
`auto_hide_ms`) and the tiny `key=value` config file.  Path resolution is `--config PATH`, then
`$BLOODPLAYER_CONFIG`, then `$XDG_CONFIG_HOME/bloodplayer/config`, then
`~/.config/bloodplayer/config`.  `load_settings` returns defaults for a missing/unreadable
file; `parse_settings` ignores comments, unknown keys and invalid/out-of-range values (clamps
`auto_hide_ms` to 0.5–10 s).  Precedence in `run_session` is built-in defaults < config <
`--volume` / `--no-audio`; CLI overrides are session-only and do not rewrite the file.

The settings page (pointer), the main-bar volume slider/mute stamp and the control commands
`ui_scale`, `volume`, `mute`, `auto_hide`, `audio` all converge on `apply_settings_action`,
`set_volume_pct`, `set_muted` and `set_audio_enabled` in `session.blood`:
UI size is stored as whole percent (50–150, step 5), volume as percent (0–200; settings-page
buttons step 5, the volume flyout/wheel use 1%/5% steps, values > 100 boost with clipping),
auto-hide as 500 ms steps (500–10000),
audio as a bool, and `muted` as a bool.  Effective audio volume is `muted ? 0 : volume` and
is what `audio_start` / `audio_set_volume` receive while the configured volume stays intact.
Volume slider drags call `set_volume_pct(..., save=false)` per motion (unmuting above 0) and
save on release; mute toggles save immediately.  Other actions update the `Session.settings`
copy, apply live (`bp_ui_set_scale`, `audio_set_volume` or audio stop/start, automatic via the
UI words), call `save_settings` (creating parent directories; writes the full file), and set
`settings_saved`.  The panel footer shows
`SAVED` only after this session has written the file; `state.settings` exposes the values,
resolved path and that flag.  The next launch reloads the file.  `ctl settings open|close|toggle`
drives the panel without a pointer (used by tests/agents); headless sessions return an error.

## GPU / dmabuf presentation (`--present dmabuf`)

`bp_gpu.c` dlopen's `libEGL`, `libGLESv2`, `libgbm` and CUDA (`libcuda.so.1` through FFmpeg's
ffnvcodec loader) only when needed, keeping the default shm path's loader footprint untouched. `bp_gpu_init` probes DRM
render nodes, creates a GBM-backed EGL display + GLES3 context, exports a test GL texture with
`eglExportDMABUFImageMESA`, and keeps the first render node whose exported fourcc/modifier the
compositor advertises via `linux-dmabuf` (binding v3 for legacy format/modifier events; a
non-INVALID modifier match is preferred, which selects the compositor's own GPU on hybrid
machines; `BLOODPLAYER_GPU_DEVICE` overrides).

Each present picks a free slot from a 4-deep ring. Each slot owns a GL_RGBA8 texture + FBO,
an `EGLImage` wrapper (`EGL_GL_TEXTURE_2D_KHR`) and a dmabuf fd/stride/offset/fourcc/modifier
exported once; `bp_window_commit_dmabuf` wraps it in a `zwp_linux_buffer_params_v1` wl_buffer
and commits it (buffer release frees the slot). Rendering is one full-screen triangle:
- YUV420P / YUVJ420P software frames: Y, U, V uploaded as GL_R8 textures; NV12 as GL_R8 + GL_RG8.
- Other software formats/images: sws converts to RGBA, uploaded as GL_RGBA8.
- NVDEC hardware frames (`AV_PIX_FMT_CUDA`, NV12): `bp_gpu` loads CUDA via ffnvcodec helpers,
  obtains the CUDA device matching the current GL context (`cuGLGetDevices`), retains the
  primary context, registers two GL textures (`GL_R8` luma, `GL_RG8` chroma) with
  `cuGraphicsGLRegisterImage(WRITE_DISCARD)`, and per frame maps the resources, copies the
  CUDA frame's NV12 planes into the mapped CUDA arrays with `cuMemcpy2DAsync`, unmaps and
  synchronizes. This is a GPU-to-GPU copy (no CPU/PCIe pixel copy) and is reported as
  `zero_copy: true`. If CUDA interop cannot initialize, it falls back once to
  `av_hwframe_transfer_data` + NV12 upload.
- VAAPI hardware frames (`--hw vaapi/auto` + `--present dmabuf`): media keeps the VAAPI
  `AVFrame` on the GPU (`OPEN_ZEROCOPY`). `bp_gpu` maps it to `AV_PIX_FMT_DRM_PRIME` and imports
  the R8 luma and GR88/RG88 chroma layers as separate EGLImages -> GL textures (zero CPU copy).
  If the presentation GPU cannot import them, it falls back once to `av_hwframe_transfer_data`
  into NV12 and uploads the planes; the result is reported as `zero_copy: false`.
- The fragment shader converts YUV->RGB (BT.709/601, limited/full range heuristics from the
  frame's colorspace/color_range), applies the aspect-fit/fill/actual rect with black
  letterbox, and composites the premultiplied RGBA control strip produced by
  `bp_ui_draw_overlay` (only uploaded while controls are visible).
- **Quality scaler (Blood-authored GLSL).** `src/scaler.blood` owns the scaler policy and
  returns the complete GLES3 fragment shader source (`scaler_shader_source()`) plus
  code/name helpers; the session calls `Host.gpu_set_scaler(settings.scaler, source)` before
  `Host.gpu_init`, and `bp_gpu.c` compiles/links that source instead of its fallback bilinear
  shader. The Blood GLSL implements `bp_sample`: `u_quality == 0` uses a hardware bilinear
  `texture()` tap; `u_quality == 1` (default `cubic`) uses Catmull-Rom 4x4 `texelFetch`
  weights for luma/chroma/RGBA with edge clamp, and when `fwidth(uv) * tex_size > 2` (more
  than 2x downscale) switches to a 4x4 stratified bilinear prefilter over one destination
  pixel footprint. The presenter uploads `u_quality` and `u_ty_size` per frame; `ctl scaler
  bilinear|cubic|toggle` / `--scaler` / config `scaler=` switch modes, and `bp_gpu_set_scaler`
  rebuilds the program live when the GPU context is ready (old program destroyed only after
  the new one links). Shm presentation keeps swscale bilinear for TTFF.
Rendering finishes with `glFinish` before commit (implicit dma-buf sync; no explicit syncobj
yet), so the compositor always sees completed pixels. `frame`/`ctl frame` still work by
downloading VAAPI frames on demand in `media_save_png`.

## Why a custom minimal static FFmpeg

The system `libavformat`/`libavcodec` shared libraries pull in a 136-library dependency closure
(curl, gnutls, bluray, cairo, OpenCL, x265, …).  The dynamic loader spent **~16.8 ms** before a
hello-world binary linked against them reached `main` — more than the rest of bloodplayer's
TTFF.  `scripts/setup-ffmpeg.sh` downloads FFmpeg 8.1.4, builds it with `--disable-everything`
plus only our containers (mov/matroska/image pipes, hls, mpegts), video + audio +
subtitle decoders/parsers, network protocols (`file,http,https,tcp,tls,udp` with OpenSSL),
PNG encoder and swscale/swresample, statically, and vendors the archives
into `src/vendor/ffmpeg-min/` (`features` includes `audio`, `net`, `subs`; `ensure_ffmpeg`
rebuilds when any marker is missing).  The Blood manifest links them through `libs` names
(including `ssl`, `crypto`); a generated C compiler wrapper (`target/bp-cc`) injects
`-L<vendor lib>` ahead of system search paths at link time (Blood's manifest appends `ld_flags`
after libraries, and rejects paths in `libs`).  Runtime deps of the resulting binary: libc,
libm, libz, libwayland-client, libffi, libdav1d, libssl/libcrypto (OpenSSL is only needed for
HTTPS support; all are system libraries, no system FFmpeg closure).
Process start to `main` drops to **~0.75 ms**.

## Blood ↔ C conventions

- Strings are passed as `[u8]` slices (`str` coerces); C copies them with `bp_strdup_slice`.
- Outputs are caller-allocated `buf<u64>` slices (`std.buf.filled` + `std.buf.slice_mut`),
  sized by convention per call (documented in `src/host.blood`).
- Failures return a non-zero `u64`/status or `0` handle; `Host.last_error(mut out)` copies the
  message, wrapped as `bloodplayer.host_error()`.
- Media handles are generation ids validated by slot lookup; prefetch returns a token joined
  with `media_join` (the calling thread blocks in `pthread_join`).
- Window state is a single process-global; one window per process.

## Extending to other platforms

Only `src/linux/` and the `ffi` block in `src/package.blood` are Linux/Wayland specific.  A
macOS or Windows host implements the same `Host` functions from `src/host.blood`: open a native
window/swapchain, present the current decoded frame with aspect-fit, deliver key/resize/close
events and optional presented timestamps, provide FFmpeg (or platform decoders) for
`media_*`, and implement the `audio_*` functions (CoreAudio/WASAPI/AVAudioEngine on macOS,
WASAPI/XAudio2 on Windows).  `session.blood`, `options.blood`, `media.blood`, `bench.blood`,
`util.blood` and `cli/main.blood` stay unchanged.
