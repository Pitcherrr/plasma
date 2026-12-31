# Agent protocol

Every CLI command prints exactly one JSON object on stdout (except `play`/`image` in normal
session mode, which prints a `ready` JSON line and optionally JSONL events with `--events`).
Failures print `{"ok":false,"error":"..."}` and exit 1.  Numbers are plain JSON; millisecond
fields are fixed 3-decimal numbers computed with integer math; all timing values are relative
to process boot unless noted.

## Commands

| Command | Purpose |
| --- | --- |
| `play <path> [options]` | Open a window and play video / audio-only media / display an image / stream a URL; listens on a control socket. Extra positional paths form the initial playlist. |
| `image <path> [options]` | Same engine as `play` (format auto-detected); images display statically. |
| `probe <path>` | Full media metadata JSON without a window. |
| `frame <path> --at <time> --out <file.png>` | Decode the exact frame at `<time>` headlessly and write PNG. |
| `bench <path> [options]` | TTFF benchmark: cold spawned runs (`play --once`) + warm in-process runs. |
| `ctl <socket> <command> [args...]` | Send one control command; prints the JSON reply; exits 1 on `ok:false`. |
| `capabilities` | Backend, supported formats, protocol list. |
| `version` | Version JSON. |

### Build flavours

`target/bloodplayer` bundles a minimal static FFmpeg for TTFF and has no FFmpeg runtime
dependency. `target/bloodplayer-full` (`scripts/bloodplayer build-full`, `run-full`, or
`BLOODPLAYER_FLAVOR=full`) links the system FFmpeg libraries (the Linux distro-VLC model) and
therefore supports whatever containers, codecs, subtitles and protocols the installed FFmpeg
provides (AVI, FLV, WMV, MP3, FLAC, WAV, OGG, …). Both use the same protocol and state shape;
`kind:"audio"` is used for audio-only media. Embedded cover art is ignored when choosing the
main video stream.

### `play` / `image` options

| Option | Meaning |
| --- | --- |
| `--size WxH` | Exact initial window size (skips screen-fit and the dimension probe). |
| `--socket PATH` | Control socket path (default `$XDG_RUNTIME_DIR/bloodplayer-<pid>.sock`, reported in `ready`). |
| `--no-socket` | No control socket. |
| `--paused` | Open on the first frame, paused. |
| `--start-at TIME` | Initial position (`1.5`, `500ms`, `f30`, `50%`). |
| `--loop` | Restart at EOF instead of stopping (loops the current playlist entry). |
| `--speed X` | Playback speed multiplier (0.05–32, default 1.0). |
| `--fullscreen` | Start fullscreen. |
| `--zoom fit\|fill\|actual` | Fit to window with aspect preserved (default), fill/stretch to the whole window, or 1:1 pixels when media is smaller than window. |
| `--threads MODE` | Decode threading: `auto` (default: single-thread first frame for TTFF, then frame threads for playback), `single`, `slice`, `frame`. |
| `--hw MODE` | Hardware decode: `none` (CPU), `vaapi` (AMD/Intel VAAPI), `nvdec`/`cuda` (NVIDIA NVDEC via CUDA), `auto` (autodetect display GPU API: NVIDIA → NVDEC, AMD/Intel → VAAPI). Default `none` on `shm`; `auto` when `--present dmabuf` is selected without an explicit `--hw`. Software fallback on failure. |
| `--present MODE` | Presentation backend: `shm` (default, lowest TTFF) or `dmabuf` (EGL/GLES3 GPU render into a dmabuf wl_buffer via linux-dmabuf; hardware decode defaults to `auto`). `--gpu` is an alias for `--present dmabuf`. |
| `--slow-open` | Disable fast-open probe tuning / stream-info skip. |
| `--once` | Wait for the first presentation feedback (150 ms fallback), print one `ready` JSON line and exit 0. Headless: print after first frame. |
| `--headless` | No window; decode + control socket only. |
| `--events` | Stream JSONL event lines: `presented`, `eof`, `closed` (plus errors). |
| `--auto-exit-ms N` | Exit cleanly after N milliseconds. |
| `--title TEXT` | Window title (default: basename). |
| `--no-audio` | Do not open the audio output for this session; video plays silently and `audio.error` stays empty. Does not modify the config file. |
| `--volume X` | Initial audio volume override, 0.0–2.0 (default from config, built-in 1.0); 0 is silent, values > 0 unmute for the session, values > 1.0 boost with clipping. Does not modify the config file unless changed via `volume`/`mute`/settings. |
| `--config PATH` | Settings file path (overrides `$BLOODPLAYER_CONFIG` and the XDG default). |
| `--queue PATH` | Append a file/URL to the initial playlist (repeatable; extra positional paths after the main one do the same). |
| `--playlist FILE` | Load a playlist file: one path per line, blank/`#` lines ignored, relative entries resolved against the playlist directory, optional `file://` and surrounding quotes stripped. Loaded after `--queue` entries. |
| `--sub FILE` | Load an external SRT/WebVTT subtitle file (otherwise a sibling `.srt`/`.vtt` is auto-detected for local media; embedded tracks are available through `ctl sub`). |
| `--no-subs` | Disable subtitles (and sidecar auto-detection) for this session. |
| `--no-pitch` | Resample (pitch-shift) audio at non-1x speeds instead of the default pitch-preserving WSOLA time-stretch. |
| `--scaler bilinear\|cubic` | GPU presenter scaler quality (default `cubic` from config): `cubic` = Catmull-Rom 4x4 + downscale prefilter, `bilinear` = fast path. Session override; does not rewrite the config. |

