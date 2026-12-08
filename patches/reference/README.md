# Reference patches

Cumulative diffs from Cuttlefish `v1.57.15` to commit `041a675` (fork branch
`feat/mbim-sim`), one per area. They are generated with
`git diff v1.57.15 041a675 -- <path>`; the seven intermediate commits are
squashed.

| File | Upstream path | Content |
|---|---|---|
| `webrtc.diff` | `base/cvd/cuttlefish/host/frontend/webrtc` | Call audio routing in the webRTC process: router, audio_handler hook and bridges. Includes the call-state input (`-modem_call_audio_state_fd`) that `patches/webrtc/` replaces by a socket listener. |
| `modem_call_audio.diff` | `base/cvd/cuttlefish/host/libs/modem_call_audio` | The call-audio library (bridge, router and state header) that the webRTC patch builds on. |
| `run_cvd.diff` | `base/cvd/cuttlefish/host/commands/run_cvd` | run_cvd changes that start the modem simulator with the MBIM options and pass it the call-audio socket pair. |
| `process_sandboxer.diff` | `base/cvd/cuttlefish/host/commands/process_sandboxer` | sandbox2 policies for the modem simulator (MBIM node, cdc-wdm ioctls) and webRTC (ALSA device access), plus the sandbox manager changes. |

Only `webrtc.diff` (with the part of `modem_call_audio.diff` it needs) is
maintained, as the patch series `patches/webrtc/` (`docs/webrtc-patch.md`);
there the call state comes from a socket the frontend listens on, not from
run_cvd's socket pair. The other diffs
document what the add-on replaces (run_cvd wiring and the sandbox2 policies, the
modem one becoming the modem's own Landlock and seccomp sandbox) and are not
applied.
