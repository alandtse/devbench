# 08: `game getDifficulty / setDifficulty`

Status: needs-info
Blocked by: the new cheats and tools mod (see spec.md, "Overlap with the new cheats and tools mod")
Type: task

## When the cheats and tools mod is ready

This ticket waits for the new cheats and tools mod (spec.md, "Overlap with the new cheats and tools mod"). First read
what it exposes for changing difficulty (and reading it back): its registered tool (`cheatstoolsfo4` / `cheatstoolsfo4vr` in `GET /api/tools`, or
`inspect kind='registrants'`) and its source. Then pick one, and record the choice here:

- **It already answers this** through its tool: use it as is, and drop or shrink this ticket to what it lacks (the
  Skyrim-shaped keys below, a missing runtime).
- **It has the engine code but no read-only answer**: add one there, as its own tool action or an `inspect` kind
  registered through the C-ABI (`RegisterToolExtension`), so devbench keeps no second copy.
- **A general devbench tool is the better home** (useful without the mod installed): move the engine code into
  devbench, and any per-runtime layout or ID into FO4-CommonLib, and have the mod call devbench or the library.

The contract, engine path and checks below still hold for whichever side implements it.

## Why

Combat tests want a fixed difficulty (Very Easy to keep the player alive, Survival to test a mod's Survival
handling) regardless of what the save has.

## Contract (Skyrim's, keep the shape)

`getDifficulty` → `{ level, name }`; `setDifficulty` (`level`: a number or the name, any case) sets it on the loaded
player as the settings menu does and returns the same read back. Skyrim: `Tools.cpp` near line 564.

## Fallout engine path

- Set: `PlayerCharacter::SetDifficultyLevel(DIFFICULTY_LEVEL, force, updateHardcoreSettings)`
  (`RE/Bethesda/PlayerCharacter.h`, IDs 657344 / 2233057, tagged `VR: tested`). The pause menu passes
  `force=false, updateHardcoreSettings=true`; do the same.
- Levels (`RE/Bethesda/GamePlayFormulas.h`): 0 Very Easy, 1 Easy, 2 Normal, 3 Hard, 4 Very Hard, 5 Survival,
  6 True Survival. Names: `veryEasy`, `easy`, `normal`, `hard`, `veryHard`, `survival` (accept spaces and case).
- Read: FO4-CommonLib maps no getter or member for the current level. Find it: the `PlayerCharacter` field the
  setter writes (disassemble `SetDifficultyLevel` on flat and VR; `PlayerCharacter` is VR-laid-out in the cross
  build, so add a `RelocateMember` accessor in FO4-CommonLib, not a member read), or the "Game Difficulty" misc
  stat the setter also sets. Add the accessor in the library with each runtime's offset, tested.

## Fallout differences

- **Survival is not a plain level.** Entering it turns on hardcore settings (no fast travel, saves at beds, needs),
  and leaving Survival is one-way in the game's menu for the "True Survival" flag. Refuse `survival` unless
  `allowSurvival: true`, and say what it changes. Setting it on a test save is fine; on a real save it is not
  reversible through the menu.
- Fallout's names differ from Skyrim's (Novice..Legendary): the key `name` holds Fallout's name; do not map.

## Done when

- `setDifficulty veryEasy` then `getDifficulty` reads it back, the pause menu's settings show it, on AE and VR.
- The getter accessor is in FO4-CommonLib with flat and VR offsets (cross, VR-only, flat-only builds).
- Schema, fallback, FALLOUT4.md updated.
