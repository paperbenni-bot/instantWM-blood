#!/bin/sh
# Debug DRM session: set the debug logger/autostart flags and reuse the normal
# Wayland session entry so systemd/portal lifecycle stays identical.
export INSTANTWM_LOG=debug
export INSTANTWM_AUTOSTART=0
SESSION_ENTRY="$(dirname "$0")/startinstantwm"
if [ -x "$SESSION_ENTRY" ]; then
    exec "$SESSION_ENTRY" --debug
fi
exec startinstantwm --debug
