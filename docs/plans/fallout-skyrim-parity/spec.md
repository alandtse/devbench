# Fallout tools from Skyrim's set

Skyrim's devbench registers 23 tools and Fallout 14. This effort ports the Skyrim tools that pay off in Fallout mod
work (FRIK, True Scopes, Mods Config, the Python tests built on `devbench-client`), now that one DLL runs on flat
1.10.163, 1.10.984, 1.11.240 and VR 1.2.72.

Written 2026-12-05, after `game` (list / load / loadLast / save) landed on Fallout (`98c0c8b`).

## Scope

In order of value per effort:

| Ticket                                 | What                                                       | Size   | Status            |
| -------------------------------------- | ---------------------------------------------------------- | ------ | ----------------- |
| [01](issues/01-inspect-mods.md)        | `inspect kind='mods'`: the load order                      | small  | `ready-for-agent` |
| [02](issues/02-inspect-inventory.md)   | `inspect kind='inventory'`: the player's or a container's  | small  | `needs-info`      |
| [03](issues/03-inspect-quests.md)      | `inspect kind='quests'`: running and completed quests      | small  | `needs-info`      |
| [04](issues/04-inspect-effects.md)     | `inspect kind='effects'`: active magic effects on an actor | small  | `needs-info`      |
| [05](issues/05-inspect-refs.md)        | `inspect kind='refs'`: identify or enumerate references    | medium | `needs-info`      |
| [06](issues/06-game-always-active.md)  | `game getAlwaysActive / setAlwaysActive`                   | small  | `ready-for-agent` |
| [07](issues/07-game-time.md)           | `game advanceTime`, `getTimeScale`, `setTimeScale`         | medium | `needs-info`      |
| [08](issues/08-game-difficulty.md)     | `game getDifficulty / setDifficulty`                       | small  | `needs-info`      |
| [09](issues/09-game-delete.md)         | `game delete`: remove a save                               | small  | `needs-info`      |
| [10](issues/10-python-saves.md)        | Python client: save, load and lifecycle helpers            | small  | `ready-for-agent` |
| [11](issues/11-gfx.md)                 | `gfx`: read, set and call inside Scaleform menus           | medium | `needs-info`      |
| [12](issues/12-capture.md)             | `capture`: a screenshot of the frame the player sees       | medium | `needs-info`      |
| [13](issues/13-flat-keyboard-mouse.md) | `input` on flat: keyboard, mouse, cursor, gamepad, text    | large  | `ready-for-agent` |

### Overlap with the new cheats and tools mod

A new cheats and tools mod (in progress, 2026-12-05; it already registers its `cheatstoolsfo4` / `cheatstoolsfo4vr`
tool through devbench's C-ABI) covers much of this and more. Tickets 02, 03, 04, 05, 07 and 08 (inventory, quests,
effects, refs, time, difficulty) wait for it: when it is ready, take them from there, as its own registered tools or
`inspect` kinds through the C-ABI (`RegisterTool`, `RegisterToolExtension`), or by moving its engine code into
devbench or FO4-CommonLib where a general devbench tool is the better home. Decide per ticket against what the mod
exposes then; do not build a second implementation first. Tickets 01, 06, 09-13 are devbench's own (load order,
the window, saves, the Python client, UI, capture, input) and do not wait.

Out of scope, decided 2026-12-05:

- **`scenario`**: the Python client and its pytest plugin are the end-to-end test layer. `scenario`'s one advantage,
  steps timed to the frame with no HTTP round trip, is not worth a second test language; `input`'s timed sequences
  already cover frame-timed input.
- **`record` / `recordings`, `wait` / `sleep`, `map`, `actor` idles, `notice`, `mcp_bridge_setup`**: Skyrim
  workflows, or the console already covers them.
- **`forms`, `camera`**: useful on flat, little on VR. Revisit if a flat mod needs them.
- **Skyrim's renderer `inspect` kinds** (`draws`, `lights`, `llfshadows`, `shadercache`, `profiler`, ...): built for
  Skyrim's shader mods.

## Ground rules (from CLAUDE.md, restated where they bite here)

