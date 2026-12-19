// worker.js -- runs kaze.wasm off the main thread.
//
// Two Emscripten modules share the same engine sources: the runtime module
// (check/compile/the bytecode VM) is loaded at boot, and the inspection module
// (AST/machine form and C99 emission) is fetched only when a panel needs it.
// Both are instantiated inside this worker, so the UI thread never compiles.

let runtimePromise = null;
let inspectPromise = null;
let classifierPromise = null;

function bootRuntime() {
  if (runtimePromise === null) {
    runtimePromise = import('./build/kaze.js').then(({ default: create }) => create());
  }
  return runtimePromise;
}

function bootInspect() {
  if (inspectPromise === null) {
    inspectPromise = import('./build/kaze-inspect.js').then(({ default: create }) => create());
  }
  return inspectPromise;
}

function bootClassifier() {
  if (classifierPromise === null) {
    classifierPromise = import('./build/classifier.js').then(({ default: create }) => create);
  }
  return classifierPromise;
}

function callString(module, name, signature, args) {
  return module.ccall(name, 'string', signature, args);
}

function callNumber(module, name, signature, args) {
  return module.ccall(name, 'number', signature, args);
}

self.onmessage = async (event) => {
  const message = event.data || {};
  const id = message.id;
  try {
    if (message.type === 'init') {
      await bootRuntime();
      self.postMessage({ id, type: 'ready' });
      return;
    }
    if (message.type === 'compile') {
      const module = await bootRuntime();
      const source = message.source;
      const check = callString(module, 'kaze_check', ['string'], [source]);
      const ok = callNumber(module, 'kaze_last_ok', [], []) !== 0;
      let machine = '';
      let c = '';
      if (ok) {
        const inspect = await bootInspect();
        machine = callString(inspect, 'kaze_to_machine', ['string'], [source]);
        c = callString(inspect, 'kaze_emit_c', ['string'], [source]);
      }
      self.postMessage({ id, type: 'compiled', ok, check, machine, c });
      return;
    }
    if (message.type === 'classify') {
      const create = await bootClassifier();
      let output = '';
      const module = await create({
        noInitialRun: true,
        print: (line) => { output += line + '\n'; },
        printErr: (line) => { output += line + '\n'; },
      });
      const code = module.callMain([`--x0=${message.x0}`, `--x1=${message.x1}`]);
      const text = output.trim();
      self.postMessage({ id, type: 'classified', ok: code === 0, text: code === 0 ? text : (text || 'classifier exited ' + code) });
      return;
    }
    if (message.type === 'prepare') {
      const module = await bootRuntime();
      const ok = callNumber(module, 'kaze_prepare', ['string', 'string'],
        [message.source, message.entry || 'main']) !== 0;
      const text = ok ? 'prepared' : callString(module, 'kaze_out', [], []);
      self.postMessage({ id, type: 'prepared', ok, text });
      return;
    }
    if (message.type === 'invoke') {
      const module = await bootRuntime();
      const out = callString(module, 'kaze_invoke', ['string'], [message.args || '']);
      const ok = callNumber(module, 'kaze_last_ok', [], []) !== 0;
      self.postMessage({ id, type: 'invoked', ok, out });
      return;
    }
    self.postMessage({ id, type: 'error', message: 'unknown request ' + message.type });
  } catch (error) {
    self.postMessage({ id, type: 'error', message: String(error && error.message ? error.message : error) });
  }
};
