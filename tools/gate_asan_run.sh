#!/bin/sh
# Run the whole corpus through the ASan build:  tools/gate_asan_run.sh  (writes build-gate-asan/asan_parity.log)
VC=$(ls -d "/c/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC/"* | tail -1)
export PATH="$VC/bin/Hostx64/x64:$PATH"
cd "$(dirname "$0")/.."
build-gate-asan/bin/max_gate_parity.exe --corpus all --first 5 > build-gate-asan/asan_parity.log 2>&1
echo "exit=$?" >> build-gate-asan/asan_parity.log
