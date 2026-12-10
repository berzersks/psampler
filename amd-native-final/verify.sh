#!/usr/bin/env bash
set -euo pipefail
amd_root=$(cd -- "$(dirname -- "$0")" && pwd -P)
source "$amd_root/build/docker-run.sh"
options=()
mounts=()
rebuild=false
while [[ $# -gt 0 ]]; do
    case "$1" in
        --smoke-wav)
            [[ $# -ge 2 && -f $2 ]]
            input=$(realpath -e -- "$2")
            mounts+=(--mount "type=bind,src=$input,dst=/x012.wav,readonly")
            options+=(--smoke-wav /x012.wav)
            shift 2
            ;;
        *)
            if $rebuild || [[ $1 == -* || ! -d $1 ]]; then
                echo 'Uso: ./verify.sh [DIRETORIO_RECOMPILADO] [--smoke-wav WAV_X012_EXISTENTE]' >&2
                exit 2
            fi
            input=$(cd -- "$1" && pwd -P)
            mounts+=(--mount "type=bind,src=$input,dst=/rebuilt,readonly")
            options+=(--artifacts /rebuilt)
            rebuild=true
            shift
            ;;
    esac
done
amd_session "${mounts[@]}" -- python3 -B /pkg/build/verify.py "${options[@]}"
