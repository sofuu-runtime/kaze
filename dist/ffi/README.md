# Kaze host FFI bridges

Pure C99 in-process embeddings of the Kaze compiler and the resumable VM:

| File | Host | Module name |
| :--- | :--- | :--- |
| `kaze_py.c` | CPython C-API | `kaze_py` |
| `kaze_node.c` | Node-API (N-API) | `kaze_node` |

Both link the same engine sources (`dist/kaze_embed.c`, `dist/kaze_vm.c`,
`dist/kaze_bc_verify.c`, `dist/kaze_rt.c`). There is no Rust toolchain, no
subprocess and no temporary file: the compiler, the bytecode verifier and the
bytecode VM run in the host process.

## Build and test

```sh
bash scripts/build-ffi.sh
```

The script compiles the bridge sources with the project's strict C99 flags,
builds them against the engine, and runs both suites:

* `tests/ffi/test_kaze_py.py`
* `tests/ffi/test_kaze_node.js`

A bridge is reported SKIP when the development headers or host runtime are
absent; it is never reported as a pass without a run.

## Capability contract

The bridges implement both directions of capability enforcement.

**Kaze -> host.** A program may only call a capability family it declared in
`needs:`. The bridge also requires the family to be in the host's grant set
when one is supplied. Only then are the host callbacks invoked:

* `authorise(family, verb, args_json)` -- return a truthy value to allow, a
  falsy value to deny (`E_CAP_DENIED`), or an `E_...: message` string for a
  specific denial. A denial is not catchable by `otherwise`.
* `cap_dispatch(family, verb, args_json)` -- return a JSON-serialisable result,
  or raise/throw to fail the call (`E_KAZE_HOST` unless the exception message
  starts with a known `E_...` code). Return the `ASYNC` sentinel to pause the
  VM; resume with `VM.supply(...)`.

**host -> Kaze.** The host answers capability calls (inline or deferred), and
the grant set is an explicit envelope: an empty list grants nothing, and an
omitted list leaves policy to `authorise`. A host callback exception becomes a
structured Kaze error instead of unwinding through the VM.

## Python sketch

```python
import kaze_py

compiled = kaze_py.compile('needs: tool\naction main() -> text:\n    return tool.call("ping", "x")\n')
vm = kaze_py.VM(compiled["text"], arena_bytes=1 << 20, fuel_limit=100000)
vm.set_host({
    "authorise": lambda family, verb, args: True,
    "cap_dispatch": lambda family, verb, args: "pong",
}, grants=["tool"])
vm.start("main")
while vm.step(4096) == kaze_py.SLICE_YIELD:
    pass
print(vm.finish()["value"])   # pong
```

## Node sketch

```js
const kaze = require('./kaze_node.node');

const compiled = kaze.compile('needs: tool\naction main() -> text:\n    return tool.call("ping", "x")\n');
const vm = new kaze.VM(compiled.text, 1 << 20, 100000);
vm.setHost({
  authorise: (family, verb, args) => true,
  cap_dispatch: (family, verb, args) => 'pong',
}, ['tool']);
vm.start('main');
while (vm.step(4096) === kaze.SLICE_YIELD) {}
console.log(vm.finish().value);   // pong
```
