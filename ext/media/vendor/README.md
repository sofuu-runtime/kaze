# ext/media/vendor

Plan 36 prefers audited single-header codecs here (`stb_image`,
`stb_image_write`, `dr_wav`). `stb_image.h` was copied from
`~/llama.cpp/vendor/stb/stb_image.h` because that file was already on this
machine. `dr_wav.h` was not found. Downloads during a build are forbidden.
The media shim still uses system libpng, libjpeg, and optional libwebp.
Plan 39 expanded the in-tree WAV codec to PCM 8/16/24/32, IEEE float 32, and
`WAVE_FORMAT_EXTENSIBLE` PCM/IEEE.
