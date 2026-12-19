# 13: `input` on flat: keyboard, mouse, cursor, gamepad, typed text

Status: ready-for-agent
Type: task

## Why

Fallout's `input` only drives VR (`device='vrTrackedSet'`, at the OpenVR boundary). On flat a test cannot press a
key: open the Pip-Boy (Tab), a mod's hotkey, menu navigation, or fire (mouse left). The console covers some of it,
not hotkeys or menu input.

The first user is FO4-Mods-Config's flat e2e tests (`tests/e2e/test_flat.py`), which need to press real keys, move
the cursor and use a gamepad the way `test_controllers.py` drives VR's controllers. Its flat menu (FO4-CommonFramework,
`external/FO4-CommonFramework`; read `src/core/imgui/README.md`, "Input on flat" and "A window on flat") reads input
from three places, so devbench must drive all three:

| What                                                                                                                | Read from                                                                                                                            | devbench must                                 |
| ------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------ | --------------------------------------------- |
| Hotkeys (`sOpenMenuKey`, `sOpenMenuPad`, `sMinimizeMenuKey`), Esc, mouse buttons, wheel, gamepad buttons and sticks | the game's input event queue: `ButtonEvent` / `ThumbstickEvent` in `src/flat/game/GameInput.cpp`                                     | queue events, the gamepad's too               |
| The cursor                                                                                                          | `RE::MenuCursor` `cursorPosX/Y` in `src/flat/imgui/InputSourceFlat.cpp` (the gamepad stick moves it with `MenuCursor::SetCursorPos`) | queue mouse moves, or set the cursor position |
| Typed text and a text field's keys                                                                                  | the game window's `WM_KEYDOWN` / `WM_CHAR` through the framework's window hook, `src/core/imgui/ImGuiWindowKeys.cpp`                 | post messages to the game window              |

Mods Config behavior the tests should then cover: the window moved and resized with the mouse (writes its place and
size), the minimized badge, the open and minimize keys, a hotkey row picking a key or chord (today the sweep skips
hotkeys), the MCM Hotkeys entry (`ModsConfigFO4_McmHotkeys`) and its bound-only setting, the pause menu's Settings
entry (`bPauseMenuEntry`), gamepad navigation.

## Contract (Skyrim's, keep it)

Contract v1, `device='keyboard'`: `capabilities` (contract version, readiness, the key catalog: name →
DirectInput scan code, plus `mouseLeft` / `mouseRight` / `mouseMiddle` as codes 256-258), `status` (held keys
with owner and lease), `down` (an owned, bounded hold, `maxHoldMs` default 5000, released on expiry; the same
owner again is idempotent, another owner 409), `up`, `tap` (`durationMs` default 50), `sequence` (a prevalidated,
balanced list of tap / down / up / wait; nothing is injected if it does not balance), `releaseAll` (this owner's
keys). Owned keys are released on load and new game; `input.keyboard` events for accepted transitions. Skyrim:
`src/platform/skyrim/KeyboardInput.cpp` (974 lines). It injects through Skyrim's `BSInputEventQueue`
(`AddButtonEvent`), not `SendInput`, so window focus does not matter.

Keep the lease and ownership logic shared: if it is not already in `src/core/`, move the pure part (holds,
leases, sequence validation) there first, with tests, so Skyrim and Fallout use one implementation. The VR
`vrTrackedSet` code went the same way (`core/VRInput.cpp`).

The cursor, the gamepad and typed text extend the contract the same way (owned holds for gamepad buttons and
sticks, one-shot moves and text); their shape is decided when they are built, in that order.

## Where to inject (resolved 2026-12-09)

Fallout 4 has a `BSInputEventQueue` too, now in FO4-CommonLib (`RE/Bethesda/BSInputEventQueue.h`, commit `505e842`):
`GetSingleton`, `AddButtonEvent`, `AddCharEvent`, `AddMouseMoveEvent`, `AddCursorMoveEvent`, `AddThumbstickEvent`,
with IDs for 1.10.163, 1.10.984 and 1.11.x and checked VR offsets. Found in the binaries, then run in game on
flat 1.11.240:

