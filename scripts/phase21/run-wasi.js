// run-wasi.js -- run a standalone WASI wasm module with node:wasi.
//
//   node scripts/phase21/run-wasi.js program.wasm [args...]
//
// A fallback for hosts without wasmtime. Node's WASI implementation is
// experimental; a wasm trap is reported as a non-zero exit, never swallowed.
'use strict';

const fs = require('node:fs');
const { WASI } = require('node:wasi');

(async () => {
  const wasmPath = process.argv[2];
  if (!wasmPath) {
    console.error('usage: run-wasi.js <program.wasm> [args...]');
    process.exit(2);
  }
  const wasi = new WASI({
    version: 'preview1',
    args: process.argv.slice(3),
    env: process.env,
  });
  const module = await WebAssembly.compile(fs.readFileSync(wasmPath));
  const instance = await WebAssembly.instantiate(module, wasi.getImportObject());
  let code = 0;
  try {
    code = wasi.start(instance);
  } catch (error) {
    if (error && typeof error.code === 'number') code = error.code;
    else {
      console.error('wasm trap: ' + (error && error.message ? error.message : error));
      process.exit(3);
    }
  }
  process.exit(code || 0);
})();
