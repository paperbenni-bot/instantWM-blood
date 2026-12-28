# Documentation index

Start with the root [README](../README.md), [STATUS](../STATUS.md) and
[AGENTS](../AGENTS.md) (layout, invariants, commands). Code is documented by
module header comments beside the tests.

## Current docs

- [TESTING.md](TESTING.md) — test engines, isolation runner, verification model inventory.
- [BACKLOG.md](BACKLOG.md) — open work and the physical-seat checklist.
- [BACKEND-CONFORMANCE.md](BACKEND-CONFORMANCE.md) — Backend service conformance matrix.

## Architecture and parity

- [PARITY.md](architecture/PARITY.md) — Rust-to-Blood parity summary and high-severity finding index.
- [PROTOCOLS.md](architecture/PROTOCOLS.md) — Wayland protocol coverage checklist.

## Generated reports

- `RUNTIME-PERF.md` is written (gitignored) at the repository `docs/` root by
  `scripts/bench-runtime.sh` when run; it is not a hand-edited doc.

## Archive

[Dated audits, investigation notes and history snapshots](archive/README.md)
are archived under `archive/`. They describe earlier revisions, may contain
stale paths/counts, and are not maintained against the current tree.
