#!/usr/bin/env bash
# agent_worktree.sh - create/remove per-agent git worktrees.
#
# Blood keeps workspace stores and package receipts in the user cache
# (~/.cache/blood by default), so linked worktrees need no shared .blood store
# or checkout-root marker. Normal commands work from the worktree root.
#
# Usage:
#   scripts/agent_worktree.sh new NAME [BASE]   # branch wt/NAME at BASE (default HEAD)
#   scripts/agent_worktree.sh rm NAME [--force]
#   scripts/agent_worktree.sh list
#
# Environment:
#   INSTANTWM_WORKTREES  parent dir for worktrees (default: <repo>/../.worktrees)
#
# Inside a worktree run `just check` / `scripts/test.sh vm|native`, or raw
# `blood check` / `blood test`; the default cache works without setup.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$SCRIPT_DIR/.." && pwd)"
WT_ROOT="${INSTANTWM_WORKTREES:-$(dirname "$REPO")/.worktrees}"

usage() {
    cat >&2 <<'EOF'
usage: scripts/agent_worktree.sh new NAME [BASE]
       scripts/agent_worktree.sh rm NAME [--force]
       scripts/agent_worktree.sh list
EOF
    exit 2
}

cmd="${1:-}"; shift || true
case "$cmd" in
    new)
        [ $# -ge 1 ] || usage
        name="$1"; base="${2:-HEAD}"
        path="$WT_ROOT/$name"
        branch="wt/$name"
        mkdir -p "$WT_ROOT"
        if [ -e "$path" ]; then
            echo "worktree path already exists: $path" >&2
            exit 1
        fi
        if git -C "$REPO" show-ref --verify --quiet "refs/heads/$branch"; then
            echo "branch $branch already exists; remove the old worktree first:" >&2
            echo "  $0 rm $name --force" >&2
            exit 1
        fi
        git -C "$REPO" worktree add -b "$branch" "$path" "$base"
        echo "created $path (branch $branch)"
        echo "next: cd $path && just check"
        ;;
    rm)
        [ $# -ge 1 ] || usage
        name="$1"; force="${2:-}"
        path="$WT_ROOT/$name"
        branch="wt/$name"
        if git -C "$REPO" worktree list --porcelain | grep -qx "worktree $path"; then
            if [ "$force" = "--force" ]; then
                git -C "$REPO" worktree remove --force "$path"
            else
                git -C "$REPO" worktree remove "$path"
            fi
        fi
        git -C "$REPO" worktree prune
        # Deleting the worktree should never silently discard unmerged work.
        if git -C "$REPO" show-ref --verify --quiet "refs/heads/$branch"; then
            if [ "$force" = "--force" ]; then
                git -C "$REPO" branch -D "$branch" >/dev/null
            elif git -C "$REPO" merge-base --is-ancestor "$branch" HEAD; then
                git -C "$REPO" branch -d "$branch" >/dev/null
            else
                echo "kept unmerged branch $branch (use --force to delete it)" >&2
            fi
        fi
        echo "removed $path"
        git -C "$REPO" worktree list
        ;;
    list)
        git -C "$REPO" worktree list
        ;;
    *)
        usage
        ;;
esac
