// main.js -- the playground UI: editor, panels, and the WebGL flight twin.
//
// Every compile, inspect and run goes through worker.js -> kaze.wasm. The 3D
// twin is drawn by this file's small WebGL renderer (no external asset), and
// each frame's attitude is the output of the Kaze hover controller.

const $ = (id) => document.getElementById(id);
const statusEl = $('status');
const sourceEl = $('source');
const hintEl = $('hint');
const diagnosticsEl = $('diagnostics');
const astEl = $('ast');
const c99El = $('c99');
const shapesEl = $('shapes');
const proofEl = $('proof');
const resultEl = $('result');
const altEl = $('alt');
const thrustEl = $('thrust');
const fpsEl = $('fps');
const flyButton = $('fly');
const stopButton = $('stop');
const inspectButton = $('inspect');
const exampleSelect = $('example');

const worker = new Worker(new URL('./worker.js', import.meta.url), { type: 'module' });
const pending = new Map();
let nextId = 1;

function request(type, payload = {}) {
  const id = nextId++;
  return new Promise((resolve, reject) => {
    pending.set(id, { resolve, reject });
    worker.postMessage({ id, type, ...payload });
  });
}

worker.onmessage = (event) => {
  const message = event.data || {};
  const entry = pending.get(message.id);
  if (entry === undefined) return;
  pending.delete(message.id);
  if (message.type === 'error') entry.reject(new Error(message.message));
  else entry.resolve(message);
};

worker.onerror = (event) => {
  statusEl.textContent = 'worker failed: ' + (event.message || 'unknown error');
};

const examples = {};

async function loadExample(name) {
  if (examples[name] === undefined) {
    const response = await fetch('./examples/' + name + '.kaze');
    examples[name] = await response.text();
  }
  sourceEl.value = examples[name];
  hintEl.textContent = '';
  return examples[name];
}

function setPanel(el, text, bad) {
  el.textContent = text;
  el.className = bad ? 'bad' : '';
}

