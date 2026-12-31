# Kaze Standard Library (v1.0)

Canonical, composable Kaze modules. Every file is a normal module: `use` it,
merge its `needs:`, and select a routine with `--entry` or let its hooks run.
The three robotics modules below are the original mission library; the data,
text and wire-format modules are used by both missions and ordinary programs.

| Module | Provides | Needs |
| :--- | :--- | :--- |
| `lib/safety.kaze` | Low-battery and link-loss RTL hooks, both best-effort | `drone`, `log` |
| `lib/guardrail.kaze` | `filter user_prompt(prompt)` — length + secret checks | `policy` |
| `lib/survey.kaze` | `action eight_point_survey()` — arm, climb, 8 waypoints, RTL | `drone`, `log` |

### Data, text and wire formats

These modules are self-contained (`needs:` is empty, except `lib/assert.kaze`
which needs `log`). Each has a suite under `tests/stdlib/`;
`bash scripts/stdlib-test.sh` runs every suite in that directory (one hundred
twenty-two today) on C99, native QBE, and KAZEBC2. The format-5 bytecode
writer is a separate surface and is not claimed here.

| Module | Provides | Notes |
| :--- | :--- | :--- |
| `lib/vector.kaze` | `vector_new/push/get/set/size`, slice, search, sort helpers | dynamic vectors over lists |
| `lib/text.kaze` | `text_length/char_at/slice/index_of/contains/split/trim/replace`, `text_is_num/parse_num/to_num/fixed` | fallible indexes always carry `otherwise`; numeric helpers accept signed/scientific decimal text and format half-to-even |
| `lib/map.kaze` | `map_new/set/get/has/delete/keys/size` | linear-probing hash map, deterministic order |
| `lib/ring.kaze` | `ring_new/push/pop/peek/size/full` | fixed capacity, never resizes |
| `lib/json.kaze` | `json_parse`, `json_stringify`, `JVal` accessors | strict RFC 8259, depth 64, ordered members |
| `lib/crc.kaze` | `crc16_ccitt`, `crc16_xmodem`, accumulate/step forms | table-free, 16-bit |
| `lib/protobuf.kaze` | varint, zigzag, `field_varint/bytes`, decode | schema-free wire format |
| `lib/mavlink.kaze` | `mavlink2_frame`, `mavlink2_parse` | MAVLink 2.0, unsigned frames |
| `lib/sha256.kaze` | `sha256`, `sha256_hex`, `sha256_of_bytes` | FIPS 180-4 |
| `lib/sha512.kaze` | `sha512`, `sha512_hex` | 64-bit words as `[hi, lo]` pairs |
| `lib/hmac.kaze` | `hmac_sha256`, `hmac_sha256_hex`, `hmac_sha256_bytes` | RFC 2104, 64-byte block; byte form feeds HKDF/PBKDF2 |
| `lib/ed25519.kaze` | `ed25519_verify`, `ed25519_verify_bytes` | RFC 8032 verification only; signing lives in `ext/crypto` |
| `lib/regex.kaze` | `regex_full_match`, `regex_search`, `regex_find_all`, `regex_replace`, `regex_group*` | bounded subset with capture groups, extraction & replacement |
| `lib/http.kaze` | `http_get`, `http_post`, `http_head`, `http_header`, `http_header_map`, `HttpResponse` | C path only; needs `KAZE_HTTP=1` and allowlist |
| `lib/path.kaze` | `path_join/dirname/basename/ext/stem/normalize/is_abs` | pure string math; no filesystem syscalls |
| `lib/csv.kaze` | `csv_parse`, `csv_parse_row`, `csv_format_row`, `csv_format` | RFC 4180; bounded rows/cols; unclosed quote is a record |
| `lib/toml.kaze` | `toml_parse`, `toml_get_str/num/bool/list` | practical subset: tables, inline tables, multiline strings, datetime text, arrays of tables |
| `lib/uuid.kaze` | `uuid_v4`, `uuid_v7`, `uuid_from_seed`, `uuid_is_valid`, `uuid_parse`, `uuid_format` | `uuid_v4`/`uuid_v7` use `os_random_bytes` and fail closed without a CSPRNG |
| `lib/datetime.kaze` | `dt_from_unix/to_unix/format_iso/parse_iso/with_offset/parse_iso_offset/format_offset` | UTC Gregorian math on `lib/time.kaze`; offsets are explicit `+HH:MM` / `-HH:MM` |
| `lib/cli.kaze` | `cli_has_flag`, `cli_flag_text/num`, `cli_subcommand`, `cli_usage` | `--arg` then `AGENT_<PARAM>` |
| `lib/assert.kaze` | `assert_eq/true/false/near`, `tally_new`, `tally_done` | needs `log`; shared stdlib test tally |

