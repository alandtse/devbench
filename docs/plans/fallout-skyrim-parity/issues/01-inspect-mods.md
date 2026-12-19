# 01: `inspect kind='mods'`, the load order

Status: ready-for-agent
Type: task

## Why

"Is my plugin loaded, and at which index?" is the first question when a mod misbehaves. Today a Python test has
to guess from the console. It also gives a test a cheap check that it runs against the load order it expects.

## Contract (Skyrim's, keep it)

`{ count, lightCount, total, plugins: [{ index, name }], lightPlugins: [{ index, name }] }`: full plugins with
their load index (0x00..0xFD), light plugins (ESL / ESL-flagged) with their light index (0x000..0xFFF), `total`
= count + lightCount. Skyrim: `src/platform/skyrim/Tools.cpp`, `kind == "mods"` (about line 1603).

## Fallout engine path

- `RE::TESDataHandler::GetSingleton()->GetCompiledFileCollection()` returns `TESFileCollection { files, smallFiles }`
  (`extern/FO4-CommonLib/CommonLibF4/include/RE/Bethesda/TESDataHandler.h`). Flat reads it at `+0xFC0`; VR has no
  light plugins natively, and the library returns `VRcompiledFileCollection`, which FalloutVRESL fills or which
  `GetSingleton(true)` builds the first time (read that function before relying on it; it may need
  `GetSingleton(true)` to have run once).
- Each `TESFile*` has its file name and its compile index (`GetCompileIndex()` / `GetSmallFileCompileIndex()`
  or the members; check `TESFile.h` for which exist).
- Runs on the main thread (forms); cheap.

## Fallout differences

- VR 1.2.72 without FalloutVRESL: `lightPlugins` is empty and `lightCount` 0. Add `lightPluginsSupported`
  (false on VR without FalloutVRESL) so an empty list is not mistaken for "none loaded". Do not fake it.
- Fallout's 0xFE prefix is the light-plugin space, as Skyrim SE's.

## Done when

- Answers on AE 1.11.240 (TMR has many plugins and some ESLs) and on VR; the names match MO2's `plugins.txt` order.
- The `inspect` schema's kind enum and description include `mods`; bridge fallback synced.
- FALLOUT4.md tools table and live-check note updated.
