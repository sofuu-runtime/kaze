# kaze-lang

Python packaging wrapper for the Kaze programming language toolchain. The wheel
installs the `kaze` console script, which locates the native `kaze` executable
(through `KAZE_BIN`, an adjacent `bin/kaze`, or `PATH`) and forwards arguments
and exit status unchanged.

```bash
pip install kaze-lang
kaze version
```

Building the toolchain itself requires a C99 compiler; see the repository at
<https://github.com/sofuu-runtime/kaze> and `scripts/build-cli.sh`. The wrapper
is offline and never downloads a binary.