Opt-in native packages live under [`ext/`](../ext/README.md): Plan 36 `kaze-sqlite`, `kaze-compress`, `kaze-media`, optional `kaze-ffmpeg`; the Plan 37 packages (`kv`, `archive`, `watch`, `tls`, `http_server`, `websocket`, `dns`, `unix_sock`, `process`, `signal`, `term`, `user`, `crypto`, `os_cert`, `serial`, `gpio_host`, `font`); and the Plan 38 packages (`tcp`, `udp`, `osinfo`, `flock`, `rlimit`, `syslog`, `netiface`, `disk`, `pty`, `xattr`, `lz4`, `brotli`, `lzma`, `bzip2`, `tiff`, `mqtt`, `redis`). Plan 39 made every stdlib suite run on C99, native QBE, and KAZEBC2, and wired `lib/option.kaze` and `lib/result.kaze` to language tagged sums. They are not part of core `lib/` and never link into `bin/kaze`.

### Plan 37 pure-Kaze modules

| Module | Provides | Notes |
| :--- | :--- | :--- |
| `lib/set.kaze` | `set_new/add/has/delete/union/intersect/items/size` | deterministic text keys |
| `lib/queue.kaze` | `queue_new/push/pop/peek/size/empty` | bounded FIFO |
| `lib/deque.kaze` | `deque_new/push_front/push_back/pop_front/pop_back/size` | bounded |
| `lib/sort.kaze` | `sort_nums`, `sort_texts`, `binary_search_num/text`, `unique_texts`, `reverse_list` | stable insertion sort |
| `lib/iter.kaze` | `iter_map_num`, `iter_filter_num`, `iter_fold_num`, `iter_zip`, `iter_enumerate`, `iter_take`, `iter_drop` | explicit bounds |
| `lib/cmp.kaze` | `cmp_num`, `cmp_text`, `cmp_bool` | `-1/0/1` |
| `lib/unicode.kaze` | `unicode_nfc`, `unicode_casefold`, `unicode_grapheme_count`, `unicode_is_letter` | bounded Latin + combining marks; no locale |
| `lib/fmt.kaze` | `fmt_apply`, `fmt_pad`, `fmt_hex` | `{name}` replacement |
| `lib/bytes.kaze` | `bytes_from_text`, `bytes_to_text`, `bytes_concat`, `bytes_slice`, `bytes_eq`, `bytes_hex` | NUL-safe byte lists |
| `lib/jsonl.kaze` | `jsonl_parse`, `jsonl_format` | one JSON value per line |
| `lib/ini.kaze` | `ini_parse`, `ini_get` | sections, keys, comments |
| `lib/yaml.kaze` | `yaml_parse`, `yaml_get_str/num/bool` | maps, lists, scalars, comments |
| `lib/xml.kaze` | `xml_parse`, `xml_text`, `xml_attr` | no DTD; limited entities |
| `lib/msgpack.kaze` | `msgpack_encode/decode` | nil/bool/int/text/bin/array/map |
| `lib/cbor.kaze` | `cbor_encode/decode` | same value set as msgpack |
| `lib/pdf.kaze` | `pdf_extract_text` | uncompressed streams; fail closed if encrypted |
| `lib/rand.kaze` | `rand_bytes`, `rand_int`, `rand_shuffle` | CSPRNG; fail closed without OS RNG |
| `lib/hkdf.kaze` | `hkdf_sha256`, `crypto_eq` | RFC 5869; `crypto_eq` wraps `ct_eq` |
| `lib/pbkdf2.kaze` | `pbkdf2_hmac_sha256` | RFC 8018; iteration cap |
| `lib/pem.kaze` | `pem_decode`, `pem_encode` | PEM blocks; no TLS |
| `lib/stats.kaze` | `stats_mean/variance/percentile/histogram` | finite inputs only |
| `lib/bits.kaze` | `bits_popcount`, `bits_rotl/rotr`, `bits_pack_u16/u32`, `bits_unpack_u16/u32` | pure values |
| `lib/result.kaze` | `result_ok/err/is_ok/unwrap_or/error` | language `Result` tagged sums |
| `lib/log.kaze` | `log_info/warn/error/debug`, `log_redact` | structured fields; secret redaction |
| `lib/testing.kaze` | `testing_temp_dir`, `testing_golden` | on top of `assert` + `fs` |
| `lib/bench.kaze` | `bench_start/stop/report` | monotonic timers |
| `lib/schema.kaze` | `schema_check_json` | required keys, types, max depth |
| `lib/semver.kaze` | `semver_parse/compare/satisfies` | `MAJOR.MINOR.PATCH` |
| `lib/glob.kaze` | `glob_match` | `*` and `?`; no filesystem walk |
| `lib/mime.kaze` | `mime_of_ext`, `mime_ext_of` | extension map |
| `lib/env.kaze` | `env_get`, `env_has` | allowlisted names |
| `lib/stdio.kaze` | `stdio_read_line`, `stdio_write_err`, `stdio_isatty` | `needs: memory` |

