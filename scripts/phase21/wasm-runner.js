// wasm-runner.js -- headless verification of kaze.wasm against the native CLI.
//
//   node scripts/phase21/wasm-runner.js \
//       --wasm playground/build/kaze-headless.wasm \
//       --bin bin/kaze \
//       --fixtures tests/fixtures/strict tests/fixtures/parity
//
// For every fixture it calls check, compile and emit-c through kaze.wasm (a
// standalone WASI reactor built from the same sources as kaze.wasm) and
// compares each answer with the native compiler's answer. A wasm trap aborts
// the run and is counted, never swallowed. Stdlib suites are bundled with
// scripts/bundle-imports.py first, exactly as the native stdlib gate does.
'use strict';

const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { execFileSync } = require('node:child_process');
const { WASI } = require('node:wasi');

function parseArgs(argv) {
  const out = { wasm: '', bin: 'bin/kaze', fixtures: [], stdlib: [], runStdlib: [] };
  for (let i = 2; i < argv.length; i++) {
    const a = argv[i];
    if (a === '--wasm') out.wasm = argv[++i];
    else if (a === '--bin') out.bin = argv[++i];
    else if (a === '--fixtures') { while (i + 1 < argv.length && !argv[i + 1].startsWith('--')) out.fixtures.push(argv[++i]); }
    else if (a === '--stdlib') { while (i + 1 < argv.length && !argv[i + 1].startsWith('--')) out.stdlib.push(argv[++i]); }
    else if (a === '--run-stdlib') { while (i + 1 < argv.length && !argv[i + 1].startsWith('--')) out.runStdlib.push(argv[++i]); }
    else throw new Error('unknown option ' + a);
  }
  if (!out.wasm) throw new Error('--wasm is required');
  return out;
}

async function loadWasm(wasmPath) {
  const wasi = new WASI({ version: 'preview1', args: [], env: {} });
  const module = await WebAssembly.compile(fs.readFileSync(wasmPath));
  const instance = await WebAssembly.instantiate(module, wasi.getImportObject());
  if (typeof wasi.initialize === 'function' && instance.exports._initialize) {
    wasi.initialize(instance);
  }
  return instance.exports;
}

function makeHost(ex) {
  const encoder = new TextEncoder();
  const decoder = new TextDecoder();
  const memory = () => new Uint8Array(ex.memory.buffer);
  function writeString(text) {
    const bytes = encoder.encode(text + '\0');
    const ptr = ex.malloc(bytes.length);
    if (!ptr) throw new Error('wasm malloc failed');
    memory().set(bytes, ptr);
    return ptr;
  }
  function readOut() {
    const ptr = ex.kaze_out();
    const len = ex.kaze_out_len();
    return decoder.decode(memory().slice(ptr, ptr + len));
  }
  function withString(text, fn) {
    const ptr = writeString(text);
    try {
      return fn(ptr);
    } finally {
      ex.free(ptr);
    }
  }
  return {
    init() {
      if (!ex.kaze_init(12 * 1024 * 1024)) throw new Error('kaze_init failed');
    },
    check(source) {
      withString(source, (ptr) => ex.kaze_check(ptr));
      return { ok: ex.kaze_last_ok() !== 0, text: readOut() };
    },
    compile(source) {
      withString(source, (ptr) => ex.kaze_compile(ptr));
      return { ok: ex.kaze_last_ok() !== 0, text: readOut() };
    },
    emitC(source) {
      withString(source, (ptr) => ex.kaze_emit_c(ptr));
      return { ok: ex.kaze_last_ok() !== 0, text: readOut() };
    },
    prepare(source, entry) {
      const a = writeString(source);
      const b = writeString(entry);
      const ok = ex.kaze_prepare(a, b) !== 0;
      ex.free(a);
      ex.free(b);
      return { ok, text: readOut() };
    },
    invoke(argsJson) {
      withString(argsJson, (ptr) => ex.kaze_invoke(ptr));
      return { ok: ex.kaze_last_ok() !== 0, text: readOut() };
    },
  };
}

function native(bin, command, file) {
  try {
    const out = execFileSync(bin, [command, file], { encoding: 'utf8', maxBuffer: 64 * 1024 * 1024 });
    return { ok: true, text: out };
  } catch (error) {
    return { ok: false, text: String(error.stdout || '') + String(error.stderr || '') };
  }
}

function normalize(text) {
  return String(text).replace(/\s+$/, '');
}

