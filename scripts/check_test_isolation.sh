#!/usr/bin/env bash
# Substitute a probe for the compiler so the check runs inside the same
# namespaces as the actual test executable, without compiling the project.
set -euo pipefail
cd "$(dirname "$0")/.."
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
export PATH="$scratch:$PATH" BLOOD_DB="$scratch/store"
export XDG_CACHE_HOME="$scratch/cache" WAYLAND_DISPLAY=outside DISPLAY=:12345
export DBUS_SESSION_BUS_ADDRESS=unix:path=/run/outside TEST_SENTINEL=outside
touch "$scratch/outside"
cat > "$scratch/blood" <<'PROBE'
#!/usr/bin/env bash
set -euo pipefail
[[ -z ${TEST_SENTINEL:-} && -z ${WAYLAND_DISPLAY:-} ]]
[[ ! -e $(dirname "$0")/outside && ! -S /run/outside ]]
[[ -w "$HOME" && -w /tmp && ! -w package.blood ]]
[[ -d /tmp/.X11-unix && -w /tmp/.X11-unix ]]
[[ $(stat -c %a "$XDG_RUNTIME_DIR") == 700 ]]
[[ ! -e /dev/dri && ! -e /dev/input ]]
case " $* " in
    *" --engine vm --skip-tag integration "*)
        [[ -z ${DISPLAY:-} && -z ${DBUS_SESSION_BUS_ADDRESS:-} ]] ;;
    *" --engine native --tag integration "*)
        [[ -n $DISPLAY && $DISPLAY != :12345 ]]
        [[ -n $DBUS_SESSION_BUS_ADDRESS && $DBUS_SESSION_BUS_ADDRESS != unix:path=/run/outside ]]
        [[ -S /tmp/.X11-unix/X${DISPLAY#:} ]]
        services=$(dbus-send --session --print-reply --dest=org.freedesktop.DBus \
            /org/freedesktop/DBus org.freedesktop.DBus.ListActivatableNames)
        [[ $services != *org.freedesktop.Notifications* && $services != *org.freedesktop.portal.Desktop* ]] ;;
    *) exit 1 ;;
esac
PROBE
chmod +x "$scratch/blood"
scripts/test.sh vm
scripts/test.sh integration
echo "VM and native test isolation checks passed"
