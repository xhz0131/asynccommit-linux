#!/usr/bin/env bash
# run_tlc.sh - Official TLA+ TLC Model Checker runner for AsyncCommit specifications.
# Automatically downloads tla2tools.jar if missing (requires Java 11+ and network access on first run).
set -euo pipefail

DIR="$(cd "$(dirname "$0")" && pwd)"
TLA_DIR="${DIR}"
JAR="${DIR}/tla2tools.jar"

if ! command -v java >/dev/null 2>&1 || ! java -version >/dev/null 2>&1; then
    echo "[ERROR] Java Runtime (JDK 11+) is required to run official TLC." >&2
    exit 1
fi

if [ ! -f "$JAR" ]; then
    echo "[INFO] Downloading official TLA+ tools (tla2tools.jar v1.8.0)..."
    curl -fL -o "$JAR" "https://github.com/tlaplus/tlaplus/releases/download/v1.8.0/tla2tools.jar"
fi

echo "=== [1/2] Running Official TLC on AsyncCommitEpochRollover.tla ==="
(cd "$TLA_DIR" && java -XX:+UseParallelGC -cp "$JAR" tlc2.TLC -workers auto -config AsyncCommitEpochRollover.cfg AsyncCommitEpochRollover.tla)

echo "=== [2/2] Running Official TLC on CrashAtomicExtend.tla ==="
(cd "$TLA_DIR" && java -XX:+UseParallelGC -cp "$JAR" tlc2.TLC -workers auto -config CrashAtomicExtend.cfg CrashAtomicExtend.tla)

echo "=== ALL OFFICIAL TLC MODEL CHECKS PASSED ==="
