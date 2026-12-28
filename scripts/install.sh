#!/usr/bin/env bash
set -euo pipefail

# Build and install instantWM (Blood port) with display manager sessions,
# portal routing and the instantwmctl helper. Mirrors instantWM's
# scripts/install.sh, building the Blood packages in instantwm/ and ctl/.
# Uses `install` rather than `cp`: it unlinks and recreates the destination,
# so installing while an instantWM instance is running never hits ETXTBSY.

PREFIX="${PREFIX:-/usr/local}"
DESTDIR="${DESTDIR:-}"

BUILD_TYPE="release"
while [[ $# -gt 0 ]]; do
    case "$1" in
        debug)
            BUILD_TYPE="debug"
            ;;
        release)
            BUILD_TYPE="release"
            ;;
        *)
            echo "Usage: $0 [release|debug]" >&2
            exit 1
            ;;
    esac
    shift
done

SUPERTOOL="sudo"
if [[ -x /usr/bin/doas ]] && [[ -s /etc/doas.conf ]]; then
    SUPERTOOL="doas"
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(dirname "$SCRIPT_DIR")"

if ! command -v blood >/dev/null 2>&1; then
    echo "Error: blood not found in PATH (requires Blood 0.0.26)." >&2
    exit 1
fi

BLOOD_BUILD_ARGS=(build)
if [[ "$BUILD_TYPE" == "release" ]]; then
    BLOOD_BUILD_ARGS+=(--release)
fi
# Worktrees can point at a shared store explicitly; the main checkout uses
# Blood's default store.
if [[ -n "${BLOOD_DB:-}" ]]; then
    BLOOD_BUILD_ARGS+=(--db "$BLOOD_DB")
fi

build_package() {
    local package_dir="$1" label="$2"
    echo "Building $label ($BUILD_TYPE)..."
    (cd "$package_dir" && blood "${BLOOD_BUILD_ARGS[@]}")
}

build_package "$PROJECT_DIR/instantwm" "instantWM"
build_package "$PROJECT_DIR/ctl" "instantwmctl"

INSTANTWM_BIN="$PROJECT_DIR/instantwm/instantwm"
CTL_BIN="$PROJECT_DIR/ctl/ctl"

if [[ ! -f "$INSTANTWM_BIN" ]]; then
    echo "Error: $INSTANTWM_BIN not found. Build may have failed." >&2
    exit 1
fi
if [[ ! -f "$CTL_BIN" ]]; then
    echo "Error: $CTL_BIN not found. Build may have failed." >&2
    exit 1
fi

RESOURCE_DIR="$PROJECT_DIR/resources"
DESKTOP_DIR="$PROJECT_DIR/utils"

echo "Installing..."
$SUPERTOOL install -d "${DESTDIR}${PREFIX}/bin"
$SUPERTOOL install -d "${DESTDIR}/usr/share/xsessions"
$SUPERTOOL install -d "${DESTDIR}/usr/share/wayland-sessions"
$SUPERTOOL install -d "${DESTDIR}/usr/share/xdg-desktop-portal"
$SUPERTOOL install -d "${DESTDIR}/usr/share/xdg-desktop-portal/portals"
$SUPERTOOL install -d "${DESTDIR}/usr/lib/systemd/user"

# WM binary and instantwmctl helper
$SUPERTOOL install -m 755 "$INSTANTWM_BIN" "${DESTDIR}${PREFIX}/bin/instantwm"
$SUPERTOOL install -m 755 "$CTL_BIN" "${DESTDIR}${PREFIX}/bin/instantwmctl"

# Session environment / systemd graphical-session lifecycle helper.
$SUPERTOOL install -m 755 "$SCRIPT_DIR/instantwm-session" "${DESTDIR}${PREFIX}/bin/instantwm-session"

