# cuttlefish-virtuallte

An add-on for Cuttlefish (pinned to v1.57.15) that runs a Cuttlefish guest on a
real LTE modem exposed through MBIM, instead of the simulated modem.

## Purpose

- `modem-mbim`: the Cuttlefish modem simulator, with an MBIM backend that drives
  a real modem through libmbim.
- A patched WebRTC frontend for call audio routing.
- Dispatchers, farm generator, CLI and Debian packaging so the add-on installs
  next to the official `cuttlefish-base` and `cuttlefish-user` packages without
  modifying them.

## Layout

| Path | Content |
|---|---|
| `src/modem/` | modem_simulator imported from the validated VirtualLTE branch |
| `src/cuttlefish/` | our own headers that the modem includes under upstream paths |
| `third_party/cuttlefish/` | Cuttlefish library subset, vendored unmodified at v1.57.15 |
| `patches/reference/` | cumulative diffs of the validated webRTC, run_cvd and sandbox changes |
| `UPSTREAM.md` | provenance of every vendored source |

## Status

Nothing is qualified yet. This repository only holds imported sources; there is
no build, no test run and no supported combination.
