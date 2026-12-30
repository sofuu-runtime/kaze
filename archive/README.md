# Kaze Archive — Retired Legacy Backend

These files were retired during **Plan 35 (Unified KIR Backend)** cutover and moved here instead of being deleted, so historical reference remains intact inside the repo.

## Archived Files

- `compiler/codegen.kaze` — legacy AST → C99 emitter (replaced by `compiler/kir.kaze` + `compiler/kir_to_c99.kaze`).
- `compiler/ir.kaze` — legacy pre-KIR intermediate representation (replaced by `compiler/kir.kaze` + `compiler/kir_isa.kaze`).
- `compiler/qbe_codegen.kaze` — legacy QBE emitter (replaced by `compiler/kir_to_qbe.kaze`).
- `compiler/embed_api_c.c` — legacy `KzValue` embed API wrapper (replaced by KIR-native `compiler/embed_api_c.c`).

## Active Unified Pipeline

- `compiler/kir_isa.kaze` — canonical KIR1 opcode/type spec.
- `compiler/kir.kaze` — single frontend lowering to typed SSA + effects IR.
- `compiler/kir_to_c99.kaze` — portable ANSI C99 target encoder.
- `compiler/kir_to_qbe.kaze` — fast native QBE target encoder.
- `compiler/kir_to_bc.kaze` — `KAZEBC2` (format 6) bytecode encoder.
- `dist/kaze_kir_rt.{h,c}`, `dist/kaze_kir_ext.{h,c}`, `dist/kaze_kir_ml.{h,c}`, `dist/kaze_kir_http.{h,c}`, `dist/kaze_kir_verify.{h,c}`, `dist/kaze_kir_bc.{h,c}`.
