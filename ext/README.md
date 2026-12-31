# Opt-in native extensions (Plans 36–39)

Core Kaze stays small: `bin/kaze` and `dist/kaze_kir_rt.c` never link SQLite,
zlib, zstd, image codecs, FFmpeg, OpenSSL, libsodium, or FreeType. Native
packages live here and load only when a project declares them in `kaze.toml`
`[extensions]` or imports their module.

| Package | Path | Capability | Notes |
| :--- | :--- | :--- | :--- |
| Echo demo | [`echo_demo/`](echo_demo/) | none | ABI acceptance sample; `targets` include `wasm32` |
| SQLite | [`sqlite/`](sqlite/) | `storage` | System `libsqlite3`; parameterized queries; migrate/vacuum/backup |
| Compress | [`compress/`](compress/) | none | gzip/deflate; optional zstd; mandatory `max_out_bytes`; `targets` include `wasm32` |
| Media | [`media/`](media/) | `media` | PNG/JPEG/optional WebP + in-tree WAV (PCM 8/16/24/32, IEEE float, extensible) |
| FFmpeg | [`ffmpeg/`](ffmpeg/) | `media`, `memory` | Optional system `libav*`; fail-closed if absent |
| KV | [`kv/`](kv/) | `storage` | File-backed length-prefixed records; no extra C library |
| Archive | [`archive/`](archive/) | `memory` | tar + stored zip; mandatory `max_out_bytes` |
| Watch | [`watch/`](watch/) | `memory` | kqueue on Darwin, inotify on Linux |
| TLS | [`tls/`](tls/) | `net` | System OpenSSL; fail closed if absent |
| HTTP server | [`http_server/`](http_server/) | `net` | Small HTTP/1.1 server, not a framework |
| WebSocket | [`websocket/`](websocket/) | `net` | Bounded frames |
| DNS | [`dns/`](dns/) | `net` | `getaddrinfo` with timeout |
| Unix socket | [`unix_sock/`](unix_sock/) | `net` | AF_UNIX local IPC |
| Process | [`process/`](process/) | `proc` | Explicit argv; no implicit shell |
| Signal | [`signal/`](signal/) | `proc` | Explicit handlers; SIGKILL/SIGSTOP refused |
| Term | [`term/`](term/) | `memory` | raw mode, size, color |
| User | [`user/`](user/) | `memory` | uid/gid/name/home |
| Crypto | [`crypto/`](crypto/) | none | AEAD + Ed25519 sign via libsodium or OpenSSL |
| OS cert | [`os_cert/`](os_cert/) | `memory` | System trust-store lookup |
| Serial | [`serial/`](serial/) | `memory` | Host USB-serial |
| GPIO host | [`gpio_host/`](gpio_host/) | `regs` | Linux sysfs; fail closed elsewhere |
| Font | [`font/`](font/) | `media` | Optional system FreeType |
| TCP | [`tcp/`](tcp/) | `net` | POSIX TCP; explicit host; mandatory timeouts |
| UDP | [`udp/`](udp/) | `net` | POSIX UDP; explicit host; mandatory timeouts |
| OS info | [`osinfo/`](osinfo/) | `memory` | uname, hostname, CPU count, memory bytes |
| File lock | [`flock/`](flock/) | `memory` | `flock` lock/unlock |
| Resource limits | [`rlimit/`](rlimit/) | `memory` | `nofile` / `nproc` / `as` |
| Syslog | [`syslog/`](syslog/) | `memory` | open/write/close |
| Interfaces | [`netiface/`](netiface/) | `net` | `getifaddrs` list/addr |
| Disk | [`disk/`](disk/) | `memory` | `statvfs` total/free/avail |
| PTY | [`pty/`](pty/) | `memory` | `posix_openpt` |
| Xattr | [`xattr/`](xattr/) | `memory` | get/set/list |
| LZ4 | [`lz4/`](lz4/) | none | system `liblz4`; mandatory `max_out_bytes` |
| Brotli | [`brotli/`](brotli/) | none | system `libbrotlidec`/`enc`; mandatory `max_out_bytes` |
| LZMA | [`lzma/`](lzma/) | none | system `liblzma`; mandatory `max_out_bytes` |
| bzip2 | [`bzip2/`](bzip2/) | none | system `libbz2`; mandatory `max_out_bytes` |
| TIFF | [`tiff/`](tiff/) | `media` | system `libtiff` |
| MQTT | [`mqtt/`](mqtt/) | `net` | MQTT 3.1.1 client; missing broker is `E_EXT_MQTT_FAIL`; live roundtrip uses a local peer |
| Redis | [`redis/`](redis/) | `net` | RESP client; missing server is `E_EXT_REDIS_FAIL`; live roundtrip uses a local `redis-server` |

A package may declare `targets = ["native", "wasm32"]`. POSIX packages stay `targets = ["native"]` and refuse wasm32 with `E_KAZE_BACKEND_UNSUPPORTED`.

ABI: [`dist/kaze_ext_abi.h`](../dist/kaze_ext_abi.h) (`kaze_ext_abi_v1`).
Gates: `bash scripts/ext-gates.sh`, `bash scripts/plan37-gates.sh`, `bash scripts/plan38-gates.sh`, and `bash scripts/plan39-gates.sh`.
