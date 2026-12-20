# 03: `inspect kind='quests'`, running and completed quests

Status: needs-info
Blocked by: the new cheats and tools mod (see spec.md, "Overlap with the new cheats and tools mod")
Type: task

## When the cheats and tools mod is ready

This ticket waits for the new cheats and tools mod (spec.md, "Overlap with the new cheats and tools mod"). First read
what it exposes for reading quest stages and objectives (it likely sets stages and completes objectives already): its registered tool (`cheatstoolsfo4` / `cheatstoolsfo4vr` in `GET /api/tools`, or
`inspect kind='registrants'`) and its source. Then pick one, and record the choice here:

- **It already answers this** through its tool: use it as is, and drop or shrink this ticket to what it lacks (the
  Skyrim-shaped keys below, a missing runtime).
- **It has the engine code but no read-only answer**: add one there, as its own tool action or an `inspect` kind
  registered through the C-ABI (`RegisterToolExtension`), so devbench keeps no second copy.
- **A general devbench tool is the better home** (useful without the mod installed): move the engine code into
  devbench, and any per-runtime layout or ID into FO4-CommonLib, and have the mod call devbench or the library.

The contract, engine path and checks below still hold for whichever side implements it.

## Why

Quest-driven mods and tests that start from a save need to know where the save stands ("is MQ102 past stage
10?") without reading the Pip-Boy.

## Contract (Skyrim's, keep it)

`{ count, quests: [{ formId, name, stage, type, active, completed, objectives: [{ index, text, state }] }] }`,
`limit`. Skyrim walks `GetFormArray<TESQuest>()`, skips type `kNone`, and lists displayed objectives with their
state (`displayed`, `completed`, `failed`). Skyrim: `src/platform/skyrim/Tools.cpp`, `kind == "quests"` (about
line 1748).

## Fallout engine path

- `TESDataHandler::GetFormArray<TESQuest>()`; `TESQuest` is in `RE/Bethesda/BGSStoryManagerTreeForm.h`
  (`data` is `QUEST_DATA` at `+0xF0` with `flags` and the quest type; `stages`, `objectives` at `+0x118` as
  `BSTArray<BGSQuestObjective*>`).
- Running, completed and the current stage: check what FO4-CommonLib maps (`IsRunning`, `IsCompleted`,
  `GetCurrentStageID`, or the `flags` bits and `currentStage`). If only flags are mapped, decode them from
  QUEST_DATA's flag enum and say so in a comment.
- Objectives: `BGSQuestObjective` has its index, display text (`BGSLocalizedString`) and state. Fallout also keeps
  the player's live instanced objectives in `PlayerCharacter::objectives` (`BGSInstancedQuestObjective`, `+0x7D8`
  in the VR layout the cross build uses): that list is what the Pip-Boy shows, and it is the better source for
  "displayed". `PlayerCharacter` is laid out as VR in the cross build; on flat the member is elsewhere, so read it
  through a runtime-switched accessor (add one to FO4-CommonLib if missing), never the member.
- Text: Fallout objective text can hold alias tokens (`<Alias=...>`); return it as stored and add `textRaw: true`
  rather than resolving aliases.

## Fallout differences

- Fallout has many hidden "quests" used as scripts (no name, type 0). Skyrim's filter (skip type `kNone`) keeps
  this sane; keep it, and add a `filter` (name / EditorID substring) because the list is still long.
- Radiant (Minutemen, Railroad) quests repeat: keep them, they are real state.

## Done when

- On a TMR or VR save mid-main-quest, the running main quest and its current objective show, matching the Pip-Boy.
- Schema, fallback, FALLOUT4.md updated.
