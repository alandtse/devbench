# 05: `inspect kind='refs'`, identify or enumerate references

Status: needs-info
Blocked by: the new cheats and tools mod (see spec.md, "Overlap with the new cheats and tools mod")
Type: task

## When the cheats and tools mod is ready

This ticket waits for the new cheats and tools mod (spec.md, "Overlap with the new cheats and tools mod"). First read
what it exposes for finding references near the player or by form (it likely teleports to or spawns references already, so it has a reference walk): its registered tool (`cheatstoolsfo4` / `cheatstoolsfo4vr` in `GET /api/tools`, or
`inspect kind='registrants'`) and its source. Then pick one, and record the choice here:

- **It already answers this** through its tool: use it as is, and drop or shrink this ticket to what it lacks (the
  Skyrim-shaped keys below, a missing runtime).
- **It has the engine code but no read-only answer**: add one there, as its own tool action or an `inspect` kind
  registered through the C-ABI (`RegisterToolExtension`), so devbench keeps no second copy.
- **A general devbench tool is the better home** (useful without the mod installed): move the engine code into
  devbench, and any per-runtime layout or ID into FO4-CommonLib, and have the mod call devbench or the library.

The contract, engine path and checks below still hold for whichever side implements it.

## Why

"What is that object, where is it, which mesh?" for one reference, and "what is near the player?" for many. The
Python tests find power armor through `player findPowerArmor`, a one-purpose search; `refs` is the general form,
and gives a test the form IDs it then passes to `console`, `nodes` or `player`.

## Contract (Skyrim's, keep it)

Each ref: `{ formId, formType, name, editorId, base, position, rotation, cell, model, bounds }`; an actor adds
`actor { level, health, healthMax, alive, loaded3D, hostileToPlayer, playerTeammate, ... }` (only the fields
Fallout has; Fallout has no stamina/magicka, it has action points). Args: `formId` (one form), `selected` (the
console's selected reference), or neither to enumerate loaded refs with `formType`, `model` (mesh substring),
`radius` (from the player, 0 = all loaded), `limit` (default 100). Skyrim: `src/platform/skyrim/Tools.cpp`,
`kind == "refs"` (about line 2014), `IdentifyRef` / `IdentifyForm`.

## Fallout engine path

- **One ref** (`formId`, `selected`): no new library work. `RE::Console::GetPickRef()` for `selected` (already used
  by `ConsolePickRef()` in `Tools_Fallout4.cpp`); `TESForm::GetFormByID` / EditorID lookup for `formId`.
  Position `GetPosition()`, rotation `data.angle`, base `GetObjectReference()`, model via `TESModel` on the base,
  bounds from `TESBoundObject`'s `boundData`.
- **Enumerate**: FO4-CommonLib's `TES` maps nothing to walk (singleton and `ToggleCollision` only), and Skyrim's
  `ForEachReferenceInRange` has no Fallout wrapper. Options, decide in the ticket:
  1. Add `TES` grid access to FO4-CommonLib (`gridCells` / the loaded exterior grid and the interior cell, per
     runtime; the VR layout of `TES` must be read off the binary, see `fallout4vr-binary-re.md`), then walk each
     loaded cell's `references` (`TESObjectCELL::references`, `BSTArray<NiPointer<TESObjectREFR>>` at `+0x70`)
     under the cell's lock (`TESForms.h` documents a lock helper near the member).
  2. Smaller: the player's parent cell only (interior: all of it; exterior: the player's cell, not the 5x5 grid),
     with `coverage: "playerCell"` in the reply so a caller knows it is not the whole loaded area.
     Start with 2 if 1 needs RE; `player findPowerArmor` already walks the player's cell and is the model.
- Actor fields: `Actor::GetLevel()`, health through the actor value owner (`ActorValueOwner::GetActorValue` with
  the Health AV form, as `player status` reads, check), `IsDead()`, `Get3D()`.

## Fallout differences

- Rotation: Fallout stores radians in `data.angle`; Skyrim's result is radians too, keep it.
- Add `actor.actionPoints` (current / max); drop Skyrim's stamina/magicka keys rather than faking them.

## Done when

- `selected` after `prid` on a target identifies it; `formId` of the player works; enumerate with `formType=Actor`
  and `radius` lists nearby NPCs nearest first, on AE and VR. Cell lock taken.
- Schema, fallback, FALLOUT4.md updated, including the coverage limit if option 2.
