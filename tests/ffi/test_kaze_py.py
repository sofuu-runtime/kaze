"""Smoke test for the in-process kaze_py extension.

Run from the build directory:

    PYTHONPATH=/tmp/kaze_ffi python3 test_kaze_py.py
"""
import json
import sys

import kaze_py

failures = []


def expect(ok, label):
    if ok:
        print("ok   " + label)
    else:
        failures.append(label)
        print("FAIL " + label)


def run_until(req, vm, max_loops=10000):
    status = kaze_py.SLICE_YIELD
    for _ in range(max_loops):
        status = vm.step(4096)
        if status in (kaze_py.SLICE_DONE, kaze_py.SLICE_ERR, kaze_py.SLICE_CAP_REQ):
            break
    return status


# -- compile/check ---------------------------------------------------------
v = kaze_py.version()
expect(v["ok"] and v["text"] != "", "version: " + v["text"])

good = kaze_py.check("action main() -> num:\n    return 1 + 2\n")
expect(good["ok"], "check accepts a valid program")

bad = kaze_py.check("action main() -> num:\n    return nope\n")
expect(not bad["ok"] and bad["err_code"] == "E_KAZE_CHECK" and "E_KAZE_UNKNOWN_NAME" in bad["text"],
       "check rejects an unknown name")

compiled = kaze_py.compile("action main() -> num:\n    return 6 * 7\n")
expect(compiled["ok"] and all(ch in "0123456789abcdef" for ch in compiled["text"]),
       "compile returns hex bytecode")
raw = kaze_py.compile_bytes("action main() -> num:\n    return 6 * 7\n")
expect(isinstance(raw, bytes) and raw == bytes.fromhex(compiled["text"]),
       "compile_bytes matches compile hex")

# -- VM without a host -----------------------------------------------------
vm = kaze_py.VM(compiled["text"], arena_bytes=1 << 20, fuel_limit=100000)
expect(vm.items and vm.items[0]["name"] == "main", "VM exposes item metadata")
expect(vm.start("main"), "VM starts main")
status = run_until(None, vm)
out = vm.finish()
expect(status == kaze_py.SLICE_DONE and out["ok"] and out["value"] == 42,
       "VM runs a pure program to 42 (got %r)" % (out["value"],))

# -- Kaze -> host: capability allow ----------------------------------------
calls = []


class AllowHost:
    authorise = lambda self, family, verb, args: True  # noqa: E731

    def cap_dispatch(self, family, verb, args):
        calls.append((family, verb, json.loads(args)))
        return "pong"


src = 'needs: tool\naction main() -> text:\n    return tool.call("ping", "x")\n'
comp = kaze_py.compile(src)
vm = kaze_py.VM(comp["text"], arena_bytes=1 << 20, fuel_limit=100000)
vm.set_host(AllowHost())
vm.start("main")
status = run_until(None, vm)
out = vm.finish()
expect(status == kaze_py.SLICE_DONE and out["ok"] and out["value"] == "pong",
       "allowed capability returns the host value")
expect(calls == [("tool", "call", ["ping", "x"])], "host saw the exact call %r" % (calls,))

# -- Kaze -> host: authorise denial is uncatchable -------------------------
class DenyHost:
    def authorise(self, family, verb, args):
        return "E_CAP_DENIED: test policy"

    def cap_dispatch(self, family, verb, args):
        raise AssertionError("dispatch must not run after a denial")


comp = kaze_py.compile(src)
vm = kaze_py.VM(comp["text"], arena_bytes=1 << 20, fuel_limit=100000)
vm.set_host(DenyHost())
vm.start("main")
status = run_until(None, vm)
out = vm.finish()
expect(status == kaze_py.SLICE_ERR and not out["ok"] and out["error_code"] == "E_CAP_DENIED",
       "authorise denial fails closed with E_CAP_DENIED")

# A try/otherwise around the call cannot swallow the denial.
guarded = ('needs: tool\naction main() -> num:\n    try:\n'
           '        let r = tool.call("ping", "x")\n        return 1\n'
           '    otherwise:\n        return 2\n')
