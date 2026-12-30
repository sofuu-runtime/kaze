<p align="center"><img src="editors/vscode/icon.png" width="110" alt="Kaze logo"></p>

# Kaze

> **Kaze is a programming language for AI and machines — self-hosted, capability-checked, and built on a single unified KIR backend.**

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Binary Size](https://img.shields.io/badge/binary-~7%20MB-emerald.svg)](https://github.com/sofuu-runtime/kaze)
[![Platform](https://img.shields.io/badge/platform-macOS%20%7C%20Linux-lightgrey.svg)](https://github.com/sofuu-runtime/kaze)
[![Self-Hosted](https://img.shields.io/badge/compiler-self--hosted-blue.svg)](compiler/kaze_self.kaze)
[![Backend](https://img.shields.io/badge/backend-KIR%20%7C%20C99%20%7C%20QBE%20%7C%20BC2-purple.svg)](compiler/kir.kaze)

---

## Built for Reliable AI & Machine Systems

Kaze compiles pure `.kaze` programs through one self-hosted compiler (`compiler/kaze_self.kaze`) and one typed SSA + effects IR (`compiler/kir.kaze`) with a standalone zero-heap verifier (`dist/kaze_kir_verify.{h,c}`).

### What Ships at the Core

* **Unified KIR Backend & Runtime:** One frontend lowering drives portable ANSI C99 (`emit-c` / default), native QBE (`emit-qbe` / `kaze-native`), and `KAZEBC2` format 6 bytecode (`emit-kir-bc` / `run-kir-bc`) over a single NaN-boxed 64-bit runtime (`dist/kaze_kir_rt.{h,c}` + `dist/kaze_rt.c`) with zero `setjmp`/`longjmp`.
* **Safety by Construction:** Declared `needs:` capabilities, `requires`/`ensures` contracts, runtime `guard` checks, explicit `otherwise` fallbacks, bounded `while` / `recursion`, physical units (`1 km + 500 meters`), and 12-factor parameter resolution (`--arg` > `AGENT_<PARAM>` > `--config` > signature default).
* **Standard Library (`lib/`):** 41 passing `kaze test` suites covering collections (`vector`, `map`, `ring`, `heap`), text/JSON/CSV/TOML/regex/URL, binary protocols (`protobuf`, `mavlink`, `crc`, `bin`, `bit`, `ioq`), crypto (`sha256`, `sha512`, `hmac`, `ed25519`), math (`matrix`, `dsp`, `spatial`), `fs`, `path`, `time`, `datetime`, `uuid`, `cli`, `assert`, `agent`, `embeddings`, `rag`, `swarm`, `lexer`, and `kir_isa`.
* **Tooling & Verification:** Unified `kaze` CLI with `check` (`--json` incl. `routines` summary, `--no-cache`, `--strict-faults`, `--strict-taint`, `--strict-fails`), `fmt`, `test` (`.kaze-cache/store` normalized SHA-256 + `kaze.lock` cache, `--no-cache`/`--fresh`, `--seed <S>`, test-only `mock <cap>:`, `property` shrinking), `verify` (cached), `lsp` (hover shows `needs:`/`fails:`), `lsp --dap`, offline `pkg` manager (`kaze.lock`), `verify-bc`/`asm`/`disasm`/`run-bc`/`sign-bc`, and `run-wasm`.
* **Language DX & Boundary Contract (`kaze-boundary-v1`):** Optional `fails:` / `fail E_CODE`, `scope:` / `race:` / `within <duration>:`, narrow `record Name derive json:`, machine-readable error catalogue (`ERROR_CODES-KAZE.md` + `kaze_errors.json`, 63 compiler codes), `kz_host_boundary_v1` C ABI (`dist/kaze_embed.h`), and opt-in `KAZE_FAULT_INJECT`.

---

## Quick Start

### Example

```kaze
needs: log

action duty_check(duty: percent) -> bool:
    requires duty >= 0
    guard duty <= 100
    let reading = sensor.temperature() otherwise 0 Celsius
    if reading > 30 Celsius and duty > 50:
        log "hot and loaded"
        return true
    return false
```

A minimal runnable program (`hello.kaze`):

```kaze
action main():
    return 2 + 3
```

### Run & Build

```bash
kaze check hello.kaze --json          # diagnostics; exit 1 on E_KAZE_*
kaze run hello.kaze                   # unified KIR -> C99 (default)
kaze run --backend=native hello.kaze  # unified KIR -> QBE -> native link
kaze fmt --check src                  # formatting check
kaze verify hello.kaze                # contracts and proof obligations
kaze test --no-cache                  # run tests/**/*_test.kaze fresh (bypasses .kaze-cache/store)
kaze test --seed 42                   # replay property tests with deterministic seed
```

---

## Other Capabilities & Targets

<details>
<summary>Tensors & GGUF, Parallelism, Bare-Metal, SITL/Swarm, WebAssembly & Embedded C ABI</summary>

* **Native AI & Tensors:** Zero-copy mmap GGUF/SafeTensors loading, quantized math (`Q4_K`, `Q8_0`), LLaMA forward pass, reverse-mode autograd tape, datasets, and optional Metal / WebGPU / Vulkan backends (`dist/kaze_kir_ml.{h,c}`, `libkaze_tensor.a`).
* **Parallelism & Fibers:** `parallel for each`, `parallel_map`, and `parallel_filter` with worker-isolated arenas, plus cooperative fibers and bounded channels.
* **Networking, SITL & Swarm:** Allowlisted TLS HTTP client (`dist/kaze_kir_http.{h,c}`), MAVLink 2.0 SITL bridge (`KAZE_SITL_LINK`), and Ed25519-authenticated UDP swarm mesh (`KAZE_SWARM_LINK`).
* **Targets:** `wasm32` (`-DKAZE_NO_HEAP`, `dist/kaze_wasm.c`), bare-metal ARM Cortex-M (`targets/`), and reentrant embedded C library (`dist/kaze_embed.c`).
* **Archive:** Legacy pre-KIR emitters (`codegen.kaze`, `ir.kaze`, `qbe_codegen.kaze`, old `embed_api_c.c`, and backup `dist/` C files) are kept in [`archive/`](archive/README.md).
* **Legacy Bytecode Addon:** AST `KAZEBC1` format 5 (`kaze compile` / `dist/kaze_vm.c`) remains supported for signed/verified bytecode execution.

</details>

---

## Building from Source

Requires any standard C99 compiler (`clang` or `gcc`) and `python3` (for regenerating `dist/kaze_embedded_rt.h`):

```bash
# Build unified CLI (compiler, verifier, and runtime embedded)
bash scripts/build-cli.sh

# Optional: build QBE native host (bin/kaze-native)
bash scripts/build-native.sh

# Install to ~/.local (no sudo) or custom PREFIX
bash scripts/install.sh

# Verify
bash scripts/kir-parity.sh
python3 tests/regression/run.py
bash scripts/lint-patterns.sh
```

Standalone Kaze differs from Sofuu's embedded Kaze implementation; supported features and artifacts may vary.

---

## License & Governance

Open source under the **MIT License** ([LICENSE](LICENSE)).

* **Author & Maintainer:** Built and maintained exclusively by **Haruhito** (external pull requests are not accepted; bug reports and feedback via [GitHub Issues](https://github.com/sofuu-runtime/kaze/issues) are welcome).
* **Links:** [kaze.sofuu.xyz](https://kaze.sofuu.xyz) · [sofuu.xyz](https://sofuu.xyz) · [examples/](examples/) · [lib/](lib/README.md)
