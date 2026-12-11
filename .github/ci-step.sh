#!/bin/bash
# usage: ci-step.sh <name> <command...>
# Runs one CI step. When it fails, its error lines and the end of its output
# also become error annotations, so the cause can be read through the
# check-runs API without the raw job log.
name="$1"
shift
log="${RUNNER_TEMP:-/tmp}/step-$(printf '%s' "$name" | tr -c 'A-Za-z0-9' '_').log"
set -o pipefail
"$@" 2>&1 | tee "$log"
status=${PIPESTATUS[0]}
if [ "$status" -ne 0 ]; then
  {
    grep -n -E "error:|FAILED:|CMake Error|Error:|!!|No such file|not found" "$log" | head -40
    echo "----- last lines"
    tail -n 60 "$log"
  } | cut -c1-300 > "$log.summary"
  python3 - "$name" "$status" "$log.summary" <<'EOF'
import sys
name, status, path = sys.argv[1:4]
text = open(path, encoding="utf-8", errors="replace").read()
chunks = [text[i:i + 3500] for i in range(0, len(text), 3500)][:8]
for n, chunk in enumerate(chunks, 1):
    message = chunk.replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")
    print(f"::error title={name} failed (exit {status}) {n}/{len(chunks)}::{message}")
EOF
fi
exit "$status"
