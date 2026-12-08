# Vendored sources

Upstream: https://github.com/google/android-cuttlefish, tag `v1.57.15`
(commit de4c8b977427d96cb387876232f8492e1a765960). Licence of the upstream
repository: Apache-2.0 (see `LICENSE`).

| Path here | Upstream path | Revision | Licence |
|---|---|---|---|
| `src/modem/` | `base/cvd/cuttlefish/host/commands/modem_simulator/` (89 files, with `unittest/`, `doc/`, `etc/`) | Cuttlefish v1.57.15 + our changes, source commit `041a675` of github.com/google/android-cuttlefish fork branch `feat/mbim-sim` | Apache-2.0 (upstream files); our added files are Apache-2.0 |
| `src/cuttlefish/host/libs/modem_call_audio/call_audio_state.h` | `base/cvd/cuttlefish/host/libs/modem_call_audio/call_audio_state.h` (absent from v1.57.15; our file) | commit `041a675` of the same fork branch | Apache-2.0 |