Audio output is on by default when the media has an audio stream.  It starts with playback
(not for `--once`, while `--paused`, or in `probe`/`frame`/`bench`) and uses
`libpulse-simple.so.0` to reach the default PipeWire/PulseAudio sink.  Set
`BLOODPLAYER_AUDIO_SINK=<sink>` to pick a sink by name, or use `PULSE_SERVER`/`PULSE_SINK`.
If the audio library, server or stream cannot be opened, the session keeps playing silently
and records the error in `audio.error`. Text `http://`, `https://`, HLS (`*.m3u8`) URLs are accepted wherever a path is accepted; HTTP opens enable FFmpeg reconnect
with a bounded I/O timeout and mid-stream read failures reopen/resume at the last displayed
frame (`recoveries` in state). Sidecar subtitle auto-detection only applies to local paths.

When `--socket` is omitted a socket is still created at the default path (in `ready.socket`);
add `--no-socket` if you do not need one (without a socket in headless mode the process exits
after the first frame for images/paused and at EOF for video).

### `frame` options

`bloodplayer frame <path> --at <time> --out <file.png> [--threads MODE] [--hw MODE] [--slow-open]`.
`--at` accepts seconds (`1.0`), milliseconds (`1500ms`), frame index (`f30` / `frame:30`) or
percent (`50%`).  Still images ignore the time.  Output is a source-resolution RGBA PNG of the
current decoded frame (not scaled to a window).  JSON reply includes `at_ms`, `pts_ms`,
`frame_index`, `hw` (true when VAAPI decoded the frame), `out`, `open_us`, `seek_us`,
`decode_us` and metadata.

## Control protocol

One request line per connection: plain text `<command> [args...]\n`.  The server replies with
one JSON line and closes the connection; `ok:false` replies still come back as a JSON line
(the `ctl` client exits 1 for them).

