# 07: `game advanceTime`, `getTimeScale`, `setTimeScale`

Status: needs-info
Blocked by: the new cheats and tools mod (see spec.md, "Overlap with the new cheats and tools mod")
Type: task

## When the cheats and tools mod is ready

This ticket waits for the new cheats and tools mod (spec.md, "Overlap with the new cheats and tools mod"). First read
what it exposes for changing the game clock or the game speed (time skip, timescale, slow motion): its registered tool (`cheatstoolsfo4` / `cheatstoolsfo4vr` in `GET /api/tools`, or
`inspect kind='registrants'`) and its source. Then pick one, and record the choice here:

- **It already answers this** through its tool: use it as is, and drop or shrink this ticket to what it lacks (the
  Skyrim-shaped keys below, a missing runtime).
- **It has the engine code but no read-only answer**: add one there, as its own tool action or an `inspect` kind
  registered through the C-ABI (`RegisterToolExtension`), so devbench keeps no second copy.
- **A general devbench tool is the better home** (useful without the mod installed): move the engine code into
  devbench, and any per-runtime layout or ID into FO4-CommonLib, and have the mod call devbench or the library.

The contract, engine path and checks below still hold for whichever side implements it.

## Why

- **advanceTime**: tests of anything on a game clock (chem durations past their real-time part, settlement
  timers, a mod's daily reset) without waiting or the Wait menu.
- **setTimeScale**: run the game slower to watch a fast animation (a weapon draw, a FRIK hand pose) or faster to
  get through a sequence, for a bounded time, then put it back.

## Contract (Skyrim's, keep it)

- `advanceTime` (`hours`, non-zero, may be negative, at most +/-100000) → `{ gameHour, daysPassed, day, month,
year }` read back the same tick, synchronous on the main thread. Skyrim: `Tools.cpp` near line 474. It sets
  `gameHour` and `gameDaysPassed` and walks `gameDay` / `gameMonth` / `gameYear` itself, because jumping the hour
  skips the engine's own rollover; it clamps the hour a little under 24 so the engine's day-rollover check does
  not fire a second time.
- `getTimeScale` → `{ requested, effective, owner, leased, leaseRemainingMs }`. `setTimeScale` (`scale`
  0.1..3.0, to 10.0 with `allowHigh`; 0 needs `freeze: true`; `holdMs` default 60000; `waitMs` default 2000;
  `requireReached`) answers one terminal snapshot `{ generation, state, requested, effective, owner, leased,
leaseRemainingMs, reached, applied, admissionMs, waitedMs }`; the scale is a lease that is restored when it runs
  out or the owner releases it. Skyrim: `src/platform/skyrim/TimeScaleControl.cpp` (278 lines) and the action near
  line 588.

## Fallout engine path

- Calendar: `RE::Calendar::GetSingleton()` (`RE/Bethesda/Calendar.h`) has the `TESGlobal*`s `gameYear`,
  `gameMonth`, `gameDay`, `gameHour`, `gameDaysPassed`, `timeScale`. Check the singleton's IDs resolve on NG/AE
  (a 0 NG ID stops the game) and whether `Calendar` has days-per-month data; Fallout's calendar is the real
  Gregorian one starting 2287-10-23, so month lengths come from the date (leap years included), unlike Skyrim's
  fixed table.
- Game speed: `RE::BSTimer` (`RE/Bethesda/BSTimer.h`): `QGlobalTimeMultiplier()` (live),
  `QGlobalTimeMultiplierTarget()`, `SetGlobalTimeMultiplier(mult, now)`, each with OG and NG IDs, VR via the f4 ID.
  This is what Skyrim's `setTimeScale` drives (BSTimer's multiplier, not the `timeScale` global, which is the game
  clock's speed). VATS and Jet use the same multiplier: a lease must not fight them; read what Skyrim's
  `TimeScaleControl` does when the live value moves under it, and report `displaced` if the game changed it.
- `TimeScaleControl` includes Skyrim's `Capture.h`, `GameClock.h`, `Recording.h` (for the refusals while a
  recording or capture runs). Split it: the lease state machine into `src/core/` (pure, unit-tested: accepted →
  written → reached / expired / displaced), the engine reads and writes per platform. Do not copy 278 lines.

## Fallout differences

- `advanceTime` does not run world updates (crops, settlement happiness): it only moves the clock, as on Skyrim.
  Say so in the description.
- No recording or capture on Fallout yet, so the 409 refusals do not apply; keep `allowTimeScale` in the schema
  only if capture (ticket 12) lands.

## Done when

- `advanceTime 30` moves the Pip-Boy date one day and 6 hours forward on AE and VR, across a month end too
  (test by first advancing to the 31st).
- `setTimeScale 0.25 holdMs 5000` slows the game visibly, `getTimeScale` shows the lease, and the scale returns
  to 1 after 5 s. `freeze: true` freezes. Lease logic unit-tested in core.
- Schema, fallback, FALLOUT4.md updated.
