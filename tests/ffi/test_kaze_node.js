// Smoke test for the in-process kaze_node addon.
//
//   KAZE_NODE_ADDON=/tmp/kaze_ffi/kaze_node.node node dist/ffi/test_kaze_node.js
'use strict';

const path = process.env.KAZE_NODE_ADDON || '/tmp/kaze_ffi/kaze_node.node';
const kaze = require(path);

const failures = [];
function expect(ok, label) {
  if (ok) {
    console.log('ok   ' + label);
  } else {
    failures.push(label);
    console.log('FAIL ' + label);
  }
}

function runUntil(vm, maxLoops = 10000) {
  let status = kaze.SLICE_YIELD;
  for (let i = 0; i < maxLoops; i++) {
    status = vm.step(4096);
    if (status === kaze.SLICE_DONE || status === kaze.SLICE_ERR || status === kaze.SLICE_CAP_REQ) break;
  }
  return status;
}

// -- compile/check ---------------------------------------------------------
const v = kaze.version();
expect(v.ok && v.text.length > 0, 'version: ' + v.text);

const good = kaze.check('action main() -> num:\n    return 1 + 2\n');
expect(good.ok, 'check accepts a valid program');

const bad = kaze.check('action main() -> num:\n    return nope\n');
expect(!bad.ok && bad.err_code === 'E_KAZE_CHECK' && bad.text.includes('E_KAZE_UNKNOWN_NAME'),
  'check rejects an unknown name');

const compiled = kaze.compile('action main() -> num:\n    return 6 * 7\n');
expect(compiled.ok && /^[0-9a-f]+$/.test(compiled.text), 'compile returns hex bytecode');
const raw = kaze.compileBytes('action main() -> num:\n    return 6 * 7\n');
expect(Buffer.isBuffer(raw) && raw.equals(Buffer.from(compiled.text, 'hex')),
  'compileBytes matches compile hex');

// -- VM without a host -----------------------------------------------------
let vm = new kaze.VM(compiled.text, 1 << 20, 100000);
expect(vm.items.length === 1 && vm.items[0].name === 'main', 'VM exposes item metadata');
expect(vm.start('main'), 'VM starts main');
let status = runUntil(vm);
let out = vm.finish();
expect(status === kaze.SLICE_DONE && out.ok && out.value === 42,
  'VM runs a pure program to 42 (got ' + JSON.stringify(out.value) + ')');

// -- Kaze -> host: capability allow ----------------------------------------
const calls = [];
const allowHost = {
  authorise(family, verb, args) { return true; },
  cap_dispatch(family, verb, args) {
    calls.push([family, verb, JSON.parse(args)]);
    return 'pong';
  },
};

const src = 'needs: tool\naction main() -> text:\n    return tool.call("ping", "x")\n';
let comp = kaze.compile(src);
vm = new kaze.VM(comp.text, 1 << 20, 100000);
vm.setHost(allowHost);
vm.start('main');
status = runUntil(vm);
out = vm.finish();
expect(status === kaze.SLICE_DONE && out.ok && out.value === 'pong',
  'allowed capability returns the host value');
expect(calls.length === 1 && calls[0][0] === 'tool' && calls[0][1] === 'call' &&
  JSON.stringify(calls[0][2]) === '["ping","x"]', 'host saw the exact call ' + JSON.stringify(calls));

// -- Kaze -> host: authorise denial is uncatchable --------------------------
const denyHost = {
  authorise() { return 'E_CAP_DENIED: test policy'; },
  cap_dispatch() { throw new Error('dispatch must not run after a denial'); },
};

comp = kaze.compile(src);
vm = new kaze.VM(comp.text, 1 << 20, 100000);
vm.setHost(denyHost);
vm.start('main');
status = runUntil(vm);
out = vm.finish();
expect(status === kaze.SLICE_ERR && !out.ok && out.error_code === 'E_CAP_DENIED',
  'authorise denial fails closed with E_CAP_DENIED');

