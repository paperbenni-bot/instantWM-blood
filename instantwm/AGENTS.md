This is a Blood package (`package.blood` + `.blood` files).
Run `blood guide` for syntax/laws, `blood guide std` for typed stdlib signatures, and `blood guide list` for all topics.
Run `blood check` and `blood test` after edits (both auto-sync disk).

Start with the repo-root `AGENTS.md` and `docs/CODEMAP.md` for the file map,
data flow, host boundaries, test commands and how-to-change recipes. Blood
conventions: no `let mut`, no imports, `mut`/`move` at call sites. Use
`--db <main-repo>/.blood` in worktrees and `BLOOD_CC=clang-19` for release
builds/C host checks.