# X11 display manager session
$SUPERTOOL install -m 755 "$SCRIPT_DIR/startinstantos" "${DESTDIR}${PREFIX}/bin/startinstantos"
$SUPERTOOL install -m 644 "$DESKTOP_DIR/instantwm-x11.desktop" "${DESTDIR}/usr/share/xsessions/instantwm.desktop"

# Wayland display manager session
$SUPERTOOL install -m 755 "$SCRIPT_DIR/startinstantwm" "${DESTDIR}${PREFIX}/bin/startinstantwm"
$SUPERTOOL install -m 644 "$DESKTOP_DIR/instantwm-wayland.desktop" "${DESTDIR}/usr/share/wayland-sessions/instantwm-wayland.desktop"

# Wayland debug session (logs to ~/.instantwm.log)
$SUPERTOOL install -m 755 "$SCRIPT_DIR/instantwm-debug.sh" "${DESTDIR}${PREFIX}/bin/instantwm-debug"
$SUPERTOOL install -m 644 "$DESKTOP_DIR/instantwm-wayland-debug.desktop" "${DESTDIR}/usr/share/wayland-sessions/instantwm-debug.desktop"

# Remove orphans from the Jul 2026 session rename: the Wayland session used to
# ship as wayland-sessions/instantwm.desktop (session id `instantwm`) with an
# `instantwm-wayland` helper wrapper. That id collides with the X11 session id,
# and GDM resolves same-basename collisions in favour of Wayland, so a leftover
# file silently redirects "instantWM (X11)" logins into a Wayland session.
# Package upgrades clean their own tracked files; these removals cover copies
# left behind by earlier install.sh runs (e.g. under a different PREFIX).
$SUPERTOOL rm -f "${DESTDIR}/usr/share/wayland-sessions/instantwm.desktop"
$SUPERTOOL rm -f "${DESTDIR}${PREFIX}/bin/instantwm-wayland" "${DESTDIR}/usr/bin/instantwm-wayland" "${DESTDIR}/usr/local/bin/instantwm-wayland"

# Portal routing for Wayland screen sharing/screenshot support
$SUPERTOOL install -m 644 "$RESOURCE_DIR/instantwm-portals.conf" "${DESTDIR}/usr/share/xdg-desktop-portal/instantwm-portals.conf"
$SUPERTOOL install -Dm644 "$RESOURCE_DIR/instantwm.portal" "${DESTDIR}/usr/share/xdg-desktop-portal/portals/instantwm.portal"

# Graphical-session lifecycle anchor for user services
$SUPERTOOL install -m 644 "$RESOURCE_DIR/instantwm-session.target" "${DESTDIR}/usr/lib/systemd/user/instantwm-session.target"
if [[ -z "$DESTDIR" ]]; then
    systemctl --user daemon-reload
    if command -v systemctl >/dev/null 2>&1 &&
        systemctl --user is-active --quiet xdg-desktop-portal.service 2>/dev/null; then
        echo "Restarting xdg-desktop-portal to load updated portal configuration..."
        systemctl --user try-restart xdg-desktop-portal.service >/dev/null 2>&1 || true
    fi
fi

echo "Done. instantWM installed to ${DESTDIR}${PREFIX}/bin/instantwm"
echo "instantwmctl:     ${DESTDIR}${PREFIX}/bin/instantwmctl"
echo "Session helper:   ${DESTDIR}${PREFIX}/bin/instantwm-session"
echo "X11 session:      ${DESTDIR}/usr/share/xsessions/instantwm.desktop"
echo "Wayland session:  ${DESTDIR}/usr/share/wayland-sessions/instantwm-wayland.desktop"
echo "Wayland debug:    ${DESTDIR}/usr/share/wayland-sessions/instantwm-debug.desktop"
echo "Portal config:    ${DESTDIR}/usr/share/xdg-desktop-portal/instantwm-portals.conf"
echo "Session target:   ${DESTDIR}/usr/lib/systemd/user/instantwm-session.target"