| Command | Reply / effect |
| --- | --- |
| `state` | Full state JSON (see below). |
| `info` | Path, pid, socket, metadata only. |
| `play` / `pause` / `toggle` | Starts/resumes or pauses; returns state. `play` at EOF restarts from 0. Audio starts on play/resume and stops on pause. |
| `seek <time>` | Absolute or relative: `1.5`, `1.5s`, `1500ms`, `f30`, `frame:30`, `50%`, `+2s`, `-10f`, `start`, `end`. Returns state with clamped `position_ms` / `frame_index` of the shown frame. If playing, audio restarts at the new frame. |
| `step [N]` / `next` | Pause and advance N frames (default 1); returns state. |
| `back [N]` / `prev` | Pause and go back N frames; returns state. |
| `speed <x>` | 0.05–32; returns state. With audio playing, restarts the audio stream at the current video frame; pitch-preserving WSOLA stretch by default (resampling if `pitch off`/`--no-pitch`). |
| `volume <0..2>` | Set audio volume (0 = silent, 1 = 100% unity, 1–2 boosts with clipping; values > 0 unmute); applies live, saves the config file; returns state. |
| `mute <on\|off\|toggle>` | Toggle the main-bar mute state (keeps the volume setting; effective output volume becomes 0 while muted); applies live, saves the config file; returns state. |
| `audio_track <n\|next\|prev>` | Show or switch the active audio track (0-based ordinal; `next`/`prev` wrap); if playing, restarts the audio worker on the chosen track at the current position; returns state. |
| `sub <on\|off\|next\|path\|embedded N>` | Enable the first available subtitle source, turn subtitles off, cycle off→sidecar→embedded tracks, load an external SRT/WebVTT file (spaces allowed), or extract embedded subtitle track N (0-based ordinal); returns state. An empty argument acts like `next`. |
| `pitch <on\|off\|toggle>` | Enable/disable pitch-preserving WSOLA time-stretch; restarts audio if playing; returns state. |
| `playlist` | Return state (including `playlist`). Subcommands: `playlist add <path>`, `playlist remove <index>` (not the current entry), `playlist clear` (keeps only the current entry), `playlist next|prev` (wrap), `playlist goto <index>`. |
| `repeat <off\|one\|all\|toggle>` | Repeat mode: `one` loops the current entry at EOF (same as `loop on`; `loop` is kept as an alias), `all` wraps the playlist, `toggle` cycles off→all→one→off. Returns state (`repeat`). |
| `shuffle <on\|off\|toggle>` | Shuffle playlist advancement at EOF (random non-repeating next entry; with repeat-all a single-entry playlist loops). Returns state (`shuffle`). |
| `chapter <n\|next\|prev>` | Jump to a container chapter start (0-based index or relative); chapter metadata is in state `chapters`; returns state. |
| `context [x y\|close]` | Open the compact right-click context menu at window pixel `(x,y)` (or the window centre when omitted), or close it (`close`). Needs a window; repaints and returns state. Useful for agents and for testing the GPU full-window overlay path. |
| `sub_scale <0.5..2.5>` | Subtitle size multiplier (session-only; 1.0 default), applies live to text/bitmap/ASS subtitles; returns state. |
| `sub_pos <0..100>` | Raise subtitles above the default position (0 = just above controls, 100 = high; session-only); returns state. |
| `queue <path>` | Append a path/URL to the playlist and return state (no argument just returns state). Also `queue` via CLI `--queue` and extra positional paths. |
| `track <n\|next\|prev>` | Switch the current playlist entry (opens it in place; preserves playing/paused state; `next`/`prev` wrap; manual `n`/`b` keys do the same); returns state. Note `next`/`prev` without `track` remain frame-step aliases. |
| `ui_scale <0.5..1.5>` | Set the control-bar/settings-panel UI size factor (0.7 = default 70% size), applies live, saves config; returns state. |
| `auto_hide <500..10000>` | Set the controls auto-hide delay in milliseconds, saves config; returns state. |
| `audio <on\|off\|toggle>` | Enable/disable audio output (stops or starts audio if playing), saves config; returns state. |
| `settings <open\|close\|toggle>` | Open/close/toggle the in-window settings panel (needs a window; headless returns `ok:false`); returns state. |
| `loop <on\|off\|toggle>` | Loop at EOF; returns state. |
| `zoom <fit\|fill\|actual>` | Change fit/fill/stretch/actual mode and repaint; returns state (`zoom` string). |
| `scaler <bilinear\|cubic\|toggle>` | Switch the GPU presenter scaler, rebuilds the GLES shader live if dmabuf presentation is active, saves the config, repaints; returns state (`scaler`). |
| `audio_lang <any\|<3-letter>\|next\|prev>` | Set the preferred audio language (saved), immediately selects the matching audio track for the current media (falls back to best/an ordinal 0) and restarts audio if playing; returns state. |
| `sub_lang <auto\|off\|any\|<3-letter>\|next\|prev>` | Set the subtitle preference (saved) and apply it immediately: auto = sibling sidecar, off = none, any = first embedded else sidecar, language = matching embedded track else sidecar; returns state. |
| `fullscreen <on\|off\|toggle>` | Toggle fullscreen; returns state. |
| `resize <WxH>` | Resize the window and repaint; returns state. |
| `frame <out.png>` | Save the currently displayed source-resolution frame as PNG. Reply `{"ok":true,"out":...,"position_ms":...,"frame_index":...}`. |
| `events <on\|off\|toggle>` | Toggle JSONL events on stdout. |
| `ping` | `{"ok":true,"pong":true}`. |
| `help` | Command list. |
| `quit` / `close` / `exit` | Reply `{"ok":true,"quitting":true}`, then the player exits and removes the socket. |

