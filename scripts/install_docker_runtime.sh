#!/bin/bash
# Install the runtime and register it with the Docker engine as "container-runtime".
# Usage: sudo scripts/install_docker_runtime.sh [--default] [BINARY]
#   --default   also use it for containers that are started without --runtime
# Running containers are not affected: the engine only reloads its configuration.
set -eu

NAME=container-runtime
TARGET=/usr/local/bin/$NAME
CONFIG=${DOCKER_CONFIG_FILE:-/etc/docker/daemon.json}
DEFAULT=false
if [ "${1:-}" = --default ]; then
    DEFAULT=true
    shift
fi
BINARY=${1:-$(dirname "$0")/../build/ContainerRuntime_C}

[ "$(id -u)" -eq 0 ] || { echo "must be run as root" >&2; exit 1; }
command -v jq > /dev/null || { echo "needs jq (apt install jq)" >&2; exit 1; }
[ -x "$BINARY" ] || { echo "$BINARY does not exist: run ./compile.sh first" >&2; exit 1; }

mkdir -p "$(dirname "$CONFIG")"
[ -s "$CONFIG" ] || echo '{}' > "$CONFIG"
NEW=$(jq --arg name "$NAME" --arg path "$TARGET" --argjson default "$DEFAULT" '
    .runtimes[$name] = {path: $path} | if $default then ."default-runtime" = $name else . end' "$CONFIG")

install "$BINARY" "$TARGET"
if [ "$NEW" != "$(jq . "$CONFIG")" ]; then
    cp "$CONFIG" "$CONFIG.bak"
    printf '%s\n' "$NEW" > "$CONFIG"
    echo "updated $CONFIG (the old version is $CONFIG.bak)"
fi
if systemctl is-active --quiet docker; then
    systemctl reload docker
fi
echo "installed $TARGET; try: docker run --rm --runtime $NAME hello-world"