function hasTensorCalls(source) {
  return /\b(zeros|matmul|rms_norm|softmax|tensor_\w+|argmax)\s*\(/.test(source);
}

function tensorSummary(source, checkText, ok) {
  if (!hasTensorCalls(source)) return 'This program uses no tensor builtins.';
  const shapeLines = checkText.split('\n').filter((line) => /shape|tensor|rank|dimension/i.test(line));
  const lines = [];
  lines.push(ok
    ? 'The checker unified every tensor shape in this program.'
    : 'The checker rejected at least one tensor shape:');
  if (shapeLines.length > 0) lines.push(...shapeLines);
  else if (!ok) lines.push(checkText.trim());
  lines.push('Tensor execution stays native; the browser build compiles and type-checks the shapes.');
  return lines.join('\n');
}

function proofSummary(source, checkText) {
  const contracts = (source.match(/^\s*(requires?|ensures?)\b/gm) || []).length;
  const loops = (source.match(/\bbounded\b/g) || []).length;
  const lines = [];
  lines.push('Phase 16 SMT/Fourier-Motzkin certificates are produced by the native verifier;');
  lines.push('the browser build shows the static obligations it can see:');
  lines.push('  contracts: ' + contracts);
  lines.push('  bounded loops: ' + loops);
  const proofDiags = checkText.split('\n').filter((line) => /recursion|loop|contract|ensure|require|prove/i.test(line));
  if (proofDiags.length > 0) lines.push(...proofDiags);
  return lines.join('\n');
}

async function inspect() {
  inspectButton.disabled = true;
  try {
    const source = sourceEl.value;
    const result = await request('compile', { source });
    setPanel(diagnosticsEl, result.check, !result.ok);
    setPanel(astEl, result.ok ? result.machine : '(no AST: the program did not compile)');
    setPanel(c99El, result.ok ? result.c : '(no C: the program did not compile)');
    shapesEl.textContent = tensorSummary(source, result.check, result.ok);
    proofEl.textContent = proofSummary(source, result.check);
    return result;
  } finally {
    inspectButton.disabled = false;
  }
}

// ---- flight twin ---------------------------------------------------------

const canvas = $('view');
const gl = canvas.getContext('webgl');
const twin = {
  running: false,
  altitude: 0,
  target: 2,
  roll: 0,
  pitch: 0,
  thrust: 0.5,
  busy: false,
  last: 0,
  frames: 0,
  fpsAt: 0,
};

function compileShader(kind, text) {
  const shader = gl.createShader(kind);
  gl.shaderSource(shader, text);
  gl.compileShader(shader);
  if (!gl.getShaderParameter(shader, gl.COMPILE_STATUS)) {
    throw new Error(gl.getShaderInfoLog(shader) || 'shader failed');
  }
  return shader;
}

const program = gl.createProgram();
gl.attachShader(program, compileShader(gl.VERTEX_SHADER, `
  attribute vec3 aPos;
  attribute vec3 aColor;
  uniform mat4 uMVP;
  varying vec3 vColor;
  void main() {
    gl_Position = uMVP * vec4(aPos, 1.0);
    vColor = aColor;
  }`));
gl.attachShader(program, compileShader(gl.FRAGMENT_SHADER, `
  precision mediump float;
  varying vec3 vColor;
  void main() { gl_FragColor = vec4(vColor, 1.0); }`));
gl.linkProgram(program);
gl.useProgram(program);
const posLoc = gl.getAttribLocation(program, 'aPos');
const colorLoc = gl.getAttribLocation(program, 'aColor');
const mvpLoc = gl.getUniformLocation(program, 'uMVP');
const vbo = gl.createBuffer();

// matrix helpers (column-major, as WebGL expects)
function mat4Identity() { return new Float32Array([1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1]); }
function mat4Multiply(a, b) {
  const out = new Float32Array(16);
  for (let c = 0; c < 4; c++) for (let r = 0; r < 4; r++) {
    let s = 0;
    for (let k = 0; k < 4; k++) s += a[k * 4 + r] * b[c * 4 + k];
    out[c * 4 + r] = s;
  }
  return out;
}
function mat4Translate(x, y, z) { const m = mat4Identity(); m[12] = x; m[13] = y; m[14] = z; return m; }
function mat4Scale(x, y, z) { const m = mat4Identity(); m[0] = x; m[5] = y; m[10] = z; return m; }
function mat4RotateX(a) { const m = mat4Identity(), c = Math.cos(a), s = Math.sin(a); m[5]=c; m[6]=s; m[9]=-s; m[10]=c; return m; }
function mat4RotateY(a) { const m = mat4Identity(), c = Math.cos(a), s = Math.sin(a); m[0]=c; m[2]=-s; m[8]=s; m[10]=c; return m; }
function mat4RotateZ(a) { const m = mat4Identity(), c = Math.cos(a), s = Math.sin(a); m[0]=c; m[1]=s; m[4]=-s; m[5]=c; return m; }
function mat4Perspective(fovy, aspect, near, far) {
  const f = 1 / Math.tan(fovy / 2), nf = 1 / (near - far);
  return new Float32Array([f/aspect,0,0,0, 0,f,0,0, 0,0,(far+near)*nf,-1, 0,0,2*far*near*nf,0]);
}
function mat4LookAt(eye, center, up) {
  const z = norm(sub(eye, center));
  const x = norm(cross(up, z));
  const y = cross(z, x);
  return new Float32Array([
    x[0], y[0], z[0], 0,
    x[1], y[1], z[1], 0,
    x[2], y[2], z[2], 0,
    -dot(x, eye), -dot(y, eye), -dot(z, eye), 1,
  ]);
}
function sub(a, b) { return [a[0]-b[0], a[1]-b[1], a[2]-b[2]]; }
function cross(a, b) { return [a[1]*b[2]-a[2]*b[1], a[2]*b[0]-a[0]*b[2], a[0]*b[1]-a[1]*b[0]]; }
function dot(a, b) { return a[0]*b[0]+a[1]*b[1]+a[2]*b[2]; }
function norm(a) { const n = Math.hypot(a[0], a[1], a[2]) || 1; return [a[0]/n, a[1]/n, a[2]/n]; }

const vertices = [];
function pushTri(p0, p1, p2, color) {
  for (const p of [p0, p1, p2]) vertices.push(p[0], p[1], p[2], color[0], color[1], color[2]);
}
function pushQuad(a, b, c, d, color) { pushTri(a, b, c, color); pushTri(a, c, d, color); }
function pushBox(model, sx, sy, sz, color) {
  const p = (x, y, z) => {
    const v = [x * sx, y * sy, z * sz, 1];
    const out = [0, 0, 0];
    for (let r = 0; r < 3; r++) out[r] = model[r] * v[0] + model[4 + r] * v[1] + model[8 + r] * v[2] + model[12 + r];
    return out;
  };
  const a = p(-0.5,-0.5,-0.5), b = p(0.5,-0.5,-0.5), c = p(0.5,0.5,-0.5), d = p(-0.5,0.5,-0.5);
  const e = p(-0.5,-0.5,0.5), f = p(0.5,-0.5,0.5), g = p(0.5,0.5,0.5), h = p(-0.5,0.5,0.5);
  pushQuad(e, f, g, h, color);
  pushQuad(a, d, c, b, color);
  pushQuad(a, b, f, e, color);
  pushQuad(d, h, g, c, color);
  pushQuad(a, e, h, d, color);
  pushQuad(b, c, g, f, color);
}
function pushDisc(model, radius, color, segments = 18) {
  const center = [model[12], model[13], model[14]];
  for (let i = 0; i < segments; i++) {
    const a0 = (i / segments) * Math.PI * 2, a1 = ((i + 1) / segments) * Math.PI * 2;
    const p0 = [center[0] + Math.cos(a0) * radius, center[1], center[2] + Math.sin(a0) * radius];
    const p1 = [center[0] + Math.cos(a1) * radius, center[1], center[2] + Math.sin(a1) * radius];
    pushTri(center, p0, p1, color);
  }
}

function drawTwin(time) {
  gl.viewport(0, 0, canvas.width, canvas.height);
  gl.clearColor(0.043, 0.055, 0.075, 1);
  gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT);
  gl.enable(gl.DEPTH_TEST);

  vertices.length = 0;
  // ground grid at y = 0
  const gridColor = [0.16, 0.2, 0.26];
  for (let i = -5; i <= 5; i++) {
    pushBox(mat4Multiply(mat4Translate(i, -0.02, 0), mat4Scale(1, 1, 1)), 0.02, 0.01, 10, gridColor);
    pushBox(mat4Multiply(mat4Translate(0, -0.02, i), mat4Scale(1, 1, 1)), 10, 0.01, 0.02, gridColor);
  }

  const hoverY = 0.25 + twin.altitude * 0.6;
  let model = mat4Translate(0, hoverY, 0);
  model = mat4Multiply(model, mat4RotateZ(twin.roll));
  model = mat4Multiply(model, mat4RotateX(twin.pitch));
  const body = [0.55, 0.68, 0.85];
  const arm = [0.35, 0.4, 0.48];
  const rotor = [0.5, 0.78, 1.0];

  pushBox(model, 0.7, 0.16, 0.46, body);
  const spin = time * (2 + twin.thrust * 30);
  for (let i = 0; i < 4; i++) {
    const sx = i < 2 ? 1 : -1;
    const sz = i % 2 === 0 ? 1 : -1;
    const armModel = mat4Multiply(model, mat4Multiply(mat4Translate(sx * 0.45, 0, sz * 0.45), mat4RotateY(Math.atan2(sz, sx))));
    pushBox(armModel, 0.9, 0.06, 0.08, arm);
    const rotorModel = mat4Multiply(model, mat4Translate(sx * 0.82, 0.08, sz * 0.82));
    pushDisc(mat4Multiply(rotorModel, mat4RotateY(spin + i)), 0.26, rotor, 14);
  }

  const aspect = canvas.width / canvas.height;
  const proj = mat4Perspective(Math.PI / 4, aspect, 0.1, 60);
  const view = mat4LookAt([3.2, 2.3, 4.2], [0, 1.2, 0], [0, 1, 0]);
  const mvp = mat4Multiply(proj, view);

  gl.uniformMatrix4fv(mvpLoc, false, mvp);
  gl.bindBuffer(gl.ARRAY_BUFFER, vbo);
  gl.bufferData(gl.ARRAY_BUFFER, new Float32Array(vertices), gl.DYNAMIC_DRAW);
  gl.enableVertexAttribArray(posLoc);
  gl.vertexAttribPointer(posLoc, 3, gl.FLOAT, false, 24, 0);
  gl.enableVertexAttribArray(colorLoc);
  gl.vertexAttribPointer(colorLoc, 3, gl.FLOAT, false, 24, 12);
  gl.drawArrays(gl.TRIANGLES, 0, vertices.length / 6);
}