### Plan 38 pure-Kaze modules

| Module | Provides | Notes |
| :--- | :--- | :--- |
| `lib/ascii.kaze` | `ascii_is_digit/alpha/alnum/space/upper/lower`, `ascii_to_upper/lower` | byte-oriented; no locale |
| `lib/base32.kaze` | `base32_encode/decode` | RFC 4648; padding required on decode |
| `lib/base58.kaze` | `base58_encode/decode` | Bitcoin alphabet; bounded input |
| `lib/html.kaze` | `html_escape/unescape` | `& < > " '`; no tag soup parser |
| `lib/qp.kaze` | `qp_encode/decode` | quoted-printable; soft line breaks |
| `lib/punycode.kaze` | `punycode_encode/decode` | RFC 3492; bounded labels |
| `lib/utf16.kaze` | `utf16_encode/decode` | UTF-16BE/LE byte lists; surrogate pairs |
| `lib/template.kaze` | `template_apply` | `{{name}}` replacement |
| `lib/slug.kaze` | `slugify` | ASCII slug |
| `lib/wrap.kaze` | `wrap_text` | word wrap at a column |
| `lib/ansi.kaze` | `ansi_fg/bg/reset/strip` | SGR codes |
| `lib/table.kaze` | `table_render` | ASCII table |
| `lib/diff.kaze` | `diff_lines` | unified-style line diff |
| `lib/edit.kaze` | `edit_distance` | Levenshtein; bounded lengths |
| `lib/crc32.kaze` | `crc32`, `crc32_hex` | IEEE CRC-32; `"123456789"` is `cbf43926` |
| `lib/sha1.kaze` | `sha1`, `sha1_hex` | checksum/legacy only |
| `lib/md5.kaze` | `md5`, `md5_hex` | checksum only; never a password hash |
| `lib/fnv.kaze` | `fnv1a32`, `fnv1a64` | FNV-1a |
| `lib/hmac512.kaze` | `hmac_sha512`, `hmac_sha512_hex` | RFC 2104 over SHA-512 |
| `lib/jwt.kaze` | `jwt_sign_hs256`, `jwt_verify_hs256`, `jwt_payload` | HS256 only |
| `lib/totp.kaze` | `totp_sha1` | RFC 6238; explicit unix time |
| `lib/ulid.kaze` | `ulid_make`, `ulid_is_valid` | Crockford Base32; CSPRNG |
| `lib/httpparse.kaze` | `http_parse_request/response` | no sockets |
| `lib/cookie.kaze` | `cookie_parse`, `cookie_get`, `cookie_format` | Cookie / Set-Cookie subset |
| `lib/form.kaze` | `form_parse`, `form_get`, `form_encode` | `application/x-www-form-urlencoded` |
| `lib/multipart.kaze` | `multipart_parse` | mandatory boundary |
| `lib/ip.kaze` | `ip_parse_v4/v6`, `ip_in_cidr` | text in, record out |
| `lib/dnspkt.kaze` | `dnspkt_encode_query`, `dnspkt_decode` | no resolver |
| `lib/wsframe.kaze` | `wsframe_encode/decode` | RFC 6455 frame codec |
| `lib/mqtt.kaze` | `mqttpkt_encode_connect/publish`, `mqttpkt_decode` | MQTT 3.1.1 codec; no sockets |
| `lib/nmea.kaze` | `nmea_parse`, `nmea_checksum_ok` | GGA/RMC |
| `lib/lru.kaze` | `lru_new/get/put/size` | bounded capacity |
| `lib/bloom.kaze` | `bloom_new/add/has` | FNV double hash |
| `lib/counter.kaze` | `counter_new/add/get/items` | text keys |
| `lib/bag.kaze` | `bag_new/add/count/items` | multiset |
| `lib/bitset.kaze` | `bitset_new/set/get/popcount` | pure bit list |
| `lib/graph.kaze` | `graph_new/add_edge/bfs/has_edge` | unweighted |
| `lib/num.kaze` | `num_gcd/lcm/clamp/parse_int/mod` | integer helpers |
| `lib/bigint.kaze` | `bigint_from_text/to_text/add/cmp` | base-10000 limbs |
| `lib/decimal.kaze` | `decimal_parse/format/add` | fixed scale |
| `lib/geo.kaze` | `geo_haversine_m` | metres |
| `lib/dotenv.kaze` | `dotenv_parse`, `dotenv_get` | no ambient env dump |
| `lib/props.kaze` | `props_parse`, `props_get` | Java `.properties` subset |
| `lib/ignore.kaze` | `ignore_match` | gitignore subset |
| `lib/calendar.kaze` | `cal_weekday`, `cal_iso_week`, `cal_add_days` | UTC civil math |
| `lib/cron.kaze` | `cron_parse`, `cron_matches` | five-field |
| `lib/markdown.kaze` | `md_to_html` | headings, paragraphs, code, links |
| `lib/rss.kaze` | `rss_parse` | channel + items |
| `lib/plist.kaze` | `plist_parse` | XML plist subset |
| `lib/robots.kaze` | `robots_parse`, `robots_allowed` | Allow/Disallow |
| `lib/email.kaze` | `email_parse` | `local@domain` |
| `lib/color.kaze` | `color_parse_hex`, `color_format_hex` | `#RRGGBB` |
| `lib/option.kaze` | `option_some/none/is_some/unwrap_or` | language `Option` tagged sums |