### State JSON (compact single line)

```json
{"ok":true,"event":"ready","pid":1234,"kind":"video","path":"clip.mp4",
 "width":1280,"height":720,"fps_num":30,"fps_den":1,
 "duration_ms":3000.000,"frame_dur_ms":33.333,
 "position_ms":1000.000,"position_ns":1000000000,"frame_index":30,
 "playing":true,"eof":false,"loop":false,"speed":1.0,
 "zoom":"fit","scaler":"cubic","fullscreen":false,"headless":false,
 "present":"shm","zero_copy":false,
 "socket":"/run/user/1000/bloodplayer-1234.sock",
 "window":{"open":true,"width":1280,"height":720,
           "video_x":0,"video_y":0,"video_w":1280,"video_h":720,
           "presented":3,"last_commit_ms":12.075,"last_presented_ms":18.248},
 "stats":{"frames_presented":3,"frames_dropped":0,"frames_decoded":1,
          "last_decode_us":5921,"last_sws_us":238,"last_present_us":1923},
 "media":{"codec":"h264","pix_fmt":"yuv420p","hw":false,"hw_api":"software","bit_rate":2852858,
          "has_audio":false,"rotation":0,"n_frames":90},
 "audio":{"active":false,"volume":1.0,"muted":false,"position_ms":null,"error":""},
 "audio_tracks":2,"audio_track":0,"preserve_pitch":true,
 "subtitles":{"active":true,"source":"sidecar","cues":42,"tracks":1,"choice":1,"scale":1.0,"pos":0.0},
 "recoveries":0,
 "playlist":{"index":0,"count":2,"items":["clip.mp4","next.mp4"]},
 "shuffle":false,"repeat":"off",
 "chapters":{"count":2,"current":0,"items":[{"index":0,"start_ms":0.000,"end_ms":1000.000,"title":"Intro"}]},
 "settings":{"ui_scale":0.7,"volume":1.0,"muted":false,"auto_hide_ms":2500,"audio":true,
             "scaler":"cubic","zoom":"fit","audio_lang":"any","sub_lang":"auto",
             "sub_scale":1.0,"sub_pos":0.0,
             "config":"/home/pitch/.config/bloodplayer/config","saved":false},
 "timing":{"ttff_commit_ms":12.075,"ttff_presented_ms":18.248,
           "prefetch_at_ms":0.051,"window_ready_ms":4.308,"first_frame_ms":9.533,
           "window_open_us":187,
           "ttff_commit_us":12075,"ttff_presented_us":18248,
           "prefetch_at_us":51,"window_ready_us":4308,"first_frame_us":9533}}
```

