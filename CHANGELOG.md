# Changelog

## 0.2.0 — 2026-12-31

### Added

- Two build flavours: bundled minimal static FFmpeg (`plasma`) and system-FFmpeg
  `plasma-full` (the Linux distro-VLC model), with `build-full`, `run-full`, `vrun-full`,
  `PLASMA_FLAVOR=full` and `--scaler`.
- Audio-only playback (`kind:"audio"`) with embedded cover-art backdrops or an ink/wine
  glow, timeline seeking, speed, loop/playlist support.
- Subtitles: sidecar SRT/WebVTT auto-detection and `--sub`; embedded SubRip/ASS/SSA/WebVTT
  and MP4 timed text (`mov_text`); styled ASS/SSA via optional libass in the full build;
  bitmap subtitle rects (PGS/VobSub/DVB); `sub_scale`/`sub_pos` size and position control.
- Multi-track audio with `audio_lang` preference and live `audio_track` switching.
- Playlists (`--queue`, `--playlist`, extra paths, `queue`, `playlist`, `track`), repeat and
  shuffle modes, container chapters (`chapter`, PageUp/PageDown).
- Pitch-preserving speed via built-in streaming WSOLA time-stretcher; `--no-pitch` fallback.
- Volume 0–200% (boost with clipping), wheel volume, shift/horizontal-wheel seek.
- Wayland drag-and-drop file opening, compact right-click context menu, fullscreen
  controller/cursor auto-hide, zoom `fill`/`stretch`.
- Network URLs (HTTP/HTTPS/HLS in core; full inherits system FFmpeg protocols), reconnect and
  mid-stream recovery (`recoveries`), live duration-0 stream controls.
- GPU quality scaler authored in Blood (`src/scaler.blood`): default cubic Catmull-Rom 4×4
  with downscale prefilter, live-switchable bilinear.
- Settings panel: UI SIZE, VOLUME, AUTO-HIDE, SCALER, ZOOM, SUB SIZE, SUB POS, AUDIO LANG,
  SUB LANG; all persistent in the config file.
- `ctl context` for opening the context menu; `ctl sub_scale`, `sub_pos`, `audio_lang`,
  `sub_lang`, `repeat`, `shuffle`, `chapter`.

### Fixed

- Stale `wl_data_offer` pointer on clipboard selection could send `wl_data_offer.destroy`
  (opcode 2) to a recycled `wl_buffer` id (drag-and-drop crash).
- dmabuf overlay buffer was sized before publishing context-menu state, overflowing on
  right-click; context state is now published before height allocation.

### Distribution

- Renamed the project, binaries, package, config path, environment variables and FFI symbols
  from `bloodplayer` to **`plasma`** (a media player written in Blood).
- MIT project license; third-party license texts and FFmpeg source/relinking offer.
- `scripts/package.sh` builds reproducible source and binary tarballs with SHA-256 sums,
  desktop file, SVG icon, man page and install script.
- GitHub Actions CI workflow for Arch Linux container builds/tests.