- The queue is not reset per frame as Skyrim's is. Each `BSInputEventReceiver` (`MenuControls`, `PlayerControls`,
  `PlayerCamera`, `MenuCursor`) keeps the time code of the last event it handled (`currInputTimeCount`) and is given
  every newer one (`StartInputProcessing`, under the queue's lock). An event queued from devbench's main-thread drain
  (`Main::OnIdle`) reaches every receiver on its next pass, so no poll hook is needed.
- Events are pooled per type (30 button, 6 thumbstick, 3 mouse-move events; more character events on 1.11.x), and a
  full pool reuses its oldest event. A held key is queued again each frame with a growing `heldDownSecs`, as Skyrim's
  `g_repeatingKeys` does.
- The layout differs between 1.10.x, 1.11.x and VR: use the functions, never the fields.
- `MenuCursor` is a receiver itself, so queued mouse moves should move the cursor as real ones do;
  `MenuCursor::SetCursorPos` places it absolutely.
- Fallout's keyboard device reports Windows virtual keys, not DirectInput scan codes, and the control map is keyed by
  them: a scan code reaches the receivers as `Unmapped`. The catalog stays in scan codes; Fallout queues each key's
  US-layout virtual key (`VirtualKeyOf`). Mouse buttons are 0, 1, 2, the wheel `0x800` / `0x900`.

## Open questions (answer in game)

1. **Menus** (answered 2026-12-09): a queued Tab closed the Pip-Boy from inside it, and keys and clicks drove Mods
   Config's flat menu.
2. **Gamepad with none connected**: whether the game takes queued gamepad events (and switches its UI to gamepad)
   when no real gamepad is connected or `bGamepadEnable` is off. Open; see "Gamepad (later)".
3. **VR** (decided 2026-12-09): the keyboard and mouse buttons answer on VR too (`AddButtonEvent` is the same there);
   not run on VR yet.

## Done when

- Done 2026-12-09 (devbench `4a026dc`): `tap Tab` opens the Pip-Boy on flat AE; `down W` for 1 s walks forward and
  releases; `mouseLeft` fires a drawn weapon; a hotkey of an installed mod triggers (Mods Config's Insert).
- Done 2026-12-09 (devbench, "place and read the menu cursor on flat"): the cursor moves to a given position over Mods Config's window, and clicks
  there press its buttons, rows and switches. A drag from the window's title bar or padding (the Python client's `Mouse.drag`)
  moved it, and Mods Config wrote its new place (2026-12-09).
- Later: a gamepad button press and a stick deflection navigate a menu; Mods Config's `sOpenMenuPad` opens it.
- Done 2026-12-09 (devbench, typed text): typed text reaches a focused Mods Config text field (its search) and the
  console. `device='keyboard' action='type'` posts `WM_CHAR` to the game's window, and every key's down and up go
  there too as `WM_KEYDOWN` / `WM_KEYUP`, so a field gets Backspace and Enter; the game's window procedure turns
  `WM_CHAR` into the queue's character events. Posted modifiers make no chord in an ImGui field (it reads
  `GetKeyState`). On VR the search field took it too; the VR console got the characters in the queue but ran
  nothing, under VRto3D, which upsets the console (not pursued).
- Owner leases, expiry and load-time release work; the pure part is unit-tested in core.
- Done 2026-12-09: `capabilities` reports each device on flat; schema, bridge fallback, FALLOUT4.md updated; the Python
  client's `Keyboard` and `Mouse` (devbench, "keyboard and mouse helpers"), run on flat 1.11.240.

## Gamepad (later)

Deferred on 2026-12-09, after keyboard, mouse buttons and the cursor. What the binaries show (1.10.163), for when it
is built:

- The real gamepad device sends a button event every frame while a button is held, for its 14 XInput button masks
  (`0x1` D-pad up ... `0x8000` Y), and the triggers as analog button events with idCode 9 (LT) and 10 (RT). The
  MainGameplay map keys them by those codes (A `0x1000` Activate, B `0x2000` Pipboy, LT 9 SecondaryAttack).
- A stick sends a `ThumbstickEvent` (idCode 11 left, 12 right) every frame while it or its last value is off center,
  so a hold is queued again each frame and ends with one event at zero.
- Its direction (`0x1B2E020`): an axis under 0.5 counts as 0; both 0 is none; else normalized, |x| < 0.7071 is up or
  down by y's sign, otherwise right or left by x's. prevDir is the last frame's direction, and a held direction fires
  again on a repeat timer (menu auto-repeat).
- The plan was pad buttons as catalog codes `0x200`-`0x20F` (`padA`, `padLT`, ...) sharing the keyboard device's
  leases, a `kbhost` flag for games that take them (Skyrim not yet), and a Fallout `device='gamepad' action='stick'`.