- `kind` is `"video"`, `"image"` or `"audio"`.  `position_ms`/`frame_index` describe the displayed
  frame; for audio-only media `width`/`height` are 0, `frame_index` stays 0, and the window
  renders a deep-ink backdrop (the audio position drives the timeline/UI at ~30 fps; without
  an active audio output a wall clock advances the position). `state_json` still reports
  `window.video_*` as the fitted backdrop rect. Audio-only controls stay visible while playing.
- `window` is absent when headless (`open:false`, widths 0).  `video_x/y/w/h` is the drawn
  frame rectangle inside the window buffer (letterbox aware); `video_w/h` equals the window
  size for fit.
- `timing` fields are `null` until known (e.g. `ttff_presented_ms` without presentation
  feedback or in headless mode).  `prefetch_at` is when the background open started;
  `window_ready` when Wayland setup finished; `first_frame` when the first decoded frame was
  ready; `ttff_commit`/`ttff_presented` are ages of the first commit / first presented
  feedback.
- `present` is `"shm"` or `"dmabuf"`; `zero_copy` is true when the last GPU-presented frame
  sampled VAAPI DRM_PRIME dmabufs directly (same-GPU topology) instead of downloading to NV12.
- `media.n_frames` is 0 for many containers (e.g. fragmented MP4/WebM).  `media.hw` is true
  when frames are decoded through hardware; `media.hw_api` is `"vaapi"`, `"nvdec"` or
  `"software"`. With `dmabuf` presentation, `zero_copy` is true when NVDEC frames go through
  CUDA↔GL interop or VAAPI frames are imported via DRM_PRIME (no CPU pixel copy); a fallback
  download + upload shows `zero_copy:false`.
- `audio` reports the audio output state: `active` is true while the audio stream is running
  (playing or after its track ended and carrying the clock to video EOF); `volume` is 0.0–2.0
  (the configured volume, preserved while muted; above 1.0 boosts with clipping); `muted` is
  the main-bar mute state (effective output is silent while true); `position_ms` is the audible
  media position in milliseconds (`null` when inactive); `error` is `""` unless audio failed
  (e.g. no PulseAudio/PipeWire server, missing `libpulse-simple.so.0`, no decoder), in which
  case the video continues silently on its local frame clock.  `--no-audio` and `--once` report
  `active:false`, `error:""`.
- `audio_tracks` is the number of audio streams in the opened media, `audio_track` the active
  0-based ordinal, `preserve_pitch` the WSOLA time-stretch flag.  `subtitles` reports whether
  a subtitle track is active, its `source` (`""`, `"sidecar"`, `"embedded:N"`), cue count and
  embedded track count, and the cycle `choice` (0 off, 1 sidecar, 2+ embedded N).
  `recoveries` counts mid-stream reopen/resume recoveries for the current media handle.
  `playlist` has the current `index`, total `count` and `items` paths; `shuffle`/`repeat`
  report playlist modes and `chapters` lists container chapters with the current index
  (`null` before the first chapter).
- `stats.frames_presented` counts video-frame presentations (seeks, resizes and event-driven
  repaints also call present); paused play-button fluid animation frames use a UI-only repaint
  path and are not added to it, though `window.presented` still counts their compositor commits.
- `settings` is the persistent configuration: `ui_scale` (0.5–1.5 control size factor),
  `volume` (0–2), `muted` (main-bar mute toggle), `auto_hide_ms` (controls auto-hide delay),
  `audio` (audio output enabled), `config` (resolved config file path) and `saved` (true once
  this session has written the config).  `--volume`/`--no-audio` override the loaded values for
  the session without changing `saved` or the file.

### Pointer controls (in-window UI)

While the window is open the native host handles `wl_pointer` input itself and turns clicks
and drags into the same session transitions as keyboard/control commands:

