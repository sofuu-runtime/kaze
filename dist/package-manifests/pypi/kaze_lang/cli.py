"""Locate and execute the native `kaze` binary without downloading anything.

Resolution order:
  1. KAZE_BIN / KAZE_BIN_PATH environment override
  2. a `kaze` beside the Python interpreter's prefix (bin/ or Scripts/)
  3. `kaze` on PATH

The wrapper forwards argv, standard streams and exit status, so every `kaze`
subcommand behaves exactly like the binary.
"""

import os
import shutil
import subprocess
import sys


def _candidates():
    for env in ("KAZE_BIN", "KAZE_BIN_PATH"):
        val = os.environ.get(env)
        if val:
            yield val
    exe = "kaze.exe" if os.name == "nt" else "kaze"
    bin_dir = "Scripts" if os.name == "nt" else "bin"
    yield os.path.join(sys.prefix, bin_dir, exe)
    yield os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "bin", exe)
    found = shutil.which("kaze")
    if found:
        yield found


def _is_self(cand):
    """True when cand is this wrapper script (console entry point), not the binary."""
    try:
        if os.path.realpath(cand) == os.path.realpath(__file__):
            return True
        if os.path.realpath(cand) == os.path.realpath(sys.argv[0]):
            return True
    except OSError:
        pass
    try:
        with open(cand, "rb") as fh:
            head = fh.read(512)
        if head.startswith(b"#!") and b"kaze_lang" in head:
            return True
    except OSError:
        return False
    return False


def find_kaze():
    """Return the path of the native kaze executable, or None."""
    for cand in _candidates():
        if cand and os.path.isfile(cand) and os.access(cand, os.X_OK):
            if _is_self(cand):
                continue
            return cand
    return None


def run_kaze(argv=None):
    """Run kaze with argv and return its exit status (127 when missing)."""
    args = list(sys.argv[1:] if argv is None else argv)
    binary = find_kaze()
    if binary is None:
        sys.stderr.write(
            "kaze: native toolchain binary not found.\n"
            "Install Kaze from https://github.com/sofuu-runtime/kaze or set KAZE_BIN to its path.\n"
            "This wrapper is offline and does not download binaries.\n"
        )
        return 127
    try:
        return subprocess.call([binary] + args)
    except OSError as exc:
        sys.stderr.write("kaze: cannot execute %s: %s\n" % (binary, exc))
        return 126


def main():
    sys.exit(run_kaze())


if __name__ == "__main__":
    main()
