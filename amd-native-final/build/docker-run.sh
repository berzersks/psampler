#!/usr/bin/env bash
# Shared launch contract for the packaged reference toolchain.
set -euo pipefail
amd_image='sha256:3af540bbaae3e2326dff095e87e77cdc6d5d9bf3011822d48230a90427ce1c1a'
amd_docker="${AMD_DOCKER:-docker}"
if [[ -z ${AMD_DOCKER:-} && -x /snap/docker/current/bin/docker ]]; then
    amd_docker=/snap/docker/current/bin/docker
fi
amd_cfg=$(mktemp -d)
trap 'rm -rf -- "$amd_cfg"' EXIT

amd_session() {
    local -a mounts=()
    while [[ $1 != -- ]]; do
        mounts+=("$1")
        shift
    done
    shift
    "$amd_docker" --config "$amd_cfg" --host "${AMD_DOCKER_ENDPOINT:-unix:///var/run/docker.sock}" \
        run --rm --pull=never --network none --read-only --cap-drop ALL --pids-limit 64 \
        --ulimit core=0 --user "$(id -u):$(id -g)" --workdir /pkg \
        --tmpfs /tmp:rw,exec,nosuid,nodev,size=128m \
        --mount "type=bind,src=$amd_root,dst=/pkg,readonly" \
        --entrypoint /usr/bin/setpriv "${mounts[@]}" "$amd_image" --no-new-privs -- "$@"
}
