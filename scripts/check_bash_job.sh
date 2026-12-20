#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
jacquard="${JACQUARD_ROOT:?Set JACQUARD_ROOT to the Jacquard checkout}"
jar="${1:-${TLA2TOOLS_JAR:?Supply tla2tools.jar}}"
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
"${CXX:-c++}" -std=c++17 -I"$jacquard/include" -I. '-DSM_DEF="bash_fork/job.inc"' \
    "$jacquard/tools/emit_tla.cpp" -o "$tmp/emitter"
python3 "$jacquard/tools/tla.py" generate --emitter "$tmp/emitter" --output spec/session \
    --terminals '{"Confirmed", "Lost"}' --check
for model in BashJob BashCustody; do
    java -Xmx128m -XX:+UseParallelGC -jar "$jar" -workers 1 -cleanup -metadir "$tmp/$model" \
        -config "spec/session/$model.cfg" "spec/session/$model.tla"
done
