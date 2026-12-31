# kaze-ffmpeg (Plan 36 E4b)

Strictly optional, separate package. Never vendored, never linked by default,
never pulled into `bin/kaze` or `dist/kaze_kir_rt.c`.

## Modes

1. **System `libav*` C link** — opt-in via
   `system_libs = ["avformat", "avcodec", "avutil", "swscale", "swresample"]`.
   In-process probe / demux requires `needs: media` and `needs: memory` (`fs`
   maps to the existing `memory` filesystem family).
2. **Fail closed** — if the system libraries are absent, calls raise
   `E_EXT_FFMPEG_UNAVAILABLE`. The CLI still compiles the stub shim so a
   project can declare the package without crashing the toolchain.

## Licensing

FFmpeg is LGPL/GPL depending on the build. Compliance belongs to the consuming
application, not to MIT-licensed core Kaze. Do not bundle FFmpeg into core.