async function flightFrame(now) {
  if (!twin.running) return;
  const dt = twin.last === 0 ? 1 / 60 : Math.min(0.05, (now - twin.last) / 1000);
  twin.last = now;
  if (!twin.busy) {
    twin.busy = true;
    try {
      const out = await request('invoke', { args: JSON.stringify([twin.altitude, twin.target, dt]) });
      if (out.ok) {
        const state = JSON.parse(out.out);
        twin.roll = Number(state[0]) || 0;
        twin.pitch = Number(state[1]) || 0;
        twin.thrust = Number(state[2]) || 0;
        twin.altitude = Number(state[3]) || 0;
        altEl.textContent = twin.altitude.toFixed(2);
        thrustEl.textContent = twin.thrust.toFixed(2);
      } else {
        resultEl.textContent = out.out;
        stopFlight();
      }
    } finally {
      twin.busy = false;
    }
  }
  twin.frames++;
  if (now - twin.fpsAt > 1000) {
    fpsEl.textContent = String(twin.frames);
    twin.frames = 0;
    twin.fpsAt = now;
  }
  drawTwin(now / 1000);
  requestAnimationFrame(flightFrame);
}

function drawIdle() {
  twin.roll = Math.sin(performance.now() / 1200) * 0.05;
  drawTwin(performance.now() / 1000);
  if (!twin.running) requestAnimationFrame(drawIdle);
}