comp = kaze_py.compile(guarded)
vm = kaze_py.VM(comp["text"], arena_bytes=1 << 20, fuel_limit=100000)
vm.set_host(DenyHost())
vm.start("main")
status = run_until(None, vm)
out = vm.finish()
expect(status == kaze_py.SLICE_ERR and out["error_code"] == "E_CAP_DENIED",
       "try/otherwise cannot catch a capability denial")

# -- host -> Kaze: grant envelope -----------------------------------------
class GrantHost:
    grants = ["log"]

    def cap_dispatch(self, family, verb, args):
        return "ok"


comp = kaze_py.compile(src)
vm = kaze_py.VM(comp["text"], arena_bytes=1 << 20, fuel_limit=100000)
vm.set_host(GrantHost())
vm.start("main")
status = run_until(None, vm)
out = vm.finish()
expect(status == kaze_py.SLICE_ERR and out["error_code"] == "E_CAP_DENIED"
       and "tool" in out["error_message"],
       "host grant set denies a declared-but-ungranted capability")

# An explicit empty grants list denies too.
vm = kaze_py.VM(comp["text"], arena_bytes=1 << 20, fuel_limit=100000)
vm.set_host(AllowHost(), grants=[])
vm.start("main")
status = run_until(None, vm)
out = vm.finish()
expect(status == kaze_py.SLICE_ERR and out["error_code"] == "E_CAP_DENIED",
       "explicit empty grants denies")

# No host at all: fail closed with E_CAP_MISSING.
vm = kaze_py.VM(comp["text"], arena_bytes=1 << 20, fuel_limit=100000)
vm.start("main")
status = run_until(None, vm)
out = vm.finish()
expect(status == kaze_py.SLICE_ERR and out["error_code"] == "E_CAP_MISSING",
       "no host fails closed with E_CAP_MISSING")

# -- async: host defers, Python resumes -----------------------------------
seen = []


class AsyncHost:
    def cap_dispatch(self, family, verb, args):
        seen.append((family, verb))
        return kaze_py.ASYNC


comp = kaze_py.compile(src)
vm = kaze_py.VM(comp["text"], arena_bytes=1 << 20, fuel_limit=100000)
vm.set_host(AsyncHost(), grants=["tool"])
vm.start("main")
status = run_until(None, vm)
expect(status == kaze_py.SLICE_CAP_REQ, "host ASYNC pauses the VM")
pending = vm.pending()
expect(pending is not None and pending["family"] == "tool" and pending["verb"] == "call"
       and pending["args_json"] == '["ping","x"]',
       "pending request is exposed %r" % (pending,))
expect(vm.supply("pong"), "supply resumes the paused call")
status = run_until(None, vm)
out = vm.finish()
expect(status == kaze_py.SLICE_DONE and out["value"] == "pong",
       "resumed VM finishes with the supplied value")

# -- run convenience ------------------------------------------------------
out = kaze_py.run("action main() -> num:\n    return 2 + 3\n", arena_bytes=1 << 20, fuel_limit=100000)
expect(out["ok"] and out["value"] == 5, "run compiles and executes in one call")
out = kaze_py.run(src, host=AllowHost(), grants=["tool"], arena_bytes=1 << 20, fuel_limit=100000)
expect(out["ok"] and out["value"] == "pong", "run supports a Python host")

# -- fuel exhaustion is bounded ------------------------------------------
spin = ("action main() -> num:\n    let i = 0\n    while i < 1000000 bounded 1000000:\n"
        "        i += 1\n    return i\n")
comp = kaze_py.compile(spin)
vm = kaze_py.VM(comp["text"], arena_bytes=1 << 20, fuel_limit=100)
vm.start("main")
status = run_until(None, vm)
out = vm.finish()
expect(status == kaze_py.SLICE_ERR and out["error_code"] == "E_TIMEOUT",
       "fuel exhaustion traps with E_TIMEOUT")

print()
if failures:
    print("FAILED %d: %s" % (len(failures), ", ".join(failures)))
    sys.exit(1)
print("all kaze_py checks passed")
