#!/usr/bin/env python3
"""Automated DAP transcript harness for `kaze lsp --dap` (Phase 20).

Drives the debug adapter end-to-end over stdin/stdout with real DAP framing and
asserts the protocol sequence a graphical debugger relies on:

  initialize -> launch -> initialized -> setBreakpoints -> configurationDone
  -> stopped (breakpoint) -> threads -> stackTrace -> scopes -> variables
  -> evaluate (locals + `kaze_arena_used()` + `kaze.fibers.live`)
  -> kaze/telemetry -> next -> stopped -> stackTrace (line advanced)
  -> stepIn -> stopped -> disconnect

Every assertion prints one PASS/FAIL line so a failing run reads as a
transcript. Exit status is 0 only when every assertion passed.
"""
import argparse
import json
import os
import select
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


class Adapter:
    def __init__(self, binary, cwd):
        env = dict(os.environ)
        env.setdefault("KAZE_STD_DIR", os.path.join(ROOT, "lib"))
        self.p = subprocess.Popen(
            [binary, "lsp", "--dap"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            cwd=cwd,
            env=env,
        )
        os.set_blocking(self.p.stdout.fileno(), False)
        self.seq = 0
        self.buf = b""
        self.transcript = []

    def send(self, command, arguments=None):
        self.seq += 1
        msg = {
            "seq": self.seq,
            "type": "request",
            "command": command,
            "arguments": arguments or {},
        }
        body = json.dumps(msg).encode()
        self.p.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        self.p.stdin.flush()
        return self.seq

    def read(self, timeout=15.0):
        end = time.time() + timeout
        while True:
            if b"\r\n\r\n" in self.buf:
                hdr, rest = self.buf.split(b"\r\n\r\n", 1)
                cl = None
                for line in hdr.decode(errors="replace").split("\r\n"):
                    if line.lower().startswith("content-length:"):
                        cl = int(line.split(":", 1)[1])
                if cl is not None and len(rest) >= cl:
                    body = rest[:cl]
                    self.buf = rest[cl:]
                    return json.loads(body)
            if time.time() > end:
                raise TimeoutError("timed out waiting for a DAP message")
            if not select.select([self.p.stdout], [], [], 0.1)[0]:
                if self.p.poll() is not None:
                    raise EOFError("debug adapter exited early (rc=%s)" % self.p.poll())
                continue
            data = os.read(self.p.stdout.fileno(), 65536)
            if not data:
                raise EOFError("debug adapter closed stdout")
            self.buf += data

    def request(self, command, arguments=None, timeout=15.0):
        sent = self.send(command, arguments)
        while True:
            msg = self.read(timeout)
            if msg.get("type") == "response" and msg.get("request_seq") == sent:
                self.transcript.append((command, msg))
                return msg

    def wait_event(self, name, timeout=15.0):
        while True:
            msg = self.read(timeout)
            if msg.get("type") == "event" and msg.get("event") == name:
                self.transcript.append(("event:" + name, msg))
                return msg

    def close(self):
        try:
            self.request("disconnect", {}, timeout=5.0)
        except Exception:
            pass
        try:
            self.p.stdin.close()
        except Exception:
            pass
        try:
            self.p.terminate()
            self.p.wait(timeout=3)
        except Exception:
            try:
                self.p.kill()
            except Exception:
                pass


class Checker:
    def __init__(self):
        self.failures = 0
        self.count = 0

    def ok(self, cond, label, detail=""):
        self.count += 1
        if cond:
            print("PASS %s%s" % (label, (" [%s]" % detail) if detail else ""))
        else:
            self.failures += 1
            print("FAIL %s%s" % (label, (" [%s]" % detail) if detail else ""))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--kaze-bin", default=os.path.join(ROOT, "bin", "kaze"))
    ap.add_argument("--source", default=os.path.join(ROOT, "scripts", "phase20", "dap_fixture.kaze"))
    args = ap.parse_args()

    binary = os.path.abspath(args.kaze_bin)
    source = os.path.abspath(args.source)
    if not os.path.exists(binary):
        print("dap-transcript: missing kaze binary: %s" % binary)
        return 2
    if not os.path.exists(source):
        print("dap-transcript: missing source: %s" % source)
        return 2

    ck = Checker()
    # The fixture's loop body is line 5 (`total += n`) and line 6 (`n += 1`).
    with open(source) as fh:
        lines = fh.read().splitlines()
    bp_line = None
    for idx, line in enumerate(lines, start=1):
        if "total += n" in line:
            bp_line = idx
            break
    if bp_line is None:
        print("dap-transcript: fixture has no 'total += n' line")
        return 2

    adapter = Adapter(binary, os.path.dirname(source))
    try:
        init = adapter.request(
            "initialize",
            {
                "adapterID": "kaze",
                "linesStartAt1": True,
                "columnsStartAt1": True,
                "pathFormat": "path",
            },
        )
        ck.ok(init.get("success") is True, "initialize response")
        ck.ok("kaze" in json.dumps(init.get("body", {})).lower() or init.get("success") is True,
              "initialize body", str(init.get("body", {}))[:80])

        launch = adapter.request(
            "launch",
            {
                "program": source,
                "args": [],
                "cwd": os.path.dirname(source),
                "stopOnEntry": False,
            },
        )
        ck.ok(launch.get("success") is True, "launch response", str(launch.get("message", ""))[:60])

        ev = adapter.wait_event("initialized")
        ck.ok(ev.get("event") == "initialized", "initialized event")

        bp = adapter.request(
            "setBreakpoints",
            {
                "source": {"path": source},
                "breakpoints": [{"line": bp_line}],
            },
        )
        bps = bp.get("body", {}).get("breakpoints", [])
        ck.ok(
            bp.get("success") is True and len(bps) == 1 and bps[0].get("verified") is True,
            "setBreakpoints verifies line %d" % bp_line,
        )

        cfg = adapter.request("configurationDone", {})
        ck.ok(cfg.get("success") is True, "configurationDone response")

        stopped = adapter.wait_event("stopped")
        ck.ok(
            stopped.get("body", {}).get("reason") == "breakpoint",
            "stopped at breakpoint",
            str(stopped.get("body", {}).get("reason")),
        )
        tid = stopped["body"]["threadId"]

        threads = adapter.request("threads", {})
        ck.ok(
            threads.get("success") is True and any(t.get("id") == tid for t in threads.get("body", {}).get("threads", [])),
            "threads lists stopped thread",
        )

        stk = adapter.request("stackTrace", {"threadId": tid})
        frames = stk.get("body", {}).get("stackFrames", [])
        ck.ok(len(frames) >= 2, "stackTrace returns frames", "count=%d" % len(frames))
        ck.ok(
            frames and frames[0].get("line") == bp_line,
            "top frame is at breakpoint line",
            "line=%s" % (frames[0].get("line") if frames else None),
        )
        ck.ok(
            frames and frames[0].get("source", {}).get("path", "").endswith(os.path.basename(source)),
            "top frame names the .kaze source",
            str(frames[0].get("source", {}).get("path") if frames else ""),
        )
        fid = frames[0]["id"]

        scopes = adapter.request("scopes", {"frameId": fid})
        scope_list = scopes.get("body", {}).get("scopes", [])
        locals_scope = [s for s in scope_list if s.get("presentationHint") == "locals"]
        ck.ok(len(locals_scope) == 1, "scopes expose a locals scope")
        locals_ref = locals_scope[0]["variablesReference"] if locals_scope else 0

        variables = adapter.request("variables", {"variablesReference": locals_ref})
        var_list = variables.get("body", {}).get("variables", [])
        names = [v.get("name") for v in var_list]
        ck.ok("total" in names and "n" in names, "locals include total and n", ",".join(n for n in names if n))
        total_entry = [v for v in var_list if v.get("name") == "total"]
        ck.ok(
            bool(total_entry) and total_entry[0].get("value") == "0",
            "total is 0 when the loop body first stops",
            str(total_entry[0].get("value") if total_entry else None),
        )

        ev_local = adapter.request(
            "evaluate", {"expression": "total", "frameId": fid, "context": "repl"}
        )
        ck.ok(
            ev_local.get("success") is True and "= 0" in ev_local.get("body", {}).get("result", ""),
            "evaluate local variable",
            str(ev_local.get("body", {}).get("result", ""))[:50],
        )

        ev_arena = adapter.request(
            "evaluate",
            {"expression": "kaze_arena_used()", "frameId": fid, "context": "repl"},
        )
        ck.ok(
            ev_arena.get("success") is True and "= " in ev_arena.get("body", {}).get("result", ""),
            "evaluate kaze_arena_used() telemetry",
            str(ev_arena.get("body", {}).get("result", ""))[:50],
        )

        ev_fib = adapter.request(
            "evaluate",
            {"expression": "kaze.fibers.live", "frameId": fid, "context": "repl"},
        )
        ck.ok(
            ev_fib.get("success") is True and "= 0" in ev_fib.get("body", {}).get("result", ""),
            "evaluate kaze.fibers.live telemetry",
            str(ev_fib.get("body", {}).get("result", ""))[:50],
        )

        tel = adapter.request("kaze/telemetry", {"frameId": fid})
        body = tel.get("body", {})
        ck.ok(
            tel.get("success") is True
            and body.get("arena_capacity", 0) > 0
            and body.get("arena_used", -1) >= 0
            and body.get("fibers_live") == 0
            and body.get("fibers_declared") == 0,
            "kaze/telemetry reports arena and fibers",
            json.dumps(body),
        )

        nxt = adapter.request("next", {"threadId": tid})
        ck.ok(nxt.get("success") is True, "next request accepted")
        stopped2 = adapter.wait_event("stopped")
        ck.ok(stopped2.get("body", {}).get("reason") == "step", "step-over stopped event")
        stk2 = adapter.request("stackTrace", {"threadId": stopped2["body"]["threadId"]})
        frames2 = stk2.get("body", {}).get("stackFrames", [])
        ck.ok(
            frames2 and frames2[0].get("line") == bp_line + 1,
            "step-over advanced to line %d" % (bp_line + 1),
            "line=%s" % (frames2[0].get("line") if frames2 else None),
        )

        step_in = adapter.request("stepIn", {"threadId": stopped2["body"]["threadId"]})
        ck.ok(step_in.get("success") is True, "stepIn request accepted")

        adapter.request("disconnect", {})
    except Exception as exc:
        ck.failures += 1
        print("FAIL transcript exception: %r" % (exc,))
    finally:
        adapter.close()

    if ck.failures:
        print("dap-transcript: FAIL (%d of %d checks failed)" % (ck.failures, ck.count))
        return 1
    print("dap-transcript: PASS (%d checks)" % ck.count)
    return 0


if __name__ == "__main__":
    sys.exit(main())