async function startFlight() {
  const source = sourceEl.value;
  const prep = await request('prepare', { source, entry: 'main' });
  if (!prep.ok) { resultEl.textContent = prep.text; return; }
  twin.running = true;
  twin.last = 0;
  flyButton.disabled = true;
  stopButton.disabled = false;
  resultEl.textContent = 'hover loop running in kaze.wasm';
  requestAnimationFrame(flightFrame);
}

function stopFlight() {
  const wasRunning = twin.running;
  twin.running = false;
  flyButton.disabled = false;
  stopButton.disabled = true;
  if (wasRunning) requestAnimationFrame(drawIdle);
}

async function runClassifier() {
  // This example is compiled to its own wasm module by the build script, so
  // the classifier is tensor execution in the browser, not the bytecode VM.
  const out = await request('classify', { x0: 0.3, x1: 0.8 });
  resultEl.textContent = out.ok ? 'classify([0.3, 0.8]) = ' + out.text : out.text;
}

// ---- wiring --------------------------------------------------------------

inspectButton.addEventListener('click', () => { inspect().catch((e) => setPanel(diagnosticsEl, String(e), true)); });
flyButton.addEventListener('click', () => {
  const name = exampleSelect.value;
  if (name === 'hover') startFlight().catch((e) => { resultEl.textContent = String(e); });
  else if (name === 'classifier') runClassifier().catch((e) => { resultEl.textContent = String(e); });
  else { resultEl.textContent = 'The tensor example is compiled and shape-checked only: tensor execution is native.'; inspect(); }
});
stopButton.addEventListener('click', stopFlight);
exampleSelect.addEventListener('change', () => {
  stopFlight();
  loadExample(exampleSelect.value).then(() => inspect());
});

(async () => {
  const bootStart = performance.now();
  try {
    await request('init');
    const bootMs = Math.round(performance.now() - bootStart);
    window.__kazeBootMs = bootMs;
    statusEl.textContent = 'kaze.wasm ready in ' + bootMs + ' ms';
  } catch (error) {
    statusEl.textContent = 'wasm failed to boot: ' + error.message;
    return;
  }
  await loadExample('hover');
  await inspect();
  drawIdle();
})();
