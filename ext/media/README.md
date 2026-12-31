# kaze-media (Plan 36 E4a)

Opt-in PNG, JPEG, optional WebP, and WAV/PCM.

Plan 36 prefers vendored MIT/public-domain `stb_image`, `stb_image_write`, and
`dr_wav` under `ext/media/vendor/`. `stb_image.h` was copied in Plan 37.
`dr_wav.h` was not found, and downloads at build time are forbidden, so this
package links the system `libpng` / `libjpeg` / optional `libwebp` and
implements WAV locally. Plan 39 expanded that in-tree codec to PCM 8/16/24/32,
IEEE float 32, and `WAVE_FORMAT_EXTENSIBLE` PCM/IEEE.

Capability: `needs: media`. Header bombs (`65536x65536`) and oversized buffers
are rejected with `E_EXT_MEDIA_LIMIT` before decode allocation.

`media_to_tensor` returns a flat F32 `[C, H, W]` list in `[0, 1]`.
`media_wav_frames` windows PCM for `lib/dsp.kaze`.
