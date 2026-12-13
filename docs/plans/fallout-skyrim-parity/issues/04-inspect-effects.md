# 04: `inspect kind='effects'`, active effects on an actor

Status: needs-info
Blocked by: the new cheats and tools mod (see spec.md, "Overlap with the new cheats and tools mod")
Type: task

## When the cheats and tools mod is ready

This ticket waits for the new cheats and tools mod (spec.md, "Overlap with the new cheats and tools mod"). First read
what it exposes for reading active effects (it likely applies or removes effects, chems or perks already): its registered tool (`cheatstoolsfo4` / `cheatstoolsfo4vr` in `GET /api/tools`, or
`inspect kind='registrants'`) and its source. Then pick one, and record the choice here:

- **It already answers this** through its tool: use it as is, and drop or shrink this ticket to what it lacks (the
  Skyrim-shaped keys below, a missing runtime).
- **It has the engine code but no read-only answer**: add one there, as its own tool action or an `inspect` kind
  registered through the C-ABI (`RegisterToolExtension`), so devbench keeps no second copy.
- **A general devbench tool is the better home** (useful without the mod installed): move the engine code into
  devbench, and any per-runtime layout or ID into FO4-CommonLib, and have the mod call devbench or the library.

The contract, engine path and checks below still hold for whichever side implements it.

## Why

Chems, perks, armor and mods' buffs all land as active effects. A test that uses a chem or equips an item needs to
see the effect arrive and expire.

## Contract (Skyrim's, keep it)

`{ target, count, activeEffects: [{ spell, effect, magnitude, duration, elapsed }] }`, `formId` (an actor,
default the player). Skyrim: `src/platform/skyrim/Tools.cpp`, `kind == "effects"` (about line 1818).

## Fallout engine path

- `MagicTarget::GetActiveEffectList()` (virtual, vtable slot 7 in `Actor.h`'s `MagicTarget`) returns
  `ActiveEffectList { BSTArray<BSTSmartPointer<ActiveEffect>> data; iterating }`. Prefer the virtual over the
  `activeEffects` member (`+0x238` in a process structure): a virtual survives a runtime's layout change, the
  member does not. Confirm the vtable slot on VR (the `MagicTarget` vtable is not runtime-switched).
- `ActiveEffect` (`RE/Bethesda/ActiveEffect.h`): `spell` (`MagicItem*`), `effect` (`EffectItem*`, whose base
  effect is the `EffectSetting`), `elapsedSeconds`, `duration`, `magnitude`, `flags` (`kInactive`, `kDispelled`).
- **The library's offsets look wrong**: `displacementSpell` is commented `+0x70` and `elapsedSeconds` `+0x74`,
  which cannot both hold for an 8-byte pointer. Check the real layout first (read one effect with `memory` on flat
  and VR, compare with a known chem's magnitude and duration), fix `ActiveEffect.h` in FO4-CommonLib with a
  `static_assert`, and only then read the fields.
- Thread: the list is mutated on the main thread; read inside `RunAndWait`. Respect `iterating` if the engine is
  mid-walk (skip or retry once).

## Fallout differences

- Add `inactive` (the engine keeps conditioned-off effects in the list) and `source` (the item or perk form, from
  `ActiveEffect::source`) so a test can tell "the chem's effect" from "the armor's effect". Keep Skyrim's keys.

## Done when

- After `player.additem` + `player.equipitem` of a chem (e.g. Buffout), its effects appear with a duration that
  counts down across two reads; after expiry they are gone. On AE and VR.
- `ActiveEffect.h` fixed and asserted in FO4-CommonLib if it was wrong, building in cross, VR-only and flat-only.
- Schema, fallback, FALLOUT4.md updated.
