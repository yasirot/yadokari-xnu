#!/bin/bash
set -euo pipefail
BIN="$1"
PAT="$2"
python3 - "$BIN" "$PAT" <<'PY'
import subprocess, sys
binp, pat = sys.argv[1], sys.argv[2]
out = subprocess.check_output(['/usr/lib/llvm-21/bin/llvm-objdump', '-d', '--macho', '--no-show-raw-insn', binp], text=True, errors='replace')
lines = out.splitlines()
for i, l in enumerate(lines):
    if pat in l:
        print(f'=== MATCH {i}: {l} ===')
        for j in range(max(0, i-60), min(len(lines), i+40)):
            print(lines[j])
PY
