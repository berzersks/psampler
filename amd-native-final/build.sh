#!/usr/bin/env bash
set -euo pipefail
amd_root=$(cd -- "$(dirname -- "$0")" && pwd -P)
host=false
if [[ ${1:-} == --host ]]; then
    host=true
    shift
fi
if [[ $# != 1 ]]; then
    echo 'Uso: ./build.sh [--host] DIRETORIO_NOVO' >&2
    exit 2
fi
mkdir -- "$1"
amd_out=$(cd -- "$1" && pwd -P)
if $host; then
    exec python3 -B "$amd_root/build/build.py" "$amd_out"
fi
source "$amd_root/build/docker-run.sh"
amd_session --mount "type=bind,src=$amd_out,dst=/output" -- python3 -B /pkg/build/build.py /output