async function main() {
  const args = parseArgs(process.argv);
  const ex = await loadWasm(args.wasm);
  const host = makeHost(ex);
  host.init();

  const failures = [];
  let compared = 0;
  let traps = 0;

  function compare(label, wasmResult, nativeResult) {
    compared++;
    const a = normalize(wasmResult.text);
    const b = normalize(nativeResult.text);
    if (a !== b) {
      failures.push(label + ': wasm and native disagree');
      if (failures.length <= 3) {
        console.log('--- ' + label);
        console.log('wasm:   ' + JSON.stringify(a.slice(0, 300)));
        console.log('native: ' + JSON.stringify(b.slice(0, 300)));
      }
    }
  }

  const fixtures = [];
  for (const dir of args.fixtures) {
    for (const name of fs.readdirSync(dir).sort()) {
      if (name.endsWith('.kaze')) fixtures.push(path.join(dir, name));
    }
  }

  for (const file of fixtures) {
    const source = fs.readFileSync(file, 'utf8');
    try {
      compare(path.basename(file) + ' check', host.check(source), native(args.bin, 'check', file));
      compare(path.basename(file) + ' compile', host.compile(source), native(args.bin, 'compile', file));
      compare(path.basename(file) + ' emit-c', host.emitC(source), native(args.bin, 'emit-c', file));
    } catch (error) {
      traps++;
      failures.push(path.basename(file) + ': wasm trap: ' + error.message);
    }
  }

  // Execute a pure routine in the wasm VM: the value must match the native run.
  {
    const pure = 'action main() -> num:\n    let xs = [1, 2, 3, 4]\n    let total = 0\n    for x in xs:\n        total += x\n    return total\n';
    const purePath = path.join(os.tmpdir(), 'kaze-p21-pure.kaze');
    fs.writeFileSync(purePath, pure);
    try {
      const prep = host.prepare(pure, 'main');
      if (!prep.ok) throw new Error('prepare failed: ' + prep.text);
      const invoked = host.invoke('[]');
      if (!invoked.ok) throw new Error('invoke failed: ' + invoked.text);
      compared++;
      if (JSON.parse(invoked.text) !== 10) failures.push('VM execution: expected 10, got ' + invoked.text);
    } catch (error) {
      traps++;
      failures.push('VM execution trap: ' + error.message);
    } finally {
      fs.rmSync(purePath, { force: true });
    }
  }

  // Stdlib suites are flattened first: the embedded compiler reads one file.
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'kaze-p21-stdlib.'));
  try {
    for (const file of args.stdlib) {
      const bundled = execFileSync('python3', [path.join(__dirname, '..', 'bundle-imports.py'), file],
        { encoding: 'utf8', maxBuffer: 64 * 1024 * 1024 });
      const flat = path.join(tmp, path.basename(file));
      fs.writeFileSync(flat, bundled);
      try {
        const nativeCompile = native(args.bin, 'compile', flat);
        if (!nativeCompile.ok) {
          failures.push(path.basename(file) + ' stdlib: the native compiler rejects the bundled suite');
          continue;
        }
        compare(path.basename(file) + ' stdlib compile', host.compile(bundled), nativeCompile);
        compare(path.basename(file) + ' stdlib emit-c', host.emitC(bundled), native(args.bin, 'emit-c', flat));
      } catch (error) {
        traps++;
        failures.push(path.basename(file) + ': wasm trap: ' + error.message);
      }
    }
    // Execute a pure suite in the wasm VM and compare with the native host.
    for (const file of args.runStdlib) {
      const bundled = execFileSync('python3', [path.join(__dirname, '..', 'bundle-imports.py'), file],
        { encoding: 'utf8', maxBuffer: 64 * 1024 * 1024 });
      const flat = path.join(tmp, 'run-' + path.basename(file));
      fs.writeFileSync(flat, bundled);
      try {
        const prep = host.prepare(bundled, 'main');
        if (!prep.ok) throw new Error('prepare failed: ' + prep.text);
        const invoked = host.invoke('[]');
        if (!invoked.ok) throw new Error('invoke failed: ' + invoked.text);
        let nativeValue = '';
        try {
          const out = execFileSync(process.env.KAZE_HOST || 'bin/kaze-host', ['run', flat, '--ticks', '8'],
            { encoding: 'utf8', maxBuffer: 64 * 1024 * 1024 });
          const lines = out.trim().split('\n');
          nativeValue = lines[lines.length - 1].trim();
        } catch (error) {
          nativeValue = String(error.stdout || '').trim().split('\n').pop();
        }
        compared++;
        const wasmValue = String(JSON.parse(invoked.text));
        if (wasmValue !== nativeValue) {
          failures.push(path.basename(file) + ' stdlib run: wasm ' + wasmValue + ' native ' + nativeValue);
        }
      } catch (error) {
        traps++;
        failures.push(path.basename(file) + ': wasm trap: ' + error.message);
      }
    }
  } finally {
    fs.rmSync(tmp, { recursive: true, force: true });
  }

  console.log(`wasm-runner: ${compared} comparisons, ${failures.length} failures, ${traps} traps`);
  if (failures.length > 0) {
    for (const failure of failures.slice(0, 10)) console.log('  ' + failure);
    process.exit(1);
  }
  console.log('wasm-runner: kaze.wasm matches the native compiler and 0 runtime traps');
}

main().catch((error) => {
  console.error('wasm-runner: ' + error.message);
  process.exit(1);
});
