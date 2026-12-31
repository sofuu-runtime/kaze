# kaze-compress (Plan 36 E3)

Opt-in gzip / deflate / zstd. Links system `zlib` and, when present, `libzstd`.
Missing zstd fails closed with `E_EXT_COMPRESS_UNSUPPORTED`.

Every decompress call requires an explicit `max_out_bytes` cap. Exceeding the
cap raises recoverable `E_EXT_COMPRESS_LIMIT`. Truncated or trailing garbage
fails with `E_EXT_COMPRESS_FRAME`.

`targets` include `native` and `wasm32`. wasm32 uses Emscripten zlib; zstd stays
optional and fail-closed on wasm.