`lib/regex.kaze` evaluates reachable state sets without backtracking. It supports
literals, `.`, classes (`[a-z]`, `[^...]`), `\d \w \s \D \W \S \n \t \r`, hex
and Unicode escapes (`\xHH`, `\uHHHH`, `\u{...}`), capture groups `(...)` and
non-capturing groups `(?:...)`, group extraction (`regex_group`, `regex_group_span`,
`regex_group_count`), group replacement (`$0`..`$9`, `\0`..`\9`, `$$`), alternation,
quantifiers `* + ?`, and anchors `^` and `$`. Code points are handled via Unicode
escapes and `regex_is_utf8_boundary`. Counted repetition, lookaround, and backreferences
are typed syntax errors. Work is bounded by a step budget (`E_REGEX_BUDGET`), a
1024-byte pattern ceiling, and a 1 MiB text ceiling.

`lib/http.kaze` is a wrapper over the host's `http_fetch` builtin, so a program
that uses it must be run as C (`emit-c` / `kaze-host run`); `compile` refuses it
because format 5 has no HTTP opcode. The host grants the network explicitly:
`KAZE_HTTP=1`, an allowlist in `KAZE_HTTP_ALLOW`, a body ceiling in
`KAZE_HTTP_MAX_BYTES`, and an optional `KAZE_HTTP_CAINFO` bundle. Hostnames are
resolved and validated via `getaddrinfo` and `CURLINFO_PRIMARY_IP` to block
private/reserved IPs (127.0.0.0/8, 10.0.0.0/8, 172.16.0.0/12, 192.168.0.0/16,
169.254.0.0/16, ::1) preventing SSRF and DNS rebinding attacks unless explicitly
granted. Structured response headers are accessible via `http_header_map`. An HTTP
error status is data (`ok` is true, `status` is 404), not a transport failure.

