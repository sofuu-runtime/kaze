// playground-smoke.js -- headless browser smoke test for playground/.
//
//   node scripts/phase21/playground-smoke.js --url http://127.0.0.1:8000/
//
// Requires Playwright and a Chromium build on this machine (KAZE_CHROMIUM
// overrides the executable). Asserts the cold-start budget, that the panels
// carry real compiler output, that the classifier runs, that the hover loop
// moves the twin, and that the WebGL canvas renders without a GL error.
'use strict';

const fs = require('node:fs');
const path = require('node:path');
const { chromium } = require('playwright');

function parseArgs(argv) {
  const out = { url: 'http://127.0.0.1:8000/' };
  for (let i = 2; i < argv.length; i++) {
    if (argv[i] === '--url') out.url = argv[++i];
  }
  return out;
}

function findChromium() {
  if (process.env.KAZE_CHROMIUM && fs.existsSync(process.env.KAZE_CHROMIUM)) return process.env.KAZE_CHROMIUM;
  try {
    const p = chromium.executablePath();
    if (p && fs.existsSync(p)) return p;
  } catch (_) { /* fall through to the cache scan */ }
  const cache = path.join(process.env.HOME || '', 'Library', 'Caches', 'ms-playwright');
  if (fs.existsSync(cache)) {
    for (const entry of fs.readdirSync(cache).sort().reverse()) {
      const candidates = [
        path.join(cache, entry, 'chrome-mac', 'Chromium.app', 'Contents', 'MacOS', 'Chromium'),
        path.join(cache, entry, 'chrome-mac-arm64', 'Google Chrome for Testing.app', 'Contents', 'MacOS', 'Google Chrome for Testing'),
        path.join(cache, entry, 'chrome-linux', 'chrome'),
      ];
      for (const candidate of candidates) if (fs.existsSync(candidate)) return candidate;
    }
  }
  return '';
}

function fail(message) {
  console.log('playground-smoke: FAIL ' + message);
  process.exit(1);
}

(async () => {
  const args = parseArgs(process.argv);
  const executablePath = findChromium();
  if (!executablePath) {
    console.log('playground-smoke: SKIP no Chromium found (set KAZE_CHROMIUM)');
    process.exit(77);
  }
  const browser = await chromium.launch({ executablePath, headless: true });
  const page = await browser.newPage();
  const pageErrors = [];
  page.on('pageerror', (error) => pageErrors.push('pageerror: ' + error.message));
  page.on('console', (message) => {
    if (message.type() === 'error' && !message.text().includes('Failed to load resource')) {
      pageErrors.push('console: ' + message.text());
    }
  });
  page.on('response', (response) => {
    if (response.status() >= 400) pageErrors.push('http ' + response.status() + ': ' + response.url());
  });

  await page.goto(args.url, { waitUntil: 'load' });
  await page.waitForFunction(() => window.__kazeBootMs !== undefined, null, { timeout: 30000 })
    .catch(() => fail('the wasm module never reported a boot time'));
  const bootMs = await page.evaluate(() => window.__kazeBootMs);
  if (!(bootMs < 500)) fail('cold start ' + bootMs + ' ms exceeds 500 ms');

  await page.waitForFunction(
    () => document.getElementById('diagnostics').textContent.includes('check: ok'),
    null, { timeout: 30000 }).catch(() => fail('the hover example did not compile'));

  const ast = await page.textContent('#ast');
  if (!ast.includes('(kaze')) fail('the AST panel does not carry machine form');
  const c99 = await page.textContent('#c99');
  if (!c99.includes('int main')) fail('the C99 panel does not carry emitted C');

  // Classifier example runs through the wasm VM.
  await page.selectOption('#example', 'classifier');
  await page.waitForFunction(
    () => document.getElementById('diagnostics').textContent.includes('check: ok'),
    null, { timeout: 30000 }).catch(() => fail('the classifier example did not compile'));
  await page.click('#fly');
  await page.waitForFunction(
    () => document.getElementById('result').textContent.includes('classify('),
    null, { timeout: 30000 }).catch(() => fail('the classifier did not run'));
  const classifyOut = await page.textContent('#result');
  if (!/classify\(\[0\.3, 0\.8\]\) = \d+/.test(classifyOut)) fail('classifier result malformed: ' + classifyOut);

  // Hover loop moves the twin and the WebGL canvas renders.
  await page.selectOption('#example', 'hover');
  await page.waitForFunction(
    () => document.getElementById('diagnostics').textContent.includes('check: ok'),
    null, { timeout: 30000 }).catch(() => fail('the hover example did not recompile'));
  await page.click('#fly');
  await page.waitForTimeout(1200);
  const alt = parseFloat(await page.textContent('#alt'));
  const thrust = parseFloat(await page.textContent('#thrust'));
  if (!(alt > 0)) fail('the twin altitude did not move: ' + alt);
  if (!(thrust > 0 && thrust <= 1)) fail('the twin thrust is out of range: ' + thrust);
  const fps = parseInt(await page.textContent('#fps'), 10);
  if (!(fps >= 60)) fail('the animation loop reports ' + fps + ' fps, below 60');
  await page.click('#stop');

  const glInfo = await page.evaluate(() => {
    const canvas = document.getElementById('view');
    const gl = canvas.getContext('webgl');
    if (!gl) return { ok: false, error: 'no WebGL context' };
    return { ok: gl.getError() === 0, error: 'GL error ' + gl.getError() };
  });
  if (!glInfo.ok) fail(glInfo.error);

  if (pageErrors.length > 0) fail(pageErrors.slice(0, 3).join('; '));
  await browser.close();
  console.log(`playground-smoke: PASS boot ${bootMs} ms, panels, classifier, hover ${alt.toFixed(2)} m at ${fps} fps, WebGL clean`);
})().catch((error) => {
  console.log('playground-smoke: FAIL ' + (error && error.message ? error.message : error));
  process.exit(1);
});
