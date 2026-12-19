# kaze-lang

Node launcher for the Kaze toolchain (`kaze`). The package does not bundle a
compiler rewrite: `bin/kaze.js` locates the native `kaze` executable and
forwards arguments, standard I/O and exit status unchanged.

Lookup order:

1. `KAZE_BIN` / `KAZE_BIN_PATH`
2. an optional platform package `kaze-<os>-<arch>` under `node_modules/`
3. `kaze` on `PATH`

The launcher is offline and never downloads a binary. Install the toolchain
from <https://github.com/sofuu-runtime/kaze> or build it with
`bash scripts/build-cli.sh`.