### Filesystem and dataset preparation (Plan 23)

| Module | Provides | Needs |
| :--- | :--- | :--- |
| `lib/fs.kaze` | `read_file`, `write_file`, `append_file`, `exists`, `size_bytes`, `mkdir_p`, `fs_error`, `list_dir`, `walk`, `stat_kind`, `mtime`, `remove_file`, `rename_path`, `copy_file`, `cwd`, `chdir`, `temp_dir`, `mode`, `chmod`, `symlink`, `readlink`, `temp_file`, `rmdir` | `memory`; walk is bounded and does not follow symlinks |
| `lib/data.kaze` | `csv_open`, `csv_named_open`, `csv_set_scaler`, `csv_prepare_split`, `tokens_open`, `jsonl_open`, `next_batch`, `batch_x`, `batch_y` | `memory` |

`write_file` stages `<path>.tmp.<pid>` and renames into place; `mkdir_p` is a
recursive `mkdir -p` that refuses a regular file in the way. `csv_named_open`
resolves feature columns by header name in any order, maps string labels via a
`label_names` list (`[]` means a numeric target), rejects unknown labels, and
can apply a train-fit scaler through `csv_set_scaler`. `csv_prepare_split`
performs a seeded stratified or uniform split, fits mean/pstdev on the train
split only (`sd = 0 -> 1`), normalises and writes both artifacts atomically, and
returns `[ok, train_rows, test_rows, classes, means, stds]`. The whole path is
pure `.kaze`; `scripts/phase23/phase23-gates.sh` covers capability enforcement,
atomic-write hygiene, both numeric-text engines and an independent Python
parity check of the split and statistics.

### Binary I/O, bitplanes and the async block queue (Plan 24)

| Module | Provides | Needs |
| :--- | :--- | :--- |
| `lib/bin.kaze` | `bin_buf_new/free/len/get/set/slice`, `bin_read_all`, `bin_write_all`, `bin_open/write/close`, `bin_pread/pread_into/pwrite`, `bin_mmap`, `bin_crc32c`, `bin_sync`, `bin_error` | `memory` |
| `lib/bit.kaze` | `bit_new/free/wrap/wrap_at/clear`, `bit_get/set/popcount`, `bit_popcount_masked/diff`, `bit_popcount_dot/diff_rows`, `bit_store/load`, `bit_error` | `memory` |
| `lib/ioq.kaze` | `ioq_open`, `ioq_submit/poll/wait/ok/ready/inflight`, `ioq_close`, `ioq_error` | `memory` |

`lib/bin.kaze` keeps bytes in a NUL-safe buffer handle, never in a Kaze text
value, so a 0x00 byte survives a write/read round trip and a 4 KiB model block
costs one allocation. `bin_write_all` stages `<path>.tmp.<pid>` and renames into
place. `bin_pread` and `bin_pwrite` require the exact length; a short transfer is
an error, never a plausible partial block. `bin_mmap` maps a page-aligned window
and exposes the requested byte range, so an unaligned offset works and the
returned handle frees the mapping. `bin_crc32c` is the Castagnoli polynomial
with a hardware path (ARMv8 CRC instructions, SSE4.2) and a bit-exact C99 table
fallback; `"123456789"` is `0xe3069283`.

