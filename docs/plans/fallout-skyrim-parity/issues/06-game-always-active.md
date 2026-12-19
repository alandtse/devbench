# 06: `game getAlwaysActive / setAlwaysActive`

Status: ready-for-agent
Type: task

## Why

Flat pauses its main loop while unfocused, and every main-thread tool then times out (504). Today the only switch is
devbench's `alwaysActive` config, applied at `kGameDataReady` (`ApplyAlwaysActive` in
`src/platform/fallout4/main.cpp`). A test or an agent should be able to turn it on (or off, to test a mod's
pause behaviour) live.

## Contract (Skyrim's, keep it)

`getAlwaysActive` → `{ alwaysActive, windowFocused }`; `setAlwaysActive` (`enabled`: boolean) sets
`bAlwaysActive:General` live, not the INI file, and returns the same read back. Skyrim: `Tools.cpp`, actions near
line 548. Skyrim's `inspect state` also carries `alwaysActive` and `windowFocused` and a `warning` when the window
is in the background with it off; add those to Fallout's `inspect state` too (same keys).

## Fallout engine path

- `RE::GetINISetting("bAlwaysActive:General")` → `GetBinary()` / `SetBinary()`. The INI lookup ignores case since
  FO4-CommonLib `004422a`.
- `windowFocused`: the game window is the foreground window (`GetForegroundWindow()` against the game's main
  window, from `RE::BSGraphics` renderer data or `FindWindow` by the process; check what Skyrim uses and reuse
  the approach, in a Fallout host seam if it needs engine data).
- Does the engine read the setting each frame, or only at start? On flat 1.11.240 setting it at
  `kGameDataReady` worked, so it is read live at least after that point; check that `setAlwaysActive false` stops
  the loop when unfocused and `true` resumes it, on flat. On VR it does not matter (the HMD keeps the game
  running), but the answer must still be correct.
- `GetINISetting` runs on the listener thread in `ApplyAlwaysActive`'s style today; setting a bool is safe, but put
  it in `RunAndWait` to match the rest unless the game is paused (then the main thread will not run the task: this
  action must work exactly when the game is paused, so do it off the main thread and say why in a comment).

## Done when

- Flat AE: unfocus the window with it off (an `inspect state` times out or warns), `setAlwaysActive true` from REST
  (answered off the main thread), the game resumes; `false` pauses it again.
- `inspect state` reports `alwaysActive`, `windowFocused`, and the warning.
- Schema, fallback, FALLOUT4.md (its alwaysActive passage) updated.
