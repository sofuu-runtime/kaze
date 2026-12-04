'use strict';

// Content-Length framing and server binary resolution for JSON-RPC over stdio.
// Kept separate from extension.js so it can be tested with plain Node, without
// the `vscode` API.

const fs = require('fs');
const path = require('path');

function encode(message) {
  const body = Buffer.from(JSON.stringify(message), 'utf8');
  return Buffer.concat([
    Buffer.from(`Content-Length: ${body.length}\r\n\r\n`, 'ascii'),
    body,
  ]);
}

// Incremental Content-Length decoder. Chunks are accumulated as buffers and
// joined once, when a frame's body is complete; the previous version
// concatenated the whole pending buffer into a new allocation on every stdio
// chunk, which made one large frame O(n^2) in the number of chunks.
function createDecoder(onMessage) {
  let header = '';
  let want = 0;
  let inBody = false;
  let body = [];
  let bodyBytes = 0;

  function emit() {
    const text = body.length === 1
      ? body[0].toString('utf8')
      : Buffer.concat(body, bodyBytes).toString('utf8');
    body = [];
    bodyBytes = 0;
    inBody = false;
    try {
      onMessage(JSON.parse(text));
    } catch (e) {
      // A malformed body is the server's problem; keep the stream alive.
    }
  }

  return function feed(chunk) {
    let at = 0;
    while (at < chunk.length) {
      if (!inBody) {
        // A terminator can straddle the chunk boundary, so scan the last
        // three header bytes together with the new chunk.
        const tailLen = Math.min(header.length, 3);
        const scan = header.slice(header.length - tailLen) + chunk.toString('ascii', at);
        const end = scan.indexOf('\r\n\r\n');
        if (end < 0) {
          header += chunk.toString('ascii', at);
          // No real header is this long. Three bytes are all a boundary
          // scan needs, and the cap stops a server that never terminates.
          if (header.length > 65536) header = header.slice(-3);
          return;
        }
        header = header.slice(0, header.length - tailLen) + scan.slice(0, end);
        at += end + 4 - tailLen;
        const match = /(?:^|\r\n)Content-Length:\s*(\d+)/i.exec(header);
        header = '';
        if (!match) {
          // Not a frame header. Drop it and rescan, as the old decoder did.
          continue;
        }
        want = parseInt(match[1], 10);
        inBody = true;
        body = [];
        bodyBytes = 0;
        if (want === 0) {
          emit();
          continue;
        }
      }
      const need = want - bodyBytes;
      const available = chunk.length - at;
      if (available < need) {
        body.push(chunk.slice(at));
        bodyBytes += available;
        return;
      }
      body.push(chunk.slice(at, at + need));
      bodyBytes += need;
      at += need;
      emit();
    }
  };
}

// LSP CompletionItemKind is 1-based; VS Code's CompletionItemKind is 0-based
// (Text = 0). Passing the LSP number through made a function look like a
// constructor and a keyword look like a snippet.
function completionKind(lspKind) {
  const kind = Number.isInteger(lspKind) ? lspKind : 0;
  return kind > 0 ? Math.min(kind - 1, 24) : 0;
}

function needsLspSubcommand(cmdPath, pathMod) {
  const base = pathMod.basename(cmdPath).toLowerCase();
  return base === 'kaze-host' || base === 'kaze' || base === 'kaze-host.exe' || base === 'kaze.exe';
}

// Resolve the C99/Kaze language server command and args without Rust.
// Preference:
//   1. Explicit `kaze.lsp.path` setting
//   2. `<workspace>/bin/kaze-host` or `<workspace>/kaze/bin/kaze-host`
//   3. `kaze-host` on PATH
function resolveServerSpec({
  configuredPath = '',
  configuredArgs = null,
  workspaceRoots = [],
  existsSync = fs.existsSync,
  pathModule = path,
} = {}) {
  const explicit = String(configuredPath || '').trim();
  const hasExplicitArgs = Array.isArray(configuredArgs) && configuredArgs.length > 0;
  const customArgs = hasExplicitArgs ? configuredArgs.map(String) : null;

  if (explicit) {
    return {
      command: explicit,
      args: customArgs || (needsLspSubcommand(explicit, pathModule) ? ['lsp'] : []),
    };
  }

  for (const root of workspaceRoots || []) {
    if (!root) continue;
    const candidates = [
      pathModule.join(root, 'bin', 'kaze-host'),
      pathModule.join(root, 'kaze', 'bin', 'kaze-host'),
      pathModule.join(root, 'bin', 'kaze-host.exe'),
      pathModule.join(root, 'kaze', 'bin', 'kaze-host.exe'),
    ];
    for (const candidate of candidates) {
      if (existsSync(candidate)) {
        return {
          command: candidate,
          args: customArgs || ['lsp'],
        };
      }
    }
  }

  return {
    command: 'kaze-host',
    args: customArgs || ['lsp'],
  };
}

module.exports = { encode, createDecoder, completionKind, resolveServerSpec };