`lib/bit.kaze` packs a `rows x cols` 1-bit matrix into 32-byte-aligned rows, so
a whole-row popcount needs no tail branch. The two kernels are
`popcount(row & mask)` and `popcount(row & pos) - popcount(row & neg)`; the
batch forms run the same kernel over a list of row ids and return a Kaze list.
The runtime uses NEON, AVX2/POPCNT or a bit-exact SWAR fallback, selected at
compile time; `KAZE_BP_FORCE_SWAR=1` pins the portable path, which
`scripts/phase24/phase24-gates.sh` compares against the native build for an
exact 0 diff. A bitplane can be a view over a `std/bin` buffer (`bit_wrap`,
`bit_wrap_at`) without a copy.

`lib/ioq.kaze` is a bounded pthread block queue around exact `pread`: submit
never blocks, `ioq_poll` reports a completed tag, `ioq_wait` blocks until a
given tag finishes, and `ioq_close` drains already-queued work before joining
the workers. A short read fails the tag instead of returning a torn block.

The three suites are `tests/stdlib/bin_test.kaze`, `bit_test.kaze` and
`ioq_test.kaze`. `scripts/phase24/phase24-gates.sh` adds a C parity harness
(201,606 checks, native vs SWAR), an ASan/UBSan pass over every suite and the
harnesses, a TSan stress of the queue (48 blocks x 10 rounds, every completion
compared with the synchronous read), the `needs: memory` and fixed-arity
checks, and a lone-binary run that resolves all three `std/` modules with no
`dist/` or checkout.

### Encodings, time, spatial maths and vector search (Phase 17)

Added by Phase 17. Each has a differential harness under `scripts/phase17/` that
generates seeded cases and compares every answer with CPython or NumPy; run one
with `python3 scripts/phase17/diff_<module>.py` and add `KAZE_ASAN=1` to build
the harness under the sanitizers.

| Module | Provides | Checked against |
| :--- | :--- | :--- |
| `lib/base64.kaze` | `base64_encode/decode`, URL-safe alphabet, strict padding contract | CPython `base64`, 1,225 cases |
| `lib/hex.kaze` | `hex_encode/decode`, byte/hex both ways | CPython `binascii`, 764 cases |
| `lib/url.kaze` | RFC 3986 parsing into `UrlParts`, percent encode/decode, query building | CPython `urllib.parse`, 898 cases |
| `lib/time.kaze` | monotonic and UTC clock, `time_duration`, ISO 8601 formatting | CPython `datetime`/`date`, 16,953 cases in 17 batches |
| `lib/spatial.kaze` | `Vec3`, `Quat`, `Euler`, `Transform3D`, quaternion SLERP, 6-DoF rotation | NumPy, 100 cases |
| `lib/matrix.kaze` | LU determinant, Gauss-Jordan inverse with partial pivoting and a singular guard | NumPy `linalg`, 120 cases |
| `lib/dsp.kaze` | 1-D Kalman, multi-state filter, IIR low-pass | NumPy, 102 cases |
| `lib/heap.kaze` | arena-backed binary min/max priority queue | CPython `heapq`, 2,022 cases |
| `lib/embeddings.kaze` | `vec_dot`, cosine similarity, euclidean distance, `vec_top_k` | NumPy, 474 cases |

`lib/time.kaze` divides with floor semantics because Hinnant's
civil-from-days requires it; a truncating division returned an invalid date for
day numbers before the epoch (`time_civil_from_days(-719469)` is `0000-02-29`).

### Agentic runtime, edge RAG and swarm mesh (Phases 18–19)

Added by Phases 18 and 19. All three modules are pure Kaze records and helpers
with bounded loops and explicit `needs:` declarations.

