#!/usr/bin/env node
/*
 * kaze.js -- the npm launcher for the Kaze toolchain.
 *
 * The compiler is distributed as a native executable rather than a re-packaged
 * JavaScript bundle. This launcher finds the installed `kaze` binary and
 * forwards argv, stdio and the exit status unchanged, so `npx kaze` behaves
 * exactly like the binary:
 *
 *   1. KAZE_BIN / KAZE_BIN_PATH environment override
 *   2. a sibling native binary placed by an optional platform package
 *      (node_modules/kaze-<platform>-<arch>/bin/kaze)
 *   3. a `kaze` already on PATH
 *
 * It never downloads anything: a missing binary is a clear diagnostic and
 * exit status 127, not a surprise network fetch.
 */
'use strict';

const fs = require('fs');
const path = require('path');
const { spawnSync } = require('child_process');

function isExecutable(p) {
  try {
    fs.accessSync(p, fs.constants.X_OK);
    return fs.statSync(p).isFile();
  } catch (e) {
    return false;
  }
}

function platformTag() {
  const archMap = { arm64: 'arm64', x64: 'x64', arm: 'arm', ia32: 'ia32' };
  const osMap = { darwin: 'darwin', linux: 'linux', win32: 'win32' };
  const os = osMap[process.platform] || process.platform;
  const arch = archMap[process.arch] || process.arch;
  return os + '-' + arch;
}

function candidates() {
  const out = [];
  if (process.env.KAZE_BIN) out.push(process.env.KAZE_BIN);
  if (process.env.KAZE_BIN_PATH) out.push(process.env.KAZE_BIN_PATH);
  const exe = process.platform === 'win32' ? 'kaze.exe' : 'kaze';
  const here = __dirname;
  const pkgRoot = path.resolve(here, '..');
  const nmRoot = path.resolve(pkgRoot, '..');
  out.push(path.join(nmRoot, 'kaze-' + platformTag(), 'bin', exe));
  out.push(path.join(pkgRoot, 'native', platformTag(), exe));
  out.push(path.join(pkgRoot, 'bin', exe));
  return out;
}

function isSelf(cand) {
  try {
    if (fs.realpathSync(cand) === fs.realpathSync(__filename)) return true;
    const fd = fs.openSync(cand, 'r');
    const buf = Buffer.alloc(256);
    const n = fs.readSync(fd, buf, 0, 256, 0);
    fs.closeSync(fd);
    const head = buf.slice(0, n).toString('utf8');
    if (head.startsWith('#!') && head.indexOf('kaze.js') >= 0) return true;
  } catch (e) {
    return false;
  }
  return false;
}

function findBinary() {
  for (const cand of candidates()) {
    if (isExecutable(cand) && !isSelf(cand)) return cand;
  }
  const pathEnv = process.env.PATH || '';
  const exe = process.platform === 'win32' ? 'kaze.exe' : 'kaze';
  for (const dir of pathEnv.split(path.delimiter)) {
    if (!dir) continue;
    const cand = path.join(dir, exe);
    if (isExecutable(cand) && !isSelf(cand)) return cand;
  }
  return null;
}

const bin = findBinary();
if (!bin) {
  process.stderr.write(
    'kaze: native toolchain binary not found.\n' +
      'Install Kaze from https://github.com/sofuu-runtime/kaze or set KAZE_BIN to its path.\n' +
      'This launcher is offline and does not download binaries.\n'
  );
  process.exit(127);
}

const res = spawnSync(bin, process.argv.slice(2), { stdio: 'inherit' });
if (res.error) {
  process.stderr.write('kaze: cannot execute ' + bin + ': ' + res.error.message + '\n');
  process.exit(126);
}
if (res.signal) {
  process.kill(process.pid, res.signal);
} else {
  process.exit(res.status === null ? 1 : res.status);
}