- the play button is a software blood-fluid drop styled after the site's WebGL liquid: a
  glossy ruby metaball blob (wine shadows, bright red rim, wet paper specular, grain sparkle),
  floating shaded droplets, splash orbs and drifting ember dust.  The play triangle / pause
  bars are punched out of the liquid as holes (the bar/video shows through, with a dark wet
  bevel around the cut) instead of being drawn as a paper overlay.  Hovering wakes it with a
  slowly building wobble; pressing starts a soft viscous volume-pulse spring (the blob swells
  gently to a peak around 0.3–0.5 s and relaxes over ~1 s; nothing grows on the click frame)
  and queues 12 splash beads that emerge one by one over ~0.25 s, each growing from a tiny
  bead, while grabbing the blob. A short click (released under 350 ms without dragging) toggles play/pause on release.
  Holding (≥ 350 ms) or dragging pulls/stretches the blob toward the pointer (a liquid neck
  connects it to its home) and releasing springs it back without toggling playback.
  While paused, the window repaints only the UI at ~50 fps while the fluid is awake
  (hovering, being pulled, splashing or settling); those UI-only animation repaints do not
  increment `stats.frames_presented`. Clicking anywhere else on the video toggles play/pause.
- press and drag on the timeline → pause while scrubbing, seek continuously (fraction of
  duration), resume on release if it was playing before the drag
- click the speed stamp → opens a pop-up list of speeds (`0.25x`, `0.5x`, `0.75x`, `1x`,
  `1.5x`, `2x`, `4x`); click an entry to switch to it.  Esc, a click outside the list or the
  pointer leaving the window closes it.
- hover the speaker stamp (left of the speed stamp) → a narrow ink-stamp **volume flyout
  pops up vertically above it**: a dark-wine glass tube filled from the bottom with a glossy
  ruby vertical liquid column (paper specular streak down the left, grain glints) and a
  glossy drop handle at the level.  No horizontal space is reserved in the bar (duration sits
  directly beside the speaker); the popup slightly overlaps the speaker stamp.  The flyout
  stays open while the pointer moves up from the speaker onto it (including while dragging),
  and once open it has a sticky padded margin around the flyout + speaker (10u ≈ 14 px at
  720p, scaling with UI size) so it only hides after the pointer moves farther away or onto
  another control (play, timeline, speed, settings); when hidden, the area above the speaker
  is ordinary video/overlay space and does not respond to volume clicks.
- click the speaker stamp → toggle mute; the stamp turns into a red ink stamp with a slash
  while muted (also shown when volume is 0), otherwise shows a paper speaker with blood-red
  sound arcs (one arc below 60%, two at ≥60%)
- press or drag vertically in the revealed volume flyout → set volume 0–200% in 1% steps
  (top = 200%, bottom = 0%; a paper notch marks 100% unity, above it is boost; live while
  dragging; any value > 0 unmutes); the glossy vertical liquid level and drop handle track the
  value (stream dims while muted).  Dragging is saved when released; clicking inside the
  flyout without moving also saves on release.
- mouse wheel over the window → volume ±5% per notch (0–200%, saved immediately, > 0 unmutes);
  Shift+wheel → seek -5 s / +5 s per notch; horizontal wheel → seek ±5 s.
- right click → compact ink context menu anchored at the pointer: Play/Pause, Mute, Next
  Track, Audio Track, Subtitles, Fullscreen, Settings (the Audio Track row advances to the
  next audio stream when the file has more than one). Hovering a row turns it into a red ink stamp; left
  click activates it (Subtitle row cycles off → sidecar → embedded), Esc, right-click again,
  a click outside or pointer-leave closes it. While open it sits above everything and the GPU
  overlay strip covers the full window so it can be placed anywhere over the video.
- drag a media file from a file manager onto the window (Wayland `wl_data_device_manager`,
  `text/uri-list` or `text/plain` absolute path, `file://` URIs and `%20` decoded) → append it
  to the playlist and open/play it immediately.
