# devbench

A standalone SKSE plugin that hosts a **general test bench for Skyrim mod development**:
an in-process server that exposes mod functionality to **AI agents (MCP)** and to **plain
HTTP clients (REST)** through one endpoint, on `127.0.0.1`.

It is transport-agnostic by design. A `ToolRegistry` is the single source of truth; the MCP
and REST adapters _reflect_ it, so a tool registered once is reachable over both protocols
automatically. Other SKSE mods register their own tools through a small C ABI, turning
devbench into a shared bench rather than a per-mod server.

## What devbench does for developers

devbench lets an **AI agent, a test script, or CI drive and measure a running Skyrim** — no
alt-tabbing, no hand-clicking. One local endpoint, MCP for agents and REST for scripts, and a
shared registry every mod can extend.

- **Automated testing.** Run console commands and read their output, inspect live
  engine/plugin state, answer menus, load saves — then chain them with the **`scenario`** tool:
  a timed step list that waits on _real_ events (`waitFor postLoadGame`) instead of guessed
  sleeps, can `repeat`, and returns a per-step transcript. Steps dispatch **any registered
  tool** (including ones your mod adds), so a scenario can flip your feature mid-run and assert
  the result.
- **Record / replay.** **`record`** captures a manual play-through — trajectory, point-of-view,
  cell transitions (doors/`coc`), and the console commands you typed — into a portable file you
  replay deterministically: by hand, on a hotkey, or unattended on load (`autoRun`). The entry
  point (the save you loaded) is captured too, so a replay re-establishes the scene first.
- **Performance / A-B testing.** A recorded play-through replays the **same path and conditions
  every run**, so an A/B shader/feature comparison measures the _change_, not your hands.
  devbench publishes **semantic `EventBus` events** — `record.started`/`record.stopped`,
  `scene.cellLoaded`, `menu`, `lifecycle`, `health.stalled`/`health.resumed` — so a profiler client can align a capture to those
  boundaries; pair it with a Tracy-instrumented build (via the `tracy` MCP) to attribute
  frametime/GPU cost to a specific moment, toggle a feature through its tool, replay the same
  recipe, and diff the numbers.
