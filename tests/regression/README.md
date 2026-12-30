# tests/regression -- Batch 1-4 + Plans 25/26/28 regression suite

Locks in every bug named by Plan 28 for the 2026-12-19 audit batches, the
Plan 25 `try/otherwise` parity contract, and the Plan 26 pkg/DAP contracts.
Each case is executable against the shipped code; none of them is a grep.

```
python3 tests/regression/run.py            # all cases
python3 tests/regression/run.py --list     # case names
python3 tests/regression/run.py dap_expr_crlf pkg_git_at_manifest
```

Exit status is 0 only when every case passed. `SKIP` (a missing host tool such
as `lldb-dap`) is never reported as `PASS`; pass `--allow-skip` to accept skips.
A failing case keeps its temporary directory and prints the config vector,
stdout/stderr tails and a repro command. Nothing sleeps: subprocesses are
waited on, sockets are waited on with `select()`, and the DAP transcript is
read on readiness.

## Cases

| Case | Locks in |
| :--- | :--- |
| `swarm_payload_safe_roger_cr` | `lib/swarm.kaze` compared against literal `"r"` instead of CR (`"roger"` wrongly unsafe, CR wrongly safe). |
| `swarm_auth_probe_ext` | `swarm_auth_probe_ext.kaze` via `scripts/phase19_auth.py`: authentic frame accepted; tampered, no-key, `seq=0`, `NaN` and `foo:bar` handling. |
| `dap_expr_crlf` | `compiler/dap.kaze` `dap_trim` CR handling and the DAP `evaluate` round-trip (`dist/kaze_cli.c` internal request seq). |
| `dap_launch_errors` | `dist/kaze_cli.c` DAP launch: missing source and syntax error return matched `request_seq`/`command` `success:false` responses carrying `E_KAZE_IO`/`E_KAZE_PARSE` diagnostics (no lldb-dap hang). |
| `try_otherwise_parity` | Unified KIR (`compiler/kir.kaze` + `dist/kaze_kir_rt.c` zero-`setjmp` `__kz_try_fault`) and `dist/kaze_vm.c` `try/otherwise`: a catchable SITL failure recovers to `42` on C99, ASan/UBSan and the real VM (`try_vm_harness.c`); an uncatchable cap denial exits 70 / stays `E_CAP_DENIED`. |
| `try_fiber_and_labels` | Plan 29 WS-A1 / Plan 35: `try` inside a fiber is refused with `E_KAZE_FIBER_TRY`; `emit-c` never emits a legacy `_kz_try_l` / `setjmp` frame inside a fiber step; two `try` blocks on one line (single-line machine syntax) compile and run cleanly under `-Wall -Wextra -Werror`; nested `try` returns the inner value (`7`). |
| `tensor_try_error_scope` | Plan 29 WS-A2: `otherwise with err:` binds `err` only in the otherwise body; try-local tensor bindings do not leak into `otherwise`; real shape errors inside `try` are still reported. |
| `filter_verdict_paths` | Plan 29 WS-B1: filters reject bare `return`, early non-verdict `return` in branches, `try` paths without a verdict, and non-verdict returns in `otherwise` (`E_KAZE_FILTER_VERDICT` / `E_KAZE_FILTER_FALLTHROUGH`); `examples/guardrail.kaze`, `lib/guardrail.kaze` and branching allow/reject filters pass. |
| `pkg_transitive_symlink_escape` | Plan 29 WS-B2: a file symlink and a directory symlink reached through transitive `use` paths (not listed in `kaze.toml`) are refused with `E_KAZE_PKG_UNVERIFIED` by both `kaze check` and `kaze pkg verify`; a legit intra-project relative import passes check, lock and verify. |
| `strict_faults_taint_flags` | Plan 29 WS-B3/B4: default `check` unchanged; `--strict-faults` flags a bare `0` fallback on a sensor read in a drone/device routine (`E_KAZE_MASKED_FAULT`) while a `try ... otherwise` route and sensor-only routine pass; `--strict-taint` flags `swarm.wait`/`env_text`/main parameters flowing into `drone.*`/`device.*` (`E_KAZE_TAINT_FLOW`) while a filter-cleared value passes. |
| `embed_path_hook` | Plan 29 WS-B2: `kz_embed_set_path_resolver` hook is called for module paths, an allowed import checks ok, a refused path reports `E_KAZE_PKG_UNVERIFIED`, and clearing the hook restores the built-in resolver. |
| `verified_bytecode_addon` | Plan 30: `kaze compile` → `verify-bc` (text/`--json`/`--strict-caps`) → `run-bc`; `disasm` → `asm` → `verify-bc` → `run-bc` round-trip; invalid `.kazeasm` produces `E_KAZE_BADCODE` JSON without writing output; `sign-bc` + `run-bc --require-sig` accepts the signed module and refuses a tampered byte, a wrong key and a correctly signed envelope wrapping invalid inner bytecode. |
| `run_wasm_sandbox` | Plan 30 (needs `wasmtime`, else SKIP): `run-wasm` runs pure-compute wasm modules, enforces `--fuel` and `--max-mem-mb`, refuses unknown host and WASI imports, rejects non-wasm input with `E_KAZE_BADCODE`, and reports `E_KAZE_HOST` when no engine is installed. |
| `wasm_size_max_overflow` | `dist/kaze_wasm.c`: `align8(SIZE_MAX)` and `off + capacity` no longer wrap (C harness includes the real file). |
| `swarm_pending_at_nan_seq0` | `dist/kaze_swarm.c`: mailbox overflow shifts `pending_at` with payload/seq, `take` shifts it too, `NaN` and `seq=0` signed frames are rejected (C harness drives the real `kz_sw_poll` over loopback UDP). |
| `runtime_json_trap_diagnostics` | `dist/kaze_rt.{h,c}`: `KAZE_ERR_FORMAT=json` emits one valid JSON trap object with code/phase/message/arena used/peak/cap/last_cap and 32-slot trace ring (including wrap); default human output unchanged; `KAZE_TRAP_TRACE=1` prints trace; end-to-end emitted `div0` exits 70 with `E_KAZE_DIV0` JSON. |
| `pkg_inline_table_multi_field` | `compiler/pkg.kaze`: `{ path = ..., version = ... }` resolves in either field order. |
| `pkg_lock_needs_tamper` | `compiler/pkg.kaze`: a hand-edited `needs` list in `kaze.lock` (digest unchanged) is refused with `E_KAZE_PKG_UNVERIFIED`. |
| `pkg_symlink_escape` | `dist/kaze_cli.c`: a dependency symlinked outside the project root is refused with `E_KAZE_PKG_UNVERIFIED` before lock/build. |
| `pkg_git_at_manifest` | `compiler/pkg.kaze`: `git@...` manifest dependency is ambient network access. |
| `pkg_url_key_boundary` | `compiler/pkg.kaze`: `url=` without a space is still a URL key. |
| `pkg_curl_key_not_url` | `compiler/pkg.kaze`: `curl =` is not mistaken for `url =`. |
| `pkg_cli_quote_injection` | `dist/kaze_cli.c` `pkg add`: quote/newline/backslash in name or path is refused without writing the manifest. |
| `pkg_cli_network_schemes` | `dist/kaze_cli.c` `pkg add`: `git@`, `ssh:` and `ftp:` dependencies are refused offline. |

## Fixtures

* `swarm_auth_probe_ext.kaze` -- extended swarm authentication probe used by
  `scripts/phase19_auth.py` (kept from the original suite).
* `swarm_payload_safe.kaze` -- pure-Kaze checks for `swarm_payload_safe`.
* `dap_expr_fixture.kaze` -- breakpoint fixture for the DAP evaluate case.
* `wasm_overflow_harness.c` -- includes `dist/kaze_wasm.c` under `KAZE_NO_HEAP`.
* `swarm_hardening_harness.c` -- includes `dist/kaze_swarm.c` and injects
  signed frames on loopback.
* `try_vm_harness.c` -- drives the real VM bytecode for `try_otherwise_parity`
  (catchable `E_KAZE_LINK` vs uncatchable `E_CAP_DENIED` host callback).

Prerequisites: `bin/kaze`, a C compiler, Python 3, and (for the DAP case)
`lldb-dap`. The swarm auth case also needs Python's `cryptography` package.
