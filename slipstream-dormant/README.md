# slipstream-dormant: our work that is switched off in the Upstream Core Restoration (Package 21)

Package 21 takes every file of official PushFPS 4.7.1 as it is. What our fork (Package 20) had added or
changed is kept here, not built, not scanned by the build, the tests or the translation tools:

- `package-20/<path>`: every file of ours that official 4.7.1 does not have, at its Package 20 path
  (`include/veyra/...`, `src/...`, `shaders/...`, `qml/Veyra/...`, `tests/...`, `scripts/...`,
  `i18n/pending/...`, and the workflows that test them).
- `package-20/changes-to-upstream-files.patch`: our changes to files that upstream also has (engine loop,
  presenter, capture, graph, bridge, QML, build files), as `git diff` from our fork point (ed317efb, about
  3.2.0) to Package 20. It does not apply to 4.7.1 as it is; it is the reference for putting a feature back.

Rules for putting something back (the owner's, 7 December 2026):

1. Nothing returns before the restored foundation is confirmed smooth on the owner's PC.
2. One feature at a time, as a small hook that leaves upstream's timing, scheduling and presentation alone,
   off by default, with its files moved back to their paths.
3. Our timing and latency changes (Lower delay, Smoothness mode, admission, deadline, stall, late-frame and
   capture-pairing rules, presentation holds) do not return unless the owner asks.
4. Where upstream has the same feature (Crosshair Hold for HUD Guard and the soft-edged crosshair, Subtitle
   Hold), compare on hardware first and keep one implementation.

The complete Package 20 is also the branch `rollback/package-20` and the tag `package-20`.
