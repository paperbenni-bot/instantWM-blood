#!/usr/bin/env bash
# Xvfb can create a 1280x800 framebuffer with a 1280x1024 RandR output.
# Align both on a private server before opening any WM connection.
set -euo pipefail
exec xvfb-run -a -s '-screen 0 1280x800x24 -nolisten tcp -noreset -extension GLX' bash -ec '
    modes=$(xrandr --query)
    if ! grep -Eq "^screen connected (primary )?1280x800\\+" <<<"$modes"; then
        if ! grep -Eq "^[[:space:]]+1280x800[[:space:]]" <<<"$modes"; then
            xrandr --newmode 1280x800 83.5 1280 1352 1480 1680 800 803 809 831
            xrandr --addmode screen 1280x800
        fi
        xrandr --output screen --mode 1280x800
    fi
    exec "$@"
' test-x11 "$@"