// A try/otherwise around the call cannot swallow the denial.
const guarded = 'needs: tool\naction main() -> num:\n    try:\n' +
  '        let r = tool.call("ping", "x")\n        return 1\n' +
  '    otherwise:\n        return 2\n';
comp = kaze.compile(guarded);
vm = new kaze.VM(comp.text, 1 << 20, 100000);
vm.setHost(denyHost);
vm.start('main');
status = runUntil(vm);
out = vm.finish();
expect(status === kaze.SLICE_ERR && out.error_code === 'E_CAP_DENIED',
  'try/otherwise cannot catch a capability denial');

// -- host -> Kaze: grant envelope -----------------------------------------
const grantHost = {
  grants: ['log'],
  cap_dispatch() { return 'ok'; },
};

comp = kaze.compile(src);
vm = new kaze.VM(comp.text, 1 << 20, 100000);
vm.setHost(grantHost);
vm.start('main');
status = runUntil(vm);
out = vm.finish();
expect(status === kaze.SLICE_ERR && out.error_code === 'E_CAP_DENIED' &&
  out.error_message.includes('tool'),
  'host grant set denies a declared-but-ungranted capability');

// An explicit empty grants array denies too.
vm = new kaze.VM(comp.text, 1 << 20, 100000);
vm.setHost(allowHost, []);
vm.start('main');
status = runUntil(vm);
out = vm.finish();
expect(status === kaze.SLICE_ERR && out.error_code === 'E_CAP_DENIED',
  'explicit empty grants denies');

// No host at all: fail closed with E_CAP_MISSING.
vm = new kaze.VM(comp.text, 1 << 20, 100000);
vm.start('main');
status = runUntil(vm);
out = vm.finish();
expect(status === kaze.SLICE_ERR && out.error_code === 'E_CAP_MISSING',
  'no host fails closed with E_CAP_MISSING');

// -- async: host defers, JS resumes ---------------------------------------
const seen = [];
const asyncHost = {
  cap_dispatch(family, verb, args) {
    seen.push([family, verb]);
    return kaze.ASYNC;
  },
};

comp = kaze.compile(src);
vm = new kaze.VM(comp.text, 1 << 20, 100000);
vm.setHost(asyncHost, ['tool']);
vm.start('main');
status = runUntil(vm);
expect(status === kaze.SLICE_CAP_REQ, 'host ASYNC pauses the VM');
const pending = vm.pending();
expect(pending !== null && pending.family === 'tool' && pending.verb === 'call' &&
  pending.args_json === '["ping","x"]', 'pending request is exposed ' + JSON.stringify(pending));
expect(vm.supply('pong'), 'supply resumes the paused call');
status = runUntil(vm);
out = vm.finish();
expect(status === kaze.SLICE_DONE && out.value === 'pong',
  'resumed VM finishes with the supplied value');

// -- run convenience ------------------------------------------------------
out = kaze.run('action main() -> num:\n    return 2 + 3\n', 'main', 100000, 1 << 20);
expect(out.ok && out.value === 5, 'run compiles and executes in one call');
out = kaze.run(src, 'main', 100000, 1 << 20, allowHost, ['tool']);
expect(out.ok && out.value === 'pong', 'run supports a JS host');

// -- fuel exhaustion is bounded ------------------------------------------
const spin = 'action main() -> num:\n    let i = 0\n    while i < 1000000 bounded 1000000:\n' +
  '        i += 1\n    return i\n';
comp = kaze.compile(spin);
vm = new kaze.VM(comp.text, 1 << 20, 100);
vm.start('main');
status = runUntil(vm);
out = vm.finish();
expect(status === kaze.SLICE_ERR && out.error_code === 'E_TIMEOUT',
  'fuel exhaustion traps with E_TIMEOUT');

console.log();
if (failures.length > 0) {
  console.log('FAILED ' + failures.length + ': ' + failures.join(', '));
  process.exit(1);
}
console.log('all kaze_node checks passed');