- **Why wire it into your mod.** Register your mod's operations as devbench tools over a tiny
  **MIT** C-ABI (`RegisterTool` / `EmitEvent`) and they instantly appear on **both** MCP and
  REST — so AI assistants (Claude, Cursor), test scripts, and CI can toggle your features, read
  your state, trigger your captures, and benchmark you, all through one shared bench. You write
  the handler; discovery, JSON-Schema docs, and both transports come for free. Because every mod
  registers into the **same** server, one agent session can orchestrate across your whole load
  order. [Open Shaders](https://github.com/alandtse/open-shaders) does this today.

## Design

```
            register (in-proc or cross-plugin C-ABI)
 mods ───────────────────────────────────────────────▶  ToolRegistry  ◀── EventBus
                                                              ▲                ▲
                                              ┌───────────────┴──────┐         │
                                         McpAdapter             RestAdapter ───┘
                                         (/mcp, JSON-RPC)       (/api/*, plain HTTP)
                                              └──────────┬───────────┘
                                                  one httplib server, one port
```

- **`ToolRegistry`** — name → `{descriptor, handler}`. Handlers are JSON-in / JSON-out and
  run on the listener thread; handlers that touch game/render state marshal to the main
  thread via `MainThread::RunAndWait`, which **returns the value synchronously** (the
  agentic-renderdoc model: an agent gets data back, not just an ack).
- **`EventBus`** — fan-out for notifications (e.g. shader recompiles): MCP notifications for
  agents, `GET /api/events?since=N` polling or SSE for HTTP clients.
- **Adapters** — generic; neither contains a tool name. The descriptor's JSON Schema doubles
  as the MCP `inputSchema` and the REST `GET /api/tools` documentation.

The tool surface is intentionally **thin and powerful** (an `eval`/`console` primitive plus a
small set of conveniences) rather than a tool per operation.

## Safety

Bound to `127.0.0.1` only. The bench has no auth and can execute arbitrary commands in the
game process — that is acceptable for a _local dev bench_ but it must never be bound to a
network-reachable address, and `eval`-class tools are gated behind an explicit enable.

## MCP client setup

Two ways to connect an MCP client, for two different needs:

- **Direct**, for a quick single-session debug: point your client at `http://127.0.0.1:8920/mcp`
  (or `8921`, or whatever `runtime.json` reports). Zero extra setup, but the connection dies the
  instant the game process exits — including every rebuild-and-relaunch during normal dev
  iteration — and needs a manual reconnect.
- **[devbench-bridge](bridge/README.md)**, for anything that needs to survive the game
  restarting: a small companion process your MCP client spawns over stdio, which proxies to
  devbench's REST API instead of connecting to `/mcp` directly. Ships inside the install
  (`Data/SKSE/Plugins/devbench/devbench-bridge.exe`) — call the `mcp_bridge_setup` tool (or read
  `GET /api/tools`'s `mcp_bridge` field, or `mcp-bridge.json` next to `runtime.json`) for the
  exact config snippet to paste into your client.

## Build

xmake, C++23, CommonLibSSE-NG (submodule). cpp-mcp is vendored as the `lib/cpp-mcp`
submodule and built in-tree as a static-lib target (`xmake/cpp-mcp.lua`, mirroring
Community Shaders' `cmake/cpp-mcp.cmake`): only its four server TUs are compiled, and a
build-tree header mirror applies two edits — pointing `mcp_message.h` at our
`nlohmann/json.hpp` (single ABI) and adding a public `http()` getter to `mcp_server.h` so
the REST facade can share the MCP port.

```
git submodule update --init --recursive
xmake
# auto-deploy: set SkyrimPluginTargets to ';'-separated game Data dirs before building
```

## Configuration

Headless config (no in-game menu yet) at `Data/SKSE/Plugins/devbench/config.json` — read
once at `kPostLoad` (before any consumer's `kDataLoaded`), then the server starts.
Missing → auto-created with defaults. Invalid → defaults (logged). All keys are optional.

```jsonc
{
  "enabled": true, // start the MCP/REST server at all (default true)
  "port": 8920, // localhost port for /mcp and /api. Default is per-runtime — SE/AE 8920, VR 8921 — so a fixed MCP client URL is stable; set explicitly to override. Iterates only if the chosen port is busy (rare; logged), bound port in runtime.json.
  "logLevel": "info", // trace|debug|info|warn|error (default "info")

  // In-game hotkeys (DXScanCode integers; 0 = disabled). Ignored while the console is open.
  "recordHotkey": 0, // toggle record start/stop
  "recordHotkeyShift": false, // require Shift held with recordHotkey
  "replayHotkey": 0, // replay a recording
  "replayHotkeyShift": false, // require Shift held with replayHotkey
  "replayPath": "", // recording to replay; empty = most recent
  "replayRestoreScene": true, // hotkey replay re-establishes the recorded scene
  "recordIntervalMs": 10, // record: pose sample period in ms (10..1800000); per-call intervalMs overrides

  // Autorun: replay a recording once on the first load of the session (unattended benchmark).
  "autoRunPath": "", // recording to replay on first postLoadGame; empty = off
  "autoRunRestoreScene": true, // autorun loads the recording's entry save first

  // Settle delay (ms) after a restore-load before the replayed trajectory runs.
  // Hardware-dependent; not baked into the portable recording file.
  "loadSettleMs": 3000,

  // Scene coupling: how strictly a replay reproduces the recorded entry, by how long
  // before record-start the save/coc was brokered (stored per recipe as entryPoint.ageMs).
  //   age <= couplingAnchorMs : "anchored" — restore the entry + re-apply recorded time/weather
  //   age <= couplingCellMs   : "cell"     — restore the entry
  //   else                    : "worldspace" — skip the restore; only assert the worldspace
  // A recipe may override the tier/thresholds in its meta.coupling block.
  "couplingAnchorMs": 10000,
  "couplingCellMs": 60000,

  // A raw coc/cow can stream between scenes without the loading-screen teardown some mods
  // need to free resources (→ CTD). When true, a coc/cow restore first bounces through
  // cleanTransitionCell to force a clean loading screen. Save-loads already tear down.
  "cleanTransition": true,
  "cleanTransitionCell": "QASmoke",

  // If the engine frame counter hasn't advanced for this long (ms), publish a
  // "health.stalled" EventBus event (and "health.resumed" once it recovers) — catches a
  // frozen main thread, which a menu/lifecycle event can never report on its own (those are
  // published BY the main thread). 0 disables the watchdog.
  "stallWatchdogMs": 5000,

  // A tool request with a top-level key the tool's inputSchema doesn't declare (e.g. `params`
  // for `args`) gets a `warnings` entry in the reply naming the accepted keys (object replies
  // only; the server log always records it). When true the request fails with 400 instead. Off by default: a tool with an incomplete schema would break.
  "strictToolArgs": false,

  // Force the engine's [General] bAlwaysActive on at startup so the game keeps running, and tools keep
  // working, while its window is in the background. Off by default. `game setAlwaysActive` does the same live.
  "alwaysActive": false,

  // Stop the engine's idle auto-vanity camera. The fAutoVanityModeDelay INI setting only seeds the idle timer and
  // the engine re-enables the feature itself, so devbench pins it off on every camera update. On by default;
  // `camera setPov=vanity` still works.
  "disableVanityCamera": true,

  // Menus hidden the moment they open, so an unattended script is not stuck behind a hint, e.g.
  // ["Tutorial Menu"]. A message box is never hidden this way (it needs an answered button). Empty = none.
  "autoDismissMenus": [],
}
```

`enabled: false` skips starting the server entirely. Bind address is fixed to `127.0.0.1`.
The port is **deterministic per runtime** — **SE/AE `8920`, VR `8921`** — so a fixed MCP client URL
never moves; set `port` explicitly to override. If the chosen port is already taken (e.g. a second
instance of the same runtime), devbench iterates to the next free port (logged) and writes the bound
port to `Data/SKSE/Plugins/devbench/runtime.json` (`{ "port": N }`) for discovery. Under a VFS mod
manager (MO2, …) that path is virtual and unreachable from outside the manager's own hook, so the
same file is also mirrored to `%LOCALAPPDATA%\devbench\<se|vr>\runtime.json`, which isn't
virtualized — devbench-bridge checks both and uses whichever is freshest.

## Connect an MCP client

devbench serves **streamable-HTTP MCP at `POST http://127.0.0.1:<port>/mcp`** — most clients connect
natively, no extra process:

```sh
# Claude Code — register both games; the one that's running has live tools, the other shows disconnected
claude mcp add --transport http devbench-se http://127.0.0.1:8920/mcp   # SE/AE
claude mcp add --transport http devbench-vr http://127.0.0.1:8921/mcp   # VR
```

For a **stdio-only** client, bridge with the off-the-shelf `mcp-remote` (no devbench-specific binary):
`{ "command": "npx", "args": ["-y", "mcp-remote", "http://127.0.0.1:8920/mcp", "--allow-http"] }`. Plain
HTTP scripts/CI use REST (`/api/tool/<name>`) and need no client config. devbench advertises
`tools.listChanged` and emits `notifications/tools/list_changed`, so tools that register after connect
(a mod loading, or the game finishing load) surface without reconnecting.

`GET /api/health` is the one endpoint answered off the main thread (no `RunAndWait`) — a fast,
always-returning liveness + identity probe: `{ ok, lastLifecycle, frame, lastTaskFrame,
pendingTasks, pid, port, exe, vr }`. Because it never waits on the main thread, it keeps
answering while a normal tool call would `504` on a legitimately busy main thread (e.g. a long
synchronous shader compile after a deploy). Read it as: `frame` advancing = busy but alive;
`frame` frozen = hung **or** paused/console-open/loading (a frozen frame alone is not proof of a
hang); `pendingTasks > 0` while `lastTaskFrame` stops advancing = the main-thread task queue is
starved. `pid`/`port`/`exe`/`vr` identify which instance answered, so a client pinned to one port
spots a multi-instance misattach in one call (`frame < 0` = counter unresolved / not in-game).
MCP clients (which speak `tools/call`, not REST GET) get the same off-thread signal via
`inspect kind=health` — no new tool, just another `inspect` kind.

## Built-in tools

All tools are reachable over both MCP (`tools/call`) and REST (`POST /api/tool/<name>`).

| Tool       | What it does                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         |
| ---------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `ping`     | Self-test. Returns `{ "ok": true }`.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 |
| `console`  | Run a Skyrim console command. `action='exec'` queues `command` on the main thread. With `capture=true`, fences it between marker commands and returns the command's output as `lines:[…]`; `action='read'` returns the same output again as `{ markersFound, lines:[…] }`. Useful for `getav`, `getpos`, `help`, etc.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                |
| `inspect`  | Read live game/plugin state. Runs on the main thread and returns synchronously. `kind='state'` → `{ plugin, version, vr, playerLoaded, frame, pid, port, exe, windowFocused, alwaysActive, warning? }` (`alwaysActive` is null when the engine setting is unavailable; `warning` appears when the window is in the background with `bAlwaysActive` off). `'health'` → off-thread liveness+identity `{ frame, lastTaskFrame, pendingTasks, pid, port, exe, vr }` — the only kind answered without the main thread, so it keeps replying while a busy main thread would 504 (see `GET /api/health` above). `'vm'` → Papyrus VM health `{ loadedTypes, attachedScripts, arrays, runningStacks, frozenStacks, overstressed }`. `'scene'` → player context `{ cell, worldspace, location, position, gameHour, daysPassed, weather }`. `'mods'` → active load order `{ count, lightCount, total, plugins:[{index, name}], lightPlugins:[…] }` (full and light plugins are separate index spaces; the env fingerprint a repro/CI run pins against). `'player'` → player snapshot `{ name, level, sex, gold, race, actorValues:{health,magicka,stamina,carryWeight each {current,max}}, equipped:{right,left,ammo}, hands }` — `hands` is one main-thread snapshot per hand: `equipped`, its caster's `state`, the engine's attach sequence (`castingArt` while an art is still to attach, `castingArtPending`, `pendingArtMatchesEquipped`, `castingArtLoading`, `castingArtAttached`, `attachedArtNode`) and casting `light`, plus `weaponDrawn` (broad), `weaponState`, `weaponSettledDrawn`, `castingArtReady` (the attached flag only) and `handsReady` (the sequence finished on every spell hand; not proof a rendered frame shows the art). `'nodes'` → the scene-graph nodes under a reference's 3D (default the player; `formId`) in graph order as `{ ref, returned, truncated, coverage, nodes:[{ name, type, culled, depth, parent }] }` (`filter` is a case-insensitive name substring, `limit` default 100), for finding the `name` that `actor` `setNode` takes. `'budget'` → how much a scene holds, in the engine's `[BudgetCaps]` categories, counted the way its unused built-in profiler (`AccumulateSceneStats`) counts them but by devbench's own walk: `counts:{ particles, emitters, geometry, triangles, geometryMemory, lights, decals, havokTriCost }` over every node, culled or hidden (`havokTriCost` calls the engine's read-only collision-shape estimate on each non-marker reference's root collision, as the engine does). `scope='ref'` (default) reads one reference's 3D (default the player; `formId` / `selected`); `scope='cell'` sums every loaded reference in the player's cell and lists the costliest under `refs` (`sort` names a slot, default `triangles`; `limit` default 20). `engine:true` (scope ref) also runs the engine's own profiler on the same 3D and adds `engine:{ matches, slots:{ <slot>:{ own, engine, match } } }`; that dead code clears a game-world field after every node and leaks a little memory per new animated object, so use it for one-off checks. `'lights'` → every NiLight under a reference's 3D (default the player, third and first person; or `formId` / `selected`) with `inScene` from the ShadowSceneNode's active/shadow lists, or `scope='scene'` for every light the renderer is using, nearest first with a stable tie-break, each with its `owner` and `distance` (null without a player position); every read runs on one node / parent-step / output budget reported under `coverage` and `truncated`, and an unknown `scope` is refused (400). `'inventory'` → items held by the player (or a container `formId`) `{ owner, count, items:[{formId, name, formType, count, value, weight, equipped}] }` (filters: `formType`, `limit`). `'quests'` → journal (running/completed) `{ count, quests:[{formId, name, stage, type, active, completed, objectives:[{index, text, state}]}] }` (`limit`). `'effects'` → active magic effects on the player (or an actor `formId`) `{ target, count, activeEffects:[{spell, effect, magnitude, duration, elapsed}] }`. `'refs'` → identify reference(s) sharing one shape `{ formId, formType, name, editorId, base, position }`: pass `formId` for one form, `selected=true` for the console/crosshair ref (set via `prid`), or neither to enumerate loaded refs in the grid (filters: `formType`, `radius`, `limit`). A consumer mod can add a custom `kind` via the C-ABI `RegisterToolExtension` (e.g. load-timing data); `kind='extensions'` lists the registered kinds + descriptors and `kind=<registered>` dispatches to it. |
| `input`    | Versioned synthetic input. Call `action='capabilities'` first. Contract v2 retains the owned, bounded `keyboard` actions (the key catalog also holds `mouseLeft`, `mouseRight` and `mouseMiddle`, codes 256-258, held and released like keys and injected as mouse button events; each key lists its `codeDomain`, `engineDevice` and `engineId`. A held `mouseLeft` is the left mouse button, which the default bindings map to attack; it does not attack when remapped or while a menu takes the input) and adds `vrTrackedSet`: one prevalidated asynchronous sequence in which every frame atomically defines the HMD plus both controllers' OpenVR pose and full packet/button/touch/axis state. Read-only `action='observe'` returns that same complete canonical frame from the physical OpenVR runtime, allowing a caller to preserve current poses while compiling a bounded action. VR replay hooks the compositor/system interfaces Skyrim reads and passes the real runtime through unchanged while inactive. Individual VR devices or buttons cannot be injected separately, preventing pose and control state from drifting onto different clocks. A VR sequence start returns an opaque `controlToken` required for external stop/release; cross-owner cleanup and lifecycle survival are internal-only. Failed controller restoration remains explicit and retryable. Keyboard expiry retries until release succeeds or its generation becomes obsolete. Ad-hoc input stops on load/new-game; recording replay may survive only the lifecycle events it is reproducing and is released by replay cleanup. `device='vrTrackedSet'` also has `action='reach'`: it places one or both VR hands next to nodes of the player (`hands:{left?,right?:{node,front?,offset?}}`) and can aim the head (`head:{lookAt:'hands' \| <node>,back?,up?,pos?,eyeHeight?}`), calibrating the tracking-to-world mapping and correcting on the nodes' new positions (the body follows the arms) until each hand is within `toleranceUnits`, then holding `holdMs`. It returns `{ queued, runId }`; `reachStatus` (`runId`) reports `phase`, `iteration` and per-hand error, and `reachStop` ends it. One reach at a time; it replaces the HMD and controllers while it runs. Fingers are not driven.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                    |
| `game`     | Save/load and list saves. `action='list'` enumerates the saves directory. `'loadLast'` loads the most recent save (a settled real-game state — avoids `coc`'s heavy new-game init). `'load'`/`'save'` take a `'name'`. `'delete'` (param `'name'`) removes that save through the engine's own Delete (SE/AE; 501 on VR; irreversible) and answers `{ deleted: true }`, or 404 if no such save and 409 if the engine's save list has no entry for it. `'save'`/`'load'` are fire-and-forget (watch `lifecycle` events for completion); the time-scale, difficulty and always-active actions answer directly with the applied state. `'setTimeScale'` (params `'scale'` 0.1..3.0, optional `'holdMs'` default 60000, `'freeze'`/`'allowHigh'`/`'allowTimeScale'`) changes the game's own speed for a bounded lease and then restores the previous scale — that is what makes a replay or scenario finish sooner in wall time; each request gets a `generation` and one terminal snapshot `{ generation, state, requested, effective, reached, applied, admissionMs, waitedMs, … }` — `state` is `accepted`, `written` (the engine has the value and is ramping), `reached`, `expired` or `displaced`; it waits up to `'waitMs'` (default 2000) after admission, and a request still ramping is an answer, not an error, unless `'requireReached':true` (504, the old behaviour); `'getTimeScale'` reports `{ requested, effective, owner, leased, leaseRemainingMs }` without changing anything and is never refused; `'setTimeScale'` is refused (409) while a recording or capture is in flight unless `'allowTimeScale':true`. `'getDifficulty'` returns `{ level, name }` (0 Novice .. 5 Legendary); `'setDifficulty'` (param `'level'`: 0-5 or the name, any case) sets it on the loaded player and returns the same read back. `'getAlwaysActive'` / `'setAlwaysActive'` (param `'enabled'`: boolean) read or set the engine's `[General] bAlwaysActive` live, so the game keeps running while its window is in the background (the INI file is not changed); both return `{ alwaysActive, windowFocused }`, and `inspect kind=state` reports the same two fields plus a `warning` when the window is unfocused with it off.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     |
| `menu`     | Inspect, open, answer, or dismiss menus. `'list'` → `{ openMenus, messageBoxOpen }`. `'describe'` → active `MessageBoxMenu` body + buttons. `'accept'` → answer a `MessageBoxMenu` by button index (runs its callback; this is how you clear a Yes/No modal). `'open'` → show a menu by name via the UI queue (`kShow`); opens hub menus from a plain name (`TweenMenu`, `Journal Menu`, `MagicMenu`, …); context menus needing a target ref (`ContainerMenu`/`BarterMenu`/`BookMenu`) won't open this way. `'close'` → hide a menu by name via the UI queue (`kHide`). `'invoke'` → dispatch to a consumer-registered menu handler by `name` (a mod exposes its menu's interaction via the C-ABI `RegisterMenuHandler` instead of adding its own tool, keeping the surface to this one tool); `'list'` returns those names under `registered`, and `'describe'` with a `name` returns that handler's descriptor.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                    |
| `gfx`      | Read, set or call anything in an open Scaleform (Flash) menu by a dotted path from `_root` or `_global`; numbers index arrays. `op='get'` reads a value (`depth` default 2, maximum 8; `limit` caps array items, default 500; results stop at 20,000 values; `truncated` reports a cut by that cap, `limit` or `depth`; methods read as `{}`). `'set'` writes `value`. `'call'` invokes a function with `args`, objects allowed, for handlers that take an event. `'batch'` runs up to 64 steps from `ops` in one UI task and stops at the first failure with `ok:false` and `failedIndex`. `set` and `call` act on the live menu with no safety net: a native function given a wrong argument type can crash the game. Errors: 404 menu or member missing, 400 bad arguments or a path through a non-object.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        |
| `map`      | The player's custom map marker (the waypoint on the map and compass) and Location world markers. `action='get'` reads the waypoint `{ set, x, y, z, worldspace }`. `'setWaypoint'` places it, as a map click does, at a Location's world marker (`location`: EditorID or FormID) or at `x`, `y` and optional `z` in a `worldspace` (default: the player's current one), and returns the final `waypoint` and the `previous` one. `'clearWaypoint'` removes it. `'locate'` only reads a Location's world marker position, worldspace and `radius`. A Location whose world marker is not loaded answers 404. Errors: 400 bad arguments or a form that is not a Location or WorldSpace, 404 form or marker not found, 409 player not ready or in an interior with no `worldspace` given.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                |
| `papyrus`  | Inspect the live Papyrus surface and invoke functions, returning the value. `'list'` → loaded script class names `{ total, returned, truncated, scripts }` (optional `filter`, `limit`). `'describe'` `{ script }` → that class's `{ globalFunctions, memberFunctions, properties }`, each function with params + return type. `'call'` `{ script, function, args?, self?, timeoutMs? }` runs a function via the VM and returns `{ called, returned, returnedType }` — unlike console `cgf`, the return value comes back (e.g. `Utility.GetCurrentGameTime` → a Float). Pass `self` for a **member** call: `{ "form": "0x14 \| editorId" }` targets any form, or `"selected"` uses the console/crosshair ref (set via `prid`); without `self`, only globals/native are callable. Args and returns support bool/number/string, `{ "form": … }` (a form return resolves to `{ formId, formType, editorId, name }`), and arrays of scalars. Omitted trailing **optional** params are filled — the VM doesn't fill them, because Papyrus defaults are compiled into each call site. A table of known non-neutral defaults, copied from the vanilla and SKSE `.psc` signatures, supplies the real value (e.g. `PlaceAtMe`'s `aiCount=1`, `MoveTo`'s `abMatchRotation=true`) only when script, function, position, name and type all match. Any other omitted param refuses the call (400, nothing runs), because the VM cannot say whether it is optional or what its default is — pass it, or set `fillNeutral:true` to send its type's neutral value (`None`/`0`/`0.0`/`false`/`""`). The answer lists each fill under `filledArgs` (`source: table \| neutral`, a table value naming its signature under `from`) and adds a `warning` naming any neutral guess. A call that times out (504) says whether it was already dispatched, since a dispatched call may still run.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             |
| `scenario` | Run a timed sequence of steps server-side and return a per-step transcript. Steps: `tool` (dispatch any registered tool), `wait` (fixed ms), `waitFor` (block on a Skyrim event), `waitUntil` (poll live state). Optional: `repeat` (≤1000), `continueOnError`. See [Scripted tests](#scripted-tests) below. \| `action='status'` returns a step count plus the failed steps; pass `verbose:true` for every step or `from`/`limit` for a slice, and `action='list'` lists the retained runs.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         |
| `actor`    | Drive an NPC's idle animation on a loaded NPC (`formId`): `'listIdles'` (optional `filter` EditorID substring, `limit` default 200) returns the idles that NPC can use now `{ editorId, formId, animEvent, animFile, plugin, loopMin, loopMax, replayDelay }`; `'playIdle'` (`idle` EditorID or FormID, `loop`, `repeatMs` 250..60000 default 5000, `freezeAi`) plays it with the NPC held in place by the do-nothing package, and with `loop:true` replays it every `repeatMs` (the engine does not report when an idle ends, so set it to the clip's length) until `'stopIdle'`, an unload, a death or a load; `'stopIdle'` (optional `freezeAi`) ends any loop and returns the NPC to its default idle (`ResetRoot`); `'startLocomotion'` (`speed` 0..1000, default 300 = a run; `variables` name -> bool/integer/number held on the animation graph every update; `events` sent once at the start; `stopEvents` sent at the end; `sprint:true` is shorthand for the sprint variables and events with speed 600) runs the NPC's locomotion cycle in place by overriding the animation graph's Speed channel while the do-nothing package holds it still, and `'stopLocomotion'` ends it and returns every pinned variable to false/0; `'setNode'` (`name`, `culled`) sets properties on the `NiAVObject` of that name under the actor's 3D (`culled:true` hides it, `false` shows it) and returns `{ found, name, previous:{culled}, culled }`; it is not saved and resets when the 3D reloads, and `inspect` `kind=nodes` lists the names; `'status'` reports `{ looping, loopIdle, locomotion }`. Idles only animate while the NPC's AI runs, so a loop keeps it on; `freezeAi` turns it off again after a single play settles. Refuses a dead or unloaded NPC (409), and refuses the player except for `'startLocomotion'`, `'stopLocomotion'`, `'status'` and `'setNode'` (`formId` `0x14` runs in place in third person only and keeps its AI).                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              |
| `forms`    | Find loaded forms and read their metadata. `'find'` (`formType`: Armor \| ArmorAddon \| HeadPart \| Idle \| NPC \| Weapon \| Misc) lists them by FormID, filtered by `name` (name or EditorID substring), `model` (substring of any model path), `plugin`, `slot` (Armor/ArmorAddon biped slot 30..61) and `headPartType` (HeadPart); `limit` (default 50, max 500) and `offset` page `{ total, offset, returned, truncated, forms }`. Every form carries `{ formId, formType, plugin, localId, editorId, name }` — `plugin` and `localId` are what `Game.GetFormFromFile` takes, since the load-order index in `formId` differs between runtimes and saves. A HeadPart adds `{ headPartType, sex, playable, extraPart, model, extraParts, validRaces }`; an Armor adds `{ slotMask, slots, addons }`. `'describe'` (`formId`, any form) adds `pluginInfo`, the header of the plugin the form comes from `{ author, description, version, masters, ... }`; an Idle adds its event and loop data and `animation`, the clip its event plays with `durationSeconds` (the clip's length), found by reading the idle's behavior graph from the game archives and matching the clip by name (`match` says how well; the graph's transitions are not followed). `'plugins'` (`filter`, `limit`, `offset`) lists the loaded plugins with those headers and their load-order index. `'headParts'` (`formId` of an actor reference) returns the head parts on that actor's base record, with `sharedBase:true` when every clone of it shares the record. `'asset'` (`path`) reads a game file and reports its size and, for a Havok animation, its class, duration and track counts. Read-only.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                |
| `camera`   | Read or set the player camera. `'get'` → `{ pov, freeCam, camX/Y/Z, camPitch/camYaw }`. `'setPov'` → switch first/third/vanity. `'freecam'` `{ on }` → toggle the free camera. `'drive'` `{ x,y,z,pitch,yaw }` → set the free-cam transform (position exact; used for fixed/reproducible benchmark viewpoints). `'orbit'` `{ yawDeg, pitchDeg, zoom, right, up }` → hold the gameplay third-person camera round the player (180 = in front) without the free camera, so held input still reaches the player; `{ on: false }` stops it. It is refused while the free camera is on or during a load, ends (writing back what it overwrote) when the camera leaves third person or on `freecam`/`setPov`, and is dropped on load / new game; `'get'` reports `orbit { on, applied, requested, lastEnd }`. Not available on VR yet (501).                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                |
| `wait`     | Advance GAME time by waiting `{ hours }`, synchronously and without touching the Wait menu's UI — starts the wait and returns once the game has run it to the end, one tick per frame as with the menu open (no autosave); no polling needed. Returns `{ completed:true, hours }`, or `{ completed:false, reason }` on the same gate the menu itself enforces (combat, trespassing, midair, hostiles nearby, etc.). \| `{ ms }` instead pauses in real time (max 25000, so it finishes inside the bridge's request timeout; loop for longer), and `{ until, timeoutMs? }` (default 10000, max 25000) polls a live condition (`playerLoaded`, `noModal`, `noMenu`, `noBlockingMenu`, `weaponDrawn`, `handsReady`, `castingArtLeft`, `castingArtRight`) and returns when it holds or reports `reason:'timeout'`.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                       |
| `sleep`    | Advance time by sleeping `{ hours }` (the rest variant — drives the well-rested / lover's-comfort bonus). Same mechanics as `wait`.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                  |
| `capture`  | Take a screenshot through the registered capture provider (Open Shaders) and return its path plus correlation metadata (`checkpointId` names the file; default `shot_<epoch ms>_<n>`, so use the returned `checkpointId` or path; with several providers the one not keyed `<name>.native` is used); `kind='native'` is a low-fidelity vanilla fallback. `action='burst'` captures a frame-locked PNG sequence: `count` (1..240) frames, one every `everyNFrames` presented engine frames (default 1), as `<checkpointId>_0000.png` and so on, with optional `subrect` `{x,y,w,h}` (0..1 UV) and `excludeUi`; `scale` is refused. It returns `{ queued, runId, requestId, outputDir, manifestPath, timeScale }` at once, is not refused at a non-1 time scale, and one burst runs at a time. `action='status'` (`runId`) reports `running`, `done`, `failed` or `timeout` with `captured`, `written` and `dropped`, and inlines the provider's manifest (`frames:[{index, file, gameFrame, gameTimeMs, wallMs}]`, `dropped`) with the burst's `timeScale` added. A provider handles `action='burst'` and answers with a `capture.burst.ready` event keyed by `requestId`.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            |
| `record`   | Capture a manual play-through as a versioned activity trace and replayable scenario. `'start'` samples player pose + POV and OpenVR HMD/controller tracking every `intervalMs`, including exact controller packet/button/touch/axis state, and captures the normalized Skyrim input chain, menu/lifecycle changes, cell transitions, console commands, and a scene manifest on one monotonic clock. `allowNoPlayer=true` permits main-menu/new-game capture before a player exists; optional `correlationId` is retained by start, status, and the recording metadata. Capture stops at the replay contract's 60,000-frame or 30-minute limits and reports `limitReached`/`limitReason`; call `'stop'` to persist the bounded recording. `'stop'` writes compact `devbench-recording-3` JSON. `'start'` with `nodes` (up to 16 node names from `inspect` `kind=nodes`, and optional `nodesFormId`, default the player) also records those nodes' world transforms (translate, 3x3 rotation, scale) once per presented frame, each line stamped with `frame`, the engine's presented-frame counter (the value `inspect` `kind=state` and capture manifests report; -1 when unresolved), and `'stop'` writes them beside the recording as `recording_<stamp>.nodes.ndjson` and reports `nodeFrames`. `'replay'` can restore the scene, starts one atomic `vrTrackedSet` sequence, and interleaves keyboard transitions on the recording clock. Legacy recordings are upgraded from wand-indexed controller events; ambiguity and unsupported observational events are reported rather than hidden. Use `replayInputs=false` for pose-only replay. Runtime and scene-coupling gates remain enforced unless explicitly overridden.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                       |

Other mods add their own tools via the C ABI (see [Use devbench from your mod](#use-devbench-from-your-mod)).

### Blocking menus and notices

A tutorial, a survival hint or a message box stops input until it is dismissed, and an agent (or a headless
script) that does not notice it just sees every action fail. So while a blocking menu is open **every tool
reply carries `blockedBy`**: `[{ "name": "Tutorial Menu", "hint": "menu action=close name=\"Tutorial Menu\"" }]`.
A failed call also gets the same text appended to its error. `modal.blocked` and `modal.cleared` events fire
on the event stream. Always-open menus (`HUD Menu`, `Cursor Menu`, `Fader Menu`, `Mist Menu`, …) never count.

To skip a known hint without a round trip, list it in `autoDismissMenus` (config) or set it live with
`menu action=autoDismiss names=["Tutorial Menu"]` (`[]` clears; without `names` it returns the list).

The `notice` tool carries any other message the same way: `notice action=post key=… text=… severity=critical`
(`info | warning | critical`, optional `source`, `ttlMs`) shows up as a `notices` array, most severe first, on
every reply until `notice action=clear key=…` or it expires. Pass `noNotices=true` on a call to leave both
fields out.

## Record, replay, and autorun

The `record` tool captures a manual play-through as a replayable scenario file:

1. Load a save or `coc` to the scene you want to record. To capture a main-menu → new-game
   flow instead, start there and pass `allowNoPlayer=true`.
2. Call `record` with `action='start'` (or press the `recordHotkey`). devbench samples the
   player pose + point-of-view every `intervalMs` ms (default from `recordIntervalMs`, range 10..1800000),
   including HMD and left/right wand world transforms after the player loads. On VR it also
   samples raw OpenVR HMD/left/right tracking-space poses, velocities, validity, connection state,
   device index/class/role, and both controllers' complete packet/button/touch/five-axis state. The
   raw OpenVR stream is available at the main menu before Skyrim creates the player. A background
   sampling thread captures that stream, a one-time scene manifest, and the entry point (the save
   loaded or cell `coc`'d to — captured even for saves/loads you do through the menu).
3. Play through the scene — movement, point-of-view changes, every normalized keyboard/mouse/
   gamepad/VR-controller event, menu and lifecycle transitions, cell transitions
   (doors/`coc`/`cow`), and console commands are captured on the same clock. Then call `record`
   with `action='stop'` (or press the hotkey again). The trajectory is written to
   `Data/SKSE/Plugins/devbench/recordings/recording_<stamp>.json` and the path is returned.
   A fresh install ships a ready-to-replay default recording in that same dir —
   `GuardianStonesToWhiterun.json`, a Guardian Stones → Whiterun run that clears the survival
   menu and enables `tgm` before moving — so you can benchmark without recording one first.

   A recording keeps capturing while a `scenario` runs beside it or starts it, so a scenario's
   `input` steps land in it like top-level `input` calls. Only teleports pause pose and input
   capture: a scenario's `pose` rows and `player.setpos`/`player.setangle` console steps with the
   bare waits between and right after them, and a whole `record action='replay'`. Their setpos
   commands are recorded as the path instead.

   `meta.activityCapture` publishes the activity contract and replay matrix. The top-level
   `activityEvents` stream is capture-complete for the normalized Skyrim event types exposed by
   CommonLib. Activity contract v1.1 records exact controller state per tracking sample; input
   contract v2 replays keyboard transitions and one atomic OpenVR tracked set containing the HMD
   plus both controllers.
   Legacy captures are upgraded using wand indices and inserted transition frames; reports disclose
   any right-handed role fallback or unsupported event instead of pretending it was reproduced.
   Keyboard holds longer than 58 seconds are rejected before replay because the input contract's
   60-second safety lease must retain a release margin; use `replayInputs=false` for those captures.

4. Replay with `record action='replay' path='<file>'`. The atomic HMD/controller stream and recorded
   keyboard transitions use the recording clock by default; pass `replayInputs=false` for pose-only
   behavior. With `restoreScene=true` (default for
   hotkey replay), devbench first re-establishes the entry point (loads the save / `coc`s the
   cell) and waits for the player before running the trajectory. How tightly it reproduces the
   entry depends on the **coupling tier** (anchored / cell / worldspace), chosen from how long
   before recording the entry was set up — see `couplingAnchorMs`/`couplingCellMs`. Before the
   trajectory runs, devbench **asserts** you're in the recorded worldspace/cell and aborts on a
   mismatch (e.g. `coc` ambiguity landing you in the wrong worldspace), so a replay can't quietly
   benchmark the wrong scene. A `coc`/`cow` restore bounces through a neutral cell first
   (`cleanTransition`) to force a loading-screen teardown that some mods need to avoid a CTD.

5. **Format + runtime.** New recordings are `devbench-recording-3`: v2's compact pose steps plus
   one compact activity event per line. A trajectory sample remains
   `{ "pose": [x, y, z, yawDeg, pitchDeg], "wait": ms }` (it expands to
   the same `player.setpos`/`setangle` commands), so a recording is ~7× smaller than the old
   all-console form and stays hand-editable and git-diffable one sample at a time. Each recording
   carries `meta.runtime.compat` — `["se","ae"]` for a flat teleport path, `["vr"]` for a VR
   recording — and replay **gates** on it: a flat path gives non-comparable frames on VR (the HMD
   drives pitch and culling) and vice-versa, so replay aborts on a runtime the recording wasn't
   made for unless you pass `force`. See `default_recordings/` (with its `index.json` + `README`)
   for the curated, `validated` library and the `<StartZone>To<EndZone>` naming convention.

6. **Faster replays.** Pass `timeScale` (0.1..3.0, up to 10.0 with `allowHigh: true`) to `record`
   `action='replay'` to run the recorded trajectory that many times faster in wall time, which is
   the point of the feature: a long benchmark finishes sooner without changing what it measures.
   The setup/restore phase (the entry-point coc/cow and its settle wait) always runs at normal
   speed — a load screen isn't sped up by this, and its settle physics stay predictable — only the
   trajectory itself is scaled. Playback is paced in **game** time — the engine's effective
   multiplier integrated once per frame — so the trajectory keeps its shape and a scale change
   mid-run is absorbed rather than fought. The previous scale is restored when the run ends,
   throws, or is torn down, and the game's speed is never left altered by a run that was abandoned.
   A frame captured at a scale other than 1 is not comparable to a golden, so a run that did not
   play out entirely at 1× sets `goldensEligible: false` and lists `timeScaleChanges[]`
   (`{ gameMs, effective }` per change) — reported, never aborted. Recording is the other
   direction: `record start` is refused (409) while the game is running at a scale other than 1,
   since the capture would be incomparable. Both `record start` and `replay` take
   `allowTimeScale: true` to override that refusal.

A recipe can pin or tune its own coupling in the recording file's `meta.coupling` block,
overriding the global config thresholds:

```jsonc
"meta": { "coupling": { "tier": "anchored" } }                 // force a tier, or
"meta": { "coupling": { "anchorMs": 5000, "cellMs": 30000 } }  // tune the age thresholds
```

**In-game hotkeys** (configured in `config.json`, opt-in, both default to disabled):

- `recordHotkey` — DXScanCode integer; toggles record start/stop. Ignored while the console is
  open. Optionally require Shift with `recordHotkeyShift: true`.
- `replayHotkey` — replays the recording at `replayPath` (or the most recent recording if
  empty). Optionally require Shift with `replayHotkeyShift: true`. `replayRestoreScene`
  controls whether the scene is re-established first.

**Autorun** (`autoRunPath`) replays a recording once on the first `postLoadGame` of the session
with no client connected and no keypress — a fully unattended benchmark. Set
`autoRunRestoreScene: true` (default) to have devbench load the recorded entry save first.

HUD notifications confirm hotkey actions (record started, record stopped, replay started).

## Scripted tests

On either runtime, use `camera {"action":"freecam","on":true}` before `camera drive`,
then `camera {"action":"freecam","on":false}` to restore the previous camera.
Requests complete on the main thread (`queued:false`); allow a rendered frame
after driving before capturing. This path uses the native camera update pipeline
and does not change freeze time; rendered stereo still needs in-game qualification.
Unpatched engine console `tfc`/`ToggleFlyCam` activation still crashes in VR (the
flat runtime's own toggle works correctly there, and DevBench uses it directly).
Use DevBench for the whole enable/drive/disable sequence; externally activated
free cameras are rejected. See [free-camera behavior and validation](docs/free-camera.md).

The **`scenario`** tool runs a timed step list server-side and returns a per-step transcript —
one call replaces hand-chained requests with frame-accurate timing. Each step is a `tool`
dispatch (any registered tool), a fixed `wait`, an event-driven **`waitFor`**, or a state-poll
`waitUntil`. **Prefer `waitFor`** — it keys off the _actual_ Skyrim event (a load is done when
`lifecycle:postLoadGame` fires) rather than a guessed sleep. This is a validated battery — load,
wait for the load event, settle, rotate in place, then enable and restore the camera:

```jsonc
POST /api/tool/scenario          // MCP: tools/call name=scenario — identical body
{
  "steps": [
    { "tool": "game",    "args": { "action": "load", "name": "Save215" } },
    { "waitFor": "postLoadGame", "timeoutMs": 60000 },   // EVENT, not a guessed sleep
    { "waitUntil": "playerLoaded" },                     // belt-and-suspenders state poll
    { "tool": "console", "args": { "command": "player.setangle z 0" } },
    { "wait": 3000 },                                    // pacing with no event → fixed wait
    { "tool": "console", "args": { "command": "player.setangle z 90" } },
    { "wait": 3000 },
    { "tool": "console", "args": { "command": "player.setangle z 180" } },
    { "wait": 3000 },
    { "tool": "console", "args": { "command": "player.setangle z 270" } },
    { "tool": "camera", "args": { "action": "freecam", "on": true } },
    { "tool": "camera", "args": { "action": "freecam", "on": false } }
  ]
}
// -> { "ok": true, "stepsRun": 12, "elapsedMs": 14213,
//      "results": [ { "index": 0, "kind": "tool", "ok": true, ... },
//                   { "index": 1, "kind": "waitFor", "satisfied": true, "elapsedMs": 4870 }, ... ] }
```

`waitFor` shorthands: lifecycle (`postLoadGame`/`saveGame`/`newGame`/`preLoadGame`/
`dataLoaded`/`deleteGame`), or `menuClosed`/`menuOpened` with a `name` (e.g. wait for
`LoadingMenu` to close, or dismiss a modal then wait for it gone); the general form is
`{ "topic": "...", "match": { ... } }`. Add `repeat` (≤1000) to loop the list and
`continueOnError` to keep going past a failed step.

`waitUntil` conditions: `playerLoaded`, `noModal`, `noMenu`, `noBlockingMenu`, and for the player's hands `weaponDrawn` (weapon state exactly drawn), `castingArtLeft`, `castingArtRight` (that hand's caster flags its art attached) and `handsReady` (drawn, and every hand holding a spell has finished attaching its art: nothing pending, no clone task, the attached flag set and an attached art node recorded). These read engine state; a spell readied by script shows its hand art only after the draw finishes and the art loads, so `handsReady` is a useful gate before a `capture`, not a guarantee of the next rendered frame.

**Steps dispatch any registered tool — including tools other mods add over the C ABI.** A
consumer mod such as [Open Shaders](https://github.com/alandtse/open-shaders) (a fork of
[Community Shaders](https://www.nexusmods.com/skyrimspecialedition/mods/180419)) can register
a `feature` tool so `{ "tool": "feature", "args": { "action": "toggle", "shortName": "..." } }`
becomes a valid scenario step — letting a test flip a feature mid-run.

## Use devbench from your mod

Register your own MCP/REST tools (and emit events) into the running host over a small C ABI.
The integration glue (`include/DevBenchAPI.h` + `DevBenchAPI.cpp`) is **MIT** — pick whichever
fits your project:

- **Copy the overlay port** (recommended) — drop `cmake/ports/devbench-api/` into your repo's
  vcpkg overlay and you're done; the portfile fetches the MIT API source (no source copied into
  your tree). This works out of the box — it's exactly what consumers do today:

  ```cmake
  find_package(devbench-api CONFIG REQUIRED)
  target_link_libraries(YourPlugin PRIVATE DevBench::API)
  ```

- **Copy the two API files directly** — `DevBenchAPI.h` + `DevBenchAPI.cpp` into your plugin
  and build them; no vcpkg involved. Simplest bootstrap, fully MIT.

After SKSE sends your plugin `kPostLoad`:

```cpp
#include <DevBenchAPI.h>
if (auto* dvb = DevBenchAPI::GetDevBenchInterface001()) {            // null if devbench absent
    dvb->RegisterTool("yourmod.do", R"({"description":"…","inputSchema":{…}})",
                      &YourHandler, yourCtx);                        // handler: C fn ptr + ctx
    dvb->EmitEvent("yourmod.ready", R"({"ok":true})");
}
```

Your tool then appears on both `/mcp` (`tools/list`/`tools/call`) and `/api/tool/<name>`.
Handlers run on the server thread — marshal to the main game thread (SKSE `TaskInterface`) for
anything touching game state. See `include/DevBenchAPI.h` and `cmake/ports/devbench-api/README.md`.

The same interface can drive the game's speed directly (the `game setTimeScale` control), so a mod
can make its own bench finish sooner without going through a tool call. `SetTimeScale` is
non-blocking and callable from any thread, including the main thread — it never waits on the game:

```cpp
if (dvb->GetBuildNumber() >= 12000) {                                // SetTimeScale: 1.20.0+
    dvb->SetTimeScale(3.0F, 600000, "yourmod.bench");                // 3x for 10 minutes, then restore
    const float running = dvb->GetTimeScale();                       // the multiplier live right now
}
```

It returns `false` for an out-of-range scale (0.1..3.0) or while a recording/capture would be made
incomparable, and the lease always restores the previous scale even if your plugin never calls back.

A registered tool or plugin can also send a message that rides on every tool reply, so an agent sees a
critical condition on its next call:

```cpp
if (dvb->GetBuildNumber() >= 13400) {                                // PostNotice: 1.34.0+
    dvb->PostNotice("yourmod.disk", "yourmod", "critical", "Output disk is full", 0);  // 0 = until cleared
    dvb->ClearNotice("yourmod.disk");
}
```

To add a sub-capability **under an existing base tool** — instead of a whole new tool — register an
extension keyed by a string (keeps the agent-facing surface small). Opted-in base tools: `menu` and
`inspect`. E.g. expose load-timing data as a custom `inspect` kind:

```cpp
if (dvb->GetBuildNumber() >= 10500)                                 // RegisterToolExtension: 1.5.0+
    dvb->RegisterToolExtension("inspect", "yourmod.loadtimes",
                               R"({"description":"per-plugin load timings"})", &YourHandler, ctx);
```

Driven as `inspect kind="yourmod.loadtimes"` (same handler contract — it receives the full base-tool
args). **Discoverable on the first call:** registering a kind rebuilds the `inspect` tool so your key
appears in its `kind` enum + description in `tools/list` (a `notifications/tools/list_changed` is
emitted, so a client that connected before your mod loaded refreshes) — no `kind=extensions` round-trip
needed. Pass a `"description"` in the descriptor; it's shown inline. For menus,
`RegisterToolExtension("menu", name, …)` (or the older `RegisterMenuHandler`, 1.4.0+) registers a
`menu invoke name=<name>` handler — also surfaced in the `menu` tool's description and `menu list`'s
`registered`; `menu open` on a registered name returns a 400 pointing you at `invoke`. Opening/closing/
listing engine menus already works generically — only custom interaction/data needs a handler.

**Only extend a base tool whose name already means what you're adding — or a cold agent won't find it.**
An LLM client triaging a long tool list reads a tool's existing summary as its whole story before
reading the full schema. A/B-tested with two cold subagents (same task, same target mod, no other
context): one build exposed a settings-command/query dispatcher as its own top-level tool
(`yourmod.actions`); the other bolted the identical dispatcher onto `menu` via new `op` values
(`op:"invokeCommand"`, alongside the existing `open`/`close`/`toggle`). The agent given the separate
tool found it immediately and used it correctly. The agent given the merged `menu` tool never tried
it — `menu`'s summary reads "open/close/toggle a window," so the agent judged it irrelevant to a
settings task and moved on, missing the extra `op` values entirely even though they were fully
present in the schema — then fell back to hand-deriving raw state to accomplish the task, the exact
fragile path the dispatcher existed to avoid. `RegisterToolExtension` keeps the top-level list short,
but that's not free if the extension's job doesn't semantically match the base tool it hides under —
register a new top-level tool instead when it doesn't.

**A renderer can provide `inspect kind=draws`.** Register the `inspect` key `draws` with a `"source"` naming your
mod; devbench then answers `kind=draws` with your handler's object (any `reset` arg passed through) and never installs
its own draw hooks (hooks a client already armed pass every call straight through from then on). devbench sets `"source"` on every draws reply — `"devbench"` for its own hooks, else your
descriptor's `source` — so a reader knows whose numbers they are.

```cpp
dvb->RegisterToolExtension("inspect", "draws",
                           R"({"description":"draw counts from the renderer","source":"Your Renderer 1.2"})", &DrawsHandler, ctx);
```

### Design your tools the agentic-renderdoc way

devbench follows the **[agentic-renderdoc](https://github.com/EdenLabs/agentic-renderdoc#why-this-design)**
model: a _thin but powerful_ surface an agent can drive, where a call **returns the value**, not
just an ack. Match that when you register, so an agent gets a coherent bench rather than a pile of
one-off verbs:

- **Return data, not "ok."** A read should answer the question (`{ "loaded": true, "fps": 58 }`),
  not `{ "queued": true }`. Run on the main thread via SKSE's `TaskInterface` and return the
  result synchronously (devbench's own `inspect` does this).
- **Few powerful tools over many narrow ones.** Prefer one `shadercache` tool with an `action`
  enum to four verbs. A general primitive (an `eval`-style entry into your subsystem) beats a
  tool per operation.
- **Self-describe.** Put a real `inputSchema` and a clear `description` on every tool — that
  _is_ the MCP schema and the REST docs; it's how an agent discovers what you offer cold.
- **Make failure legible.** Validate inputs and return an actionable error (what was wrong + how
  to list valid values), rather than silently succeeding.

### Events

`EmitEvent(topic, payload)` publishes to the **same bus** every listener already reads (MCP
notifications + REST `/api/events?since=N`) — your events are first-class, delivered exactly like
devbench's built-in `menu`/`lifecycle` events. devbench can't tell which mod emitted an event (the
interface is shared), so **namespace your topics** the way you namespace tool names —
`yourmod.somethingHappened` — to make the origin clear and avoid collisions with other mods.

## Performance data

devbench publishes semantic **`EventBus` events** — `record.started`/`record.stopped`,
`scene.cellLoaded`, `menu`, `lifecycle`, and `health.stalled`/`health.resumed` — so a client can align a capture to those
boundaries (and the `scenario` tool returns per-step timings synchronously) — but devbench does
not collect or serve profiling data itself, except `inspect kind=draws`: a registered renderer provider answers it,
and only when none is registered does devbench install its own draw hooks, on the first call.
Frametime and GPU metrics are left to dedicated clients: pair devbench with a Tracy-instrumented
mod (using the `tracy` MCP) or any other profiler to annotate captures with what the bench was
doing.

## License

[GPL-3.0-or-later](COPYING) WITH [Modding Exception AND GPL-3.0 Linking Exception (with Corresponding Source)](EXCEPTIONS).
Specifically, the Modded Code is Skyrim (and its variants) and Modding Libraries include [SKSE](https://skse.silverlock.org/), Commonlib (and variants), and Windows.

The cross-plugin **API glue is separately MIT** and **carries no copyleft effect**:
`include/DevBenchAPI.h`, `DevBenchAPI.cpp`, and `DevBenchAPI.LICENSE.txt`. **Any** SKSE plugin —
_including closed-source / non-GPL mods_ — may vendor those files (via the `devbench-api` vcpkg
port) to talk to devbench with **zero GPL obligation**.