- click the sliders stamp at the far right → opens the settings panel above the bar:
  `UI SIZE -/+` (50–150%, 5% steps), `VOLUME -/+` (0–200%, 5% steps), `AUTO-HIDE -/+`
  (0.5–10.0 s, 0.5 s steps), `SCALER -/+` (CUBIC/BILINEAR), `ZOOM -/+` (FIT/FILL/ACTUAL),
  `SUB SIZE -/+` (50–250%, 10% steps), `SUB POS -/+` (0–100, 10 steps), `AUDIO LANG -/+`
  (ANY/ENG/JPN/…), `SUB LANG -/+` (AUTO/OFF/ANY/ENG/JPN/…), a `SAVED` indicator and `CLOSE`.  There is no audio on/off row:
  sound is controlled by the speaker/mute button and volume; `ctl audio on|off` remains an
  agent/benchmark switch, not a settings-panel row.  Every
  button press applies the change live, writes the config file and repaints.  Esc, `CLOSE`, the
  settings stamp, or a click outside the panel closes it; clicks inside the panel (outside
  buttons) are swallowed so they never toggle playback.  `ctl settings open|close|toggle` does
  the same without a pointer.
- styling follows blood-lang.org: `#0a0a0c` ink scrim with a ragged blood-red hairline,
  `#e0201e` ink-stamped speed/settings/mute buttons, selected list rows, settings buttons and
  glossy liquid blood timeline/volume streams, real **Anton** display glyphs (pre-rasterized
  alpha masks; no runtime font library), and blood-drop play/pause button, volume handle and
  list bullets.
- the playback timeline and the hover-revealed volume slider are rendered as glossy liquid
  **blood streams** sharing the same look: an unplayed dark-wine glass groove; a ruby liquid
  column with slowly undulating top/bottom edges, a cylindrical wine→blood→paper specular
  gradient (site-fluid palette), grain sparkles/glints riding the highlight band, a meniscus
  bulge at the front, small shaded glossy beads clinging to the stream edges (revealed as the
  front passes), and a small glossy blood-drop handle at the front (main bead + taper + tip
  with a wet glint).  Timeline hit/fraction geometry is unchanged; extra end clearance keeps
  the drop handle off the time readouts at 0%/100%.  The volume slider uses the same stream
  renderer as a vertical tube inside a popup above the speaker, dims its liquid while muted
  and is only drawn while open; the GPU overlay strip grows to include the flyout top.
- controls are drawn for video (timed or live duration 0; live streams keep play/mute/settings
  controls and timeline seeking is ignored), are always visible while paused or while the
  speed list / settings panel / context menu is open, and while playing are visible for
  `auto_hide_ms` (config, default 2500 ms) after the pointer enters/moves or while a control
  is hovered/dragged.  In fullscreen the controller auto-hides the same way and the pointer
  cursor is hidden while the controller is hidden.  `cursor-shape-v1` selects pointer/default
  shapes when available; otherwise a small built-in ARROW cursor surface is used.  Still
  images have no control bar.
- plain subtitles are drawn on a rough ink plate with ragged blood-red rules above the control
  bar (wrapped to ~82% window width, up to 4 lines, Anton uppercase glyph masks; ASS/HTML tags
  stripped, UTF-8 non-ASCII treated as spaces).  In the full build, ASS/SSA sidecars and
  embedded tracks are rendered by libass into an RGBA bitmap layer (colours/fonts/outlines/
  positioning), and bitmap cues (PGS/VobSub/DVB) are composited into the same layer; bitmaps
  are scaled to fit and drawn instead of the text plate.  Subtitles scale with `sub_scale` and
  rise with `sub_pos`; the band is included in the shm frame and grows the GPU overlay strip.

### Config file

Settings are stored as `key=value` lines at `--config PATH`, else `$BLOODPLAYER_CONFIG`, else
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

