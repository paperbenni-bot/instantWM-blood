#!/usr/bin/env bash
# Launch display harnesses with a disposable session bus. Set these paths
# before starting the daemon so activated services also use the test home.
set -euo pipefail
home=$(mktemp -d)
trap 'rm -rf "$home"' EXIT
unset DBUS_SESSION_BUS_ADDRESS DBUS_STARTER_ADDRESS DBUS_STARTER_BUS_TYPE
unset DISPLAY WAYLAND_DISPLAY WAYLAND_SOCKET XAUTHORITY SWAYSOCK
export HOME=$home XDG_RUNTIME_DIR=$home XDG_CONFIG_HOME=$home/config
export XDG_DATA_HOME=$home/data XDG_STATE_HOME=$home/state XDG_CACHE_HOME=$home/cache
dbus-run-session --config-file="$(dirname "$0")/test-bus.conf" -- "$@"