- **Same contract as Skyrim.** Each tool and kind keeps Skyrim's action names, argument names and result keys where
  the concept exists in Fallout (the comment at the top of `Tools_Fallout4.cpp` says why). Where Fallout differs,
  the key differs; never fake a Skyrim field. Read the Skyrim schema in `bridge/src/tools-fallback.json` and the
  Skyrim handler before writing the Fallout one.
- **No per-runtime offsets in devbench.** A field or address that differs between flat and VR goes into
  FO4-CommonLib as a runtime-switched accessor (`REL::RelocateMember`, `GetRuntimeData()`, a `RelocationID` with
  every runtime's ID, a VR-only `RE/Bethesda/VR*.h` type). The cross build lays `PlayerCharacter` out as VR and
  `ActorState` as flat, so a plain member read can be right on one game only. A library change must also compile
  in its VR-only and flat-only builds (scratch builds `clf4-vr`, `clf4-flat`; build the `CommonLibF4` target only,
  the tool targets there fail to link for an unrelated runtime-library mismatch).
- **A missing NG ID stops the game.** `REL::RelocationID(f4, ng)` with an NG ID of 0 fails hard on 1.10.984 and
  1.11.x when first resolved. Find the ID (address library `.bin` diff, see the `re-lookup` skill) before calling
  a function on flat, or gate the call.
- **Main thread.** Anything that reads forms, references or the UI runs inside `MainThread::RunAndWait`. Never
  marshal through F4SE's task queues (they run tasks on worker threads, flat and VR).
- **Validate before trusting an uncertain VR offset**: by vtable, readable text or RTTI, and fail with a
  diagnostic (`core/gfx/Validate.h`, the `menu` tool's MessageBoxData probe).
- **Bridge fallback.** A registration or description change needs
  `node bridge/scripts/sync-tools-fallback.mjs http://127.0.0.1:8930` (or 8931), then keep the committed tool order
  (the script writes the live order and unformatted JSON; rewrite in the old order and run `pre-commit`). A new core
  tool also goes in the script's `fallout4` `coreTools` list. Check with
  `node bridge/scripts/check-tools-fallback-sync.mjs HEAD`.
- **Docs record live checks.** `docs/FALLOUT4.md` says which runtime ran what, on which date, and what did not run.
- **Pure logic is unit-tested.** Parsing, filtering and formatting that need no engine go in a `src/core/*Logic.cpp`
  with a `TEST_CASE` in `tests/` (added by hand to `devbench-tests` in `xmake.lua` when the file is new).

## Testing in game

- **Flat** answers REST on port 8930 (no MCP server here); its config needs `alwaysActive: true`. The MO2 instances
  are `C:\Stuff\Fallout4\MO2 - OG|NG|TMR` (1.10.163, 1.10.984, 1.11.240); deploy the DLL and PDB to each
  instance's `mods\DevBench\F4SE\Plugins\`. **VR** is the `devbench-fo4vr` MCP server (port 8931), deployed to
  `C:\Stuff\Fallout4VR\MO2 - Mad God Overhaul\mods\DevBench\F4SE\Plugins\`.
- The user launches the games (several MO2 instances run at once, so `ModOrganizer.exe run` reaches the wrong
  one). Copying the DLL needs the game closed.
- One short devbench call per step, check the state, then decide. No multi-minute polling loops.
- A loaded game: `game loadLast`, then wait for the `lifecycle` event `postLoadGame` on `GET /api/events`.
- Run each ticket on AE 1.11.240 and VR at least; OG and NG when the change calls a function by ID (an NG ID is the
  usual break) or reads a runtime-switched layout.

## Known Fallout differences that touch several tickets

- **`inspect state`'s `playerLoaded` is true at the main menu** on Fallout (the player singleton exists before any
  load), unlike Skyrim. The Python client tells the main menu from a game by `MainMenu` in the open menus. Since
  `98c0c8b` the `lifecycle` events (`postLoadGame`, `newGame`) are the reliable signal.
- **`TES` in FO4-CommonLib maps almost nothing** (the singleton, `ToggleCollision`). Anything that walks the loaded
  grid (ticket 05) needs library work first.
- **Fallout has no Skyrim-style magic school data on most effects**; spells, enchantments and chems all apply
  `ActiveEffect`s, so `effects` (ticket 04) is how a test sees a chem, a perk effect or a mod's buff.
