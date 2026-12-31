# kaze-echo-demo (Plan 36 E0)

Tiny opt-in native extension used as the ABI acceptance sample.

- Registers `echo_ping` and `echo_fail` through `kaze_ext_abi_v1`.
- `echo_fail` raises recoverable `E_EXT_ECHO_FAIL`.
- Shutdown is invoked from `kz_kir_rt_shutdown()`.
- Declared in `kaze.toml` `[extensions.echo]`; the compiler and CLI need no
  per-package edits beyond the generic Plan 36 E0 seam.
- `targets` include `native` and `wasm32`.

```
kaze run ext/echo_demo/main.kaze
kaze pkg verify --manifest ext/echo_demo/kaze.toml
```