| Module | Provides | Needs |
| :--- | :--- | :--- |
| `lib/agent.kaze` | `AgentTrace`, `ToolCall`, `ConfidenceScore`, `agent_trace_new`, `agent_fuel_ok/left`, `agent_score`, `agent_budget_missing/ok`, `agent_dispatch`, `agent_commit`, `agent_rollback`, `agent_react`, `agent_reason`, `agent_trace_text` | `tool`, `ai`, `log` |
| `lib/rag.kaze` | `RagDocument`, `RagMatch`, `RagResult`, `rag_retrieve`, `rag_context`, `rag_infer` | `memory` (imports `lib/embeddings.kaze`) |
| `lib/swarm.kaze` | `swarm_frame_build`, `swarm_frame_well_formed`, `swarm_frame_verify`, `swarm_quorum`, `swarm_leader`, `swarm_wait_satisfied`, `swarm_separation_ok`, `swarm_separation_m`, `swarm_formation_slot`, `swarm_payload_safe` | `[]` (imports `lib/ed25519.kaze`) |

`agent_commit` records confidence `1.0` on success (callers with model-supplied
scores should evaluate them via `agent_score`); on failure it preserves
`before.step`, resets confidence to `0`, charges the attempted fuel, and appends
the failed step with status `"rolled_back"`. Use `agent_rollback` to restore the
exact prior snapshot without charging fuel or appending to `history`. Fuel quotas
are checked before every step, capability budgets are compared against the
authorised envelope, and confidence is clamped to `[0, 1]` before thresholding.

`rag_infer` couples `vec_top_k` from `lib/embeddings.kaze` with zero-copy GGUF
inference through `model_open`/`model_forward`/`model_close`. Callers supply
pre-tokenized `tokens`; retrieved `context` and `matches` are returned alongside
the next-token prediction. `model_forward`/`argmax` are wrapped in
`try ... otherwise` so `model_close` runs on catchable VM/host failures (note:
the C99 backend emits `try ... otherwise` as a dead `if (0)` block, so C-level
runtime traps are not caught).

`swarm` is the pure-Kaze reference codec/predicate suite paired with
`dist/kaze_swarm.c`; `swarm_payload_safe` rejects `|`, `\n`, and CR
(`character(13)`). Suites: `tests/stdlib/agent_test.kaze` (38 checks),
`tests/stdlib/rag_test.kaze` (21 checks), and `tests/stdlib/swarm_test.kaze`
(24 checks).

### Pervasive Multicore Parallelism

Pure collection transformations can be dispatched across worker threads with guaranteed data-race freedom:

- `parallel_map(collection, worker)`: transforms elements in parallel using pure routine `worker`.
- `parallel_filter(collection, predicate)`: filters elements in parallel using pure predicate `predicate`.
- `parallel for each <item> in <collection>:`: parallel loop syntax over collections.

The capability checker guarantees data-race freedom at compile time: any routine executed across worker threads must declare `needs: []`. Invoking impure routines or peripheral builtins inside parallel scopes triggers `E_KAZE_IMPURE_PARALLEL`. Each worker thread allocates from a private bump arena, which is adopted into the parent arena upon join in $O(1)$ time with zero lock contention and zero memory leaks under AddressSanitizer.

### Hardware Buses, Actuators & Avionics Drivers (Phase 14)

These modules provide production-grade, microsecond-precision hardware drivers and board support packages for bare-metal targets (STM32H7, RP2040) and host simulation. Access to peripheral registers is strictly gated at compile time behind `needs: regs`.

