<p align="center"><img src="editors/vscode/icon.png" width="110" alt="Kaze logo"></p>

# Kaze

Kaze is a self-hosted programming language that compiles through a typed SSA intermediate representation (KIR) to ANSI C99, QBE native code, and bytecode.

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Platform](https://img.shields.io/badge/platform-macOS%20%7C%20Linux-lightgrey.svg)](https://github.com/sofuu-runtime/kaze)
[![Self-Hosted](https://img.shields.io/badge/compiler-self--hosted-blue.svg)](compiler/kaze_self.kaze)

## Overview

* **Syntax:** Indentation-based, readable syntax with functions (`action`), records, and explicit control flow.
* **Memory:** Arena-based runtime with a NaN-boxed 64-bit value representation and no garbage collector.
* **Capabilities & effects:** Routines declare external access with `needs:` rather than assuming ambient authority.
* **Contracts & bounds:** Supports `requires`/`ensures` contracts, runtime `guard` checks, explicit `otherwise` fallbacks, and bounded loops and recursion.
* **Types & errors:** Checked integer arithmetic (with explicit wrapping and saturating operations), finite-float checks, `Option`/`Result` types, exhaustive `match`, `?` propagation, and `tainted<T>` / `secret<T>` qualifiers.
* **Units:** Compile-time dimensional units such as `meters`, `km`, `Celsius`, and `percent`.
* **Targets:** ANSI C99 (default), QBE native (`--backend=native`), `KAZEBC2` bytecode, WebAssembly (`wasm32`), bare-metal ARM Cortex-M, and an embeddable C library.
* **Tooling:** Single `kaze` CLI with `check`, `run`, `build`, `fmt`, `test`, `verify`, `audit`, `lsp`, and `pkg`.

## Example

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

```bash
kaze check hello.kaze                 # type, contract, and capability checks
kaze run hello.kaze                   # compile via KIR -> C99 and run
kaze run --backend=native hello.kaze  # compile via KIR -> QBE and run
kaze fmt --check src                  # check formatting
kaze verify hello.kaze                # verify contracts and proof obligations
kaze test                             # run test suites
```

## Build from Source

Requires a C99 compiler (`clang` or `gcc`) and `python3`:

```bash
bash scripts/build-cli.sh     # build the kaze CLI
bash scripts/build-native.sh  # optional: build the QBE native host
bash scripts/install.sh       # install to ~/.local
```

## License & Maintainer

MIT License ([LICENSE](LICENSE)).

Maintained exclusively by **Haruhito**. External pull requests are not accepted; bug reports and feedback are welcome via [GitHub Issues](https://github.com/sofuu-runtime/kaze/issues).

[kaze.sofuu.xyz](https://kaze.sofuu.xyz) · [sofuu.xyz](https://sofuu.xyz) · [examples/](examples/) · [lib/](lib/README.md)
