# 09: `game delete`, remove a save

Status: needs-info
Type: task

## Why

Tests that `save` (now possible, `98c0c8b`) leave saves behind: "devbench test" is in the TMR and VR profiles from
the first live check. A test should clean up after itself.

## Contract (Skyrim's, keep it)

`delete` (`name`, from `list`) removes the save through the engine's own delete and reports
`{ deleted, action, name }`; 404 for an unknown name, 409 when names differ only by case; it does not take `dir`
(the engine deletes from its own folder). Skyrim: `Tools.cpp` near line 709 and `src/platform/skyrim/SaveDelete.cpp`
(it finds the `BGSSaveLoadFileEntry` in `BGSSaveLoadManager::saveGameList` and calls the engine's delete on it,
with a timeout so a late main-thread task becomes a no-op).

## Open question (why needs-info)

Engine delete or file delete?

1. **Engine delete**, as Skyrim: removes the `.fos` and the F4SE co-save (`.f4se`) as the game's own Load menu does,
   keeps `saveGameList` consistent, and fires F4SE's `kDeleteGame` (published as the `lifecycle` event
   `deleteGame` since `98c0c8b`). Needs the function's ID on OG, NG, AE and its VR address; it is not in
   FO4-CommonLib (`BGSSaveLoad.h` maps the manager, `QueueSaveLoadTask` and members only). The entry list
   (`saveGameList`) is only built after the Load menu opened or a `kBuildSaveGameList` task ran.
2. **File delete** in-process: `std::filesystem::remove` of `<name>.fos` and `<name>.f4se` in the folder `list`
   uses (the MO2 virtual folder, so the profile's file goes). No IDs, works at the main menu. But the game's
   cached save list goes stale until rebuilt (queue `QUEUED_TASK::kBuildSaveGameList`, mapped), and
   `kDeleteGame` does not fire.

Recommendation: 2 first (small, no RE), refreshing the list with `kBuildSaveGameList`; switch to 1 if a stale list
or the missing event bites. Decide before starting.

## Done when

- `game save "devbench test"` then `game delete "devbench test"`: the file and co-save are gone from the profile
  (check with `files list` under `mygames`), `list` no longer shows it, and the Load menu does not either, on AE
  and VR.
- Schema, fallback, FALLOUT4.md updated; Python helper in ticket 10 can use it.