| Module | Provides | Needs | Notes |
| :--- | :--- | :--- | :--- |
| `lib/regs.kaze` | `reg_new`, `reg_read8/16/32`, `reg_write8/16/32`, `reg_field_*` | `regs` | Type-safe MMIO register and bitfield abstraction |
| `lib/pwm.kaze` | `pwm_plan`, `pwm_init`, `pwm_set_duty`, `pwm_set_pulse_ns` | `regs` | 400 Hz ESC timer planner and zero-allocation duty updates |
| `lib/dshot.kaze` | `dshot_frame`, `dshot_pulses`, `dshot_telemetry_decode` | `regs` | 600 kHz DShot framing, GCR line timing, bidirectional telemetry |
| `lib/systick.kaze` | `systick_clock_real/sim`, `systick_micros`, `systick_spin_us` | `regs` | 24-bit down-counter sub-microsecond real-time timebase |
| `lib/spi.kaze` | `spi_init`, `spi_read_burst`, `spi_transfer8` | `regs` | Polled SPI master with bounded timeouts and zero-allocation streaming |
| `lib/imu.kaze` | `imu_probe`, `imu_read_burst`, `imu_poll_run` | `regs` | 1–8 kHz 6-axis IMU burst polling with strict deadline checking |
| `lib/i2c.kaze` | `i2c_init`, `i2c_read_reg_bytes`, `i2c_write_reg_byte` | `regs` | Polled I2C master with register-pointer transactions |
| `lib/baro.kaze` | `baro_probe`, `baro_sample`, `baro_calc_pascals` | `regs` | 24-bit ratiometric barometric pressure/temperature sensor |
| `lib/can.kaze` | `can_init`, `can_transmit_frame`, `can_receive_frame` | `regs` | bxCAN controller driver (11-bit standard and 29-bit extended frames) |
| `lib/dronecan.kaze` | `dronecan_transfer_frames`, `dronecan_reassemble` | `[]` | DroneCAN (UAVCAN v0) message framing and CRC-16 reassembly |
| `lib/uart.kaze` | `uart_init`, `uart_write_bytes`, `uart_dma_send` | `regs` | USART telemetry port with computed BRR and zero-CPU DMA streaming |
| `lib/dma.kaze` | `dma_channel_new`, `dma_prepare_mem2periph`, `dma_start` | `regs` | DMA stream controller for high-throughput peripheral transfers |
| `lib/bsp_rp2040.kaze` | `bsp_rp2040_init`, `bsp_rp2040_clock_init` | `regs` | Raspberry Pi RP2040 125 MHz clock tree and peripheral bring-up |
| `lib/bsp_stm32h7.kaze` | `bsp_stm32h7_init`, `bsp_stm32h7_clock_init` | `regs` | STM32H7 Pixhawk 480 MHz clock tree, GPIOA, and bus bring-up |

## Compose a mission

```kaze
use "lib/safety.kaze"
use "lib/survey.kaze"

needs: log

action main():
    log "composed mission: select eight_point_survey with --entry"
```

```bash
kaze run mission.kaze --entry eight_point_survey \
  --cap drone --cap log --ticks 2 --tick-ms 100 --plain
```

`--entry eight_point_survey` runs the library routine; the safety hooks run on
every tick. A library routine is never the implicit entry (Kaze 1.0 entry rules).

## Guardrail

```bash
kaze run mission.kaze --entry user_prompt \
  --arg prompt='"my api_key is sk-live-123"' --json
```

The report's `verdict` is `Reject` for a leaked credential and `Allow` for a
normal prompt.

## Rules the library follows

- `needs:` is explicit in every file; the loader merges and deduplicates it.
- A module may depend on a lower-level module; the edges today are
  `baro -> i2c`, `dma -> regs`, `dronecan -> crc, can`, `dsp -> matrix`,
  `ed25519 -> sha512`, `embeddings -> heap`, `hmac -> sha256`, `imu -> spi`,
  `mavlink -> crc`, `ml -> vector, matrix, embeddings`, `pwm -> regs` and
  `uart -> dma, regs`. `scripts/lib-dep-gate.py` resolves every edge, and the
  module loader reports `E_KAZE_CYCLIC_IMPORT` for a cycle.
- Hooks are idempotent: a lost link can fire the RTL hook on every tick.
- The RTL in the safety hooks is wrapped in `try ... otherwise`; losing the
  link must not lose the supervisor.
- Every item keeps its file origin, so a failure names `lib/safety.kaze`, not
  the mission that imported it.