Unknown keys and invalid/out-of-range values are ignored (defaults apply).  Every successful
settings action from the panel, the main-bar mute/volume controls (volume saves on release) or
the `ui_scale` / `volume` / `mute` / `auto_hide` / `audio` / `scaler` / `zoom` / `audio_lang` / `sub_lang` / `sub_scale` / `sub_pos` commands rewrites this file (creating
parent directories as needed) and sets `settings.saved:true`.
Run tests with `BLOODPLAYER_CONFIG` pointing at a temporary file so the real config is never
touched.

### Events (`--events`)

- First line: the `ready` state object (`"event":"ready"`).
- `{"event":"presented","presented_ms":18.248,"ttff_presented_ms":18.248}` — first
  compositor presentation feedback after `ready` was printed.
- `{"event":"track","index":1,"path":"next.mp4","duration_ms":2000.000}` — playlist switched
  to another entry (`track`/`playlist` command, key, drop, or automatic advance at EOF).
- `{"event":"eof","position_ms":2966.666,"frame_index":89}` — playback reached the end (no loop
  and no next playlist entry).
- `{"event":"closed","position_ms":...}` — session is exiting.

## `bench`

`bloodplayer bench <path> [--repeat N] [--warm N] [--size WxH] [--threads MODE]
[--hw MODE] [--slow-open] [--zoom fit|actual] [--json]`

- `cold.runs`: `N` (default 1) freshly spawned `play --once --no-socket` processes.  `wall_ms`
  is measured by the parent from spawn to child exit (includes loader + Blood init + cleanup);
  `ttff_commit_ms`, `ttff_presented_ms`, `first_frame_ms`, `window_ready_ms`,
  `prefetch_at_ms` are the child's own timings.  `prefetch_ms = first_frame - prefetch_at`.
- `warm.runs`: `N` (default 2) in-process open/present cycles reusing the process.  Timings
  are relative to the start of each cycle and include `window_open_ms` and `present_ms`.
- Each group has a `summary` with `min_ms`, `median_ms`, `mean_ms`, `max_ms`, `n` (or `null`
  if no run produced that metric, e.g. warm presentation feedback on a headless monitor).

Use `scripts/bloodplayer bench ...` so the spawned windows automatically land on the Hyprland
virtual monitor.  On a headless compositor output the `presented` timestamp is still delivered
but quantised by the virtual 60 Hz refresh (and occasionally delayed); treat `ttff_commit_ms`
as the deterministic ordering metric, and `ttff_presented_ms` as the real display-refresh
latency on a physical output.

## Agent recipes

```sh
# Inspect without a window
./scripts/bloodplayer probe clip.mp4 | jq .
./scripts/bloodplayer frame clip.mp4 --at f45 --out /tmp/f45.png

# Open paused off-screen, drive, inspect, clean up
./scripts/bloodplayer vrun play clip.mp4 --paused --socket /tmp/bp.sock --events &
./scripts/bloodplayer ctl /tmp/bp.sock seek 1.5s
./scripts/bloodplayer ctl /tmp/bp.sock frame /tmp/shot.png
./scripts/bloodplayer ctl /tmp/bp.sock quit

# One-shot timing
./scripts/bloodplayer bench clip.mp4 --repeat 5 --warm 0

# Headless loop / eof checks
./target/bloodplayer play clip.mp4 --headless --loop --speed 4 --auto-exit-ms 500 --events --no-socket

# Playlist + subtitles + audio track + pitch-preserving speed
./scripts/bloodplayer vrun play clip.mp4 --queue next.mp4 --socket /tmp/bp.sock --events &
./scripts/bloodplayer ctl /tmp/bp.sock sub embedded 0
./scripts/bloodplayer ctl /tmp/bp.sock audio_track next
./scripts/bloodplayer ctl /tmp/bp.sock speed 2
./scripts/bloodplayer ctl /tmp/bp.sock volume 1.5
./scripts/bloodplayer ctl /tmp/bp.sock track next
./scripts/bloodplayer ctl /tmp/bp.sock playlist
```
