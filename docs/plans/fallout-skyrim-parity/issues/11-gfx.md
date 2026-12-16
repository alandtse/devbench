# 11: `gfx`, read, set and call inside Scaleform menus

Status: needs-info
Type: task

## Why

Fallout's UI is Scaleform. Mods Config's menus (`ModsConfigFO4_McmHost`), the Pip-Boy, the HUD, FRIK's and other
mods' menus can then be read and driven by path from a test, with no screenshot and no simulated clicks: "what
does the MCM page show", "set this slider", "call the menu's own close". `menu` today only lists, opens, closes
and answers message boxes.

## Contract (Skyrim's, keep it)

`menu` (an open menu's name, from `menu list`), `op`: `get` (`path`, `depth` default 2 max 8, `limit` default
500; `truncated` when a budget cut it; functions read as `{}`), `set` (`value`), `call` (`args`, objects
allowed), `batch` (`ops`, up to 64, one UI task, stops at the first failure with `failedIndex`). Paths are dotted
from `_root` or `_global`; numbers index arrays. `set` and `call` have no safety net. Skyrim:
`src/platform/skyrim/Gfx.cpp` (251 lines: `ToJson` with a node budget, `FromJson`, path `Resolve`, `RunOne`, the
`batch` loop, registration).

## Fallout engine path

- `RE::UI::GetSingleton()->GetMenu(name)` → `IMenu`; `IMenu::uiMovie` (`Scaleform::Ptr<Scaleform::GFx::Movie>`,
  `+0x40`) and `menuObj` (`+0x20`) in `RE/Bethesda/IMenu.h`. Scaleform types under
  `extern/FO4-CommonLib/CommonLibF4/include/RE/Scaleform/` (`GFx`, `Kernel`, `Render`): `GFx::Value` with
  `GetMember`, `SetMember`, `Invoke`, `GetElement`, `VisitMembers`, `GetType` (check each exists with the
  signatures `Gfx.cpp` uses; CommonLibSSE and CommonLibF4 name some differently, e.g. `GFxValue` vs
  `Scaleform::GFx::Value`).
- **IMenu's layout on VR**: `IMenu` is not runtime-switched in the library. The `menu` tool already found
  `MessageBoxMenu`'s fields at different offsets on VR (`+0xF8`, not `+0xE8`), so `uiMovie` at `+0x40` must be
  checked on VR before use: validate the pointer (a `GFx::Movie` vtable by RTTI, as `core/gfx/Validate.h` does)
  and refuse with a diagnostic otherwise. If it differs, add a runtime-switched accessor to FO4-CommonLib.

## Open questions (why needs-info)

1. **Which thread may touch a movie?** Skyrim runs gfx on SKSE's UI queue (`MainThread::Queue::kUi`). On Fallout
   devbench ignores the queue choice and runs every task in its own main-thread drain, and F4SE's UI queue runs on
   worker threads on FO4VR (`MainThread.cpp`). Is Scaleform `Invoke` / `SetMember` safe from the main thread's
   drain point (after `Main::OnIdle`) on flat and VR, or does the movie need its own advance thread (Fallout
   menus can run `SetCaptureThread`; see `IMenu.h` around line 232)? Find out by reading where the engine
   advances menus (`UI::ProcessMessages` / the `Advance` call) relative to the drain, then a read-only `get` on
   both runtimes before any `set` / `call`.
2. **VR menus render to a texture in the world** (`WSPrimaryTouchpadInput` etc. are VR wrappers): do their
   movies behave the same for `get` / `call`?

## Done when

- `get` of `_root` depth 2 on `HUDMenu` and on the Mods Config host menu answers on AE and VR.
- `call` of a harmless function (a menu's own text update) and `set` of a text field take effect visibly.
- `batch` stops at a bad path with `failedIndex`.
- Thread question answered in a comment and in FALLOUT4.md; schema, fallback, docs updated.
