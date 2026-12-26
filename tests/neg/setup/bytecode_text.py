#!/usr/bin/env python3
"""Create a fixture whose text constant exceeds the module writer's 100000-byte cap."""
import os
import sys

workdir = sys.argv[1]
os.makedirs(workdir, exist_ok=True)
path = os.path.join(workdir, "bytecode_text.kaze")
with open(path, "w", newline="\n") as f:
    f.write("action main() -> num:\n")
    f.write('    let s = "%s"\n' % ("a" * 100001))
    f.write("    return len(s)\n")
