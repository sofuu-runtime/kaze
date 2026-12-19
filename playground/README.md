# Kaze Playground

A zero-backend web IDE for Kaze. The editor, the compiler, the bytecode VM and
the 3D flight twin all run in the browser: `kaze.wasm` is the self-hosted
compiler and the resumable VM compiled to WebAssembly, and the twin is drawn
with WebGL from the attitude a Kaze hover controller returns every frame.

## Build and serve

```sh
bash scripts/build-playground.sh      # writes playground/build/kaze.{js,wasm}
python3 -m http.server -d playground 8000
# open http://localhost:8000/
```

No network access is needed after the build, and no backend is involved at
run time. `playground/build/` is generated and can be deleted at any time.

## What runs where

* **kaze.wasm** (the initial payload) carries `check`, `compile`, the
  resumable VM and the cached-bytecode entry used by the animation loop.
* **kaze-inspect.wasm** is fetched lazily when an inspection panel is opened;
  it carries the AST/machine printer and C99 emission. Keeping it separate is
  what keeps the initial payload inside the 400 KB compressed budget.
* **AST / machine form** is the canonical machine-syntax serialisation.
* **Tensor shape unification** reports the checker's shape verdicts. Tensor
  execution stays in the native runtime; the browser build type-checks and
  compiles tensor programs.
* **Proof status** reports the static obligations visible in the source.
  Phase 16 SMT/Fourier-Motzkin certificates are produced by the native
  verifier, which is not linked into the browser build.
* **classifier.wasm** is the tensor classifier example compiled to its own
  wasm module by the build script; it is lazy-loaded when that example runs.
* **3D twin** is raw WebGL (no external asset). Every frame calls the Kaze
  `main(altitude, target, dt)` through the VM and applies the returned
  `[roll, pitch, thrust, next altitude]`.
