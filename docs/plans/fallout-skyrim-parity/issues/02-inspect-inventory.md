# 02: `inspect kind='inventory'`, the player's or a container's items

Status: needs-info
Blocked by: the new cheats and tools mod (see spec.md, "Overlap with the new cheats and tools mod")
Type: task

## When the cheats and tools mod is ready

This ticket waits for the new cheats and tools mod (spec.md, "Overlap with the new cheats and tools mod"). First read
what it exposes for listing an actor's or a container's items (it likely adds and removes items already): its registered tool (`cheatstoolsfo4` / `cheatstoolsfo4vr` in `GET /api/tools`, or
`inspect kind='registrants'`) and its source. Then pick one, and record the choice here:

- **It already answers this** through its tool: use it as is, and drop or shrink this ticket to what it lacks (the
  Skyrim-shaped keys below, a missing runtime).
- **It has the engine code but no read-only answer**: add one there, as its own tool action or an `inspect` kind
  registered through the C-ABI (`RegisterToolExtension`), so devbench keeps no second copy.
- **A general devbench tool is the better home** (useful without the mod installed): move the engine code into
  devbench, and any per-runtime layout or ID into FO4-CommonLib, and have the mod call devbench or the library.

The contract, engine path and checks below still hold for whichever side implements it.

## Why

Tests now count items through `player.getitemcount` one form at a time (`devbench.games.fallout4.item_count`)
and cannot see a container at all. One call that lists what the player or a container holds, with what is
equipped, serves FRIK (holstered weapons), True Scopes (scoped weapons and their mods) and any loot test.

## Contract (Skyrim's, keep it)

`{ owner, count, items: [{ formId, name, formType, count, value, weight, equipped }] }`. Args: `formId` (a
container reference, default the player; hex or EditorID as `LookupFormArg` accepts), `formType` (keep only
entries of that type, e.g. `Weapon`), `limit` (default 100). Skyrim: `src/platform/skyrim/Tools.cpp`,
`kind == "inventory"` (about line 1692).

## Fallout engine path

- `TESObjectREFR::inventoryList` (`BGSInventoryList*`, `+0xF8`, asserted in `TESObjectREFRs.h`).
  `BGSInventoryList::data` is a `BSTArray<BGSInventoryItem>`; each item has `object` (`TESBoundObject*`) and a
  chain of `Stack`s (`stackData`, `nextStack`), each with `count` and `IsEquipped()`.
- `ForEachStack` **does not lock**: take `inventoryList->rwLock` for reading around the walk (check the lock type's
  API in FO4-CommonLib, `BSReadLockGuard` or similar).
- A container that was never opened may have no `inventoryList` yet (the engine builds it from `TESContainer` on
  first access). Report the base container's items then, or answer with `built: false`; do not call
  `BuildFromContainer` (it changes game state).
- Value and weight: `TESValueForm` / `TESWeightForm` on the object (check which accessors exist); weapons and armor
  with object mods (OMODs) carry an instance's own value in the stack's extra data; report the base value and say
  so in the description, or read the instance value if FO4-CommonLib maps it.

## Fallout differences

- Fallout aggregates per stack, not per entry: two stacks of the same weapon with different mods are two stacks.
  Report one item per object with `count` summed and `equipped` true when any stack is equipped, and add
  `stacks` (the number of stacks) so a modded duplicate is visible. Keep Skyrim's keys.
- Check `TESObjectREFR`'s layout is the same on VR before trusting `+0xF8` there (the class is not runtime-switched
  in the library; the static_assert only proves the flat layout). Read it on VR and compare with the console's
  `player.showinventory`.

## Done when

- The player's inventory matches `player.showinventory` (counts, equipped) on AE and VR.
- A container (`formId` of a nearby one) lists, built or not.
- Python: `item_count` may switch to it later (ticket 10 decides); not required here.
- Schema, fallback, FALLOUT4.md updated.
