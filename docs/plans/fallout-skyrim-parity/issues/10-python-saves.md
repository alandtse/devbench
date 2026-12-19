# 10: Python client, save / load / lifecycle helpers

Status: ready-for-agent
Type: task

## Why

The `game` tool and the `lifecycle` events (`98c0c8b`) give a test a real save-based starting point, but the
Python client (`clients/python/src/devbench/`) has no helper for them. `games/fallout4.py`'s `enter_game` starts
from a `coc` into a test cell, so a test that needs a real save state (quests, inventory, a settlement) cannot
start from one without hand-written polling.

## What to add

In `devbench.games.fallout4` (Fallout-specific; the tool contract is shared with Skyrim, so a shared helper is
possible later):

- `saves(bench, filter=None, limit=None) -> list[dict]`: `game list`.
- `load_save(bench, name=None, timeout=300) -> Loaded`: `game load` (or `loadLast` when `name` is None), then wait
  for `lifecycle` `postLoadGame` through `devbench.events.Events` (created before the call, so the event cannot be
  missed between the call and the subscription), answering missing-content dialogs with the existing
  `close_dialogs` while waiting, then `settle`. Raise `DevbenchError` with the reply on 404, and when `blocked`.
- `save_game(bench, name, timeout=60)`: `game save`, wait for `lifecycle` `saveGame`.
- `delete_save(bench, name)` once ticket 09 lands; a pytest fixture (`temp_save`) that saves and deletes after.
- Optionally move `item_count` onto `inspect inventory` once ticket 02 lands (one call instead of a console
  round-trip per form); keep the console path as a fallback for an older devbench (check `inspect`'s kind enum).

## Rules (from CLAUDE.md)

- The `devbench` package never imports pytest; fixtures go in `devbench.testing` only.
- Unit tests run against `clients/python/tests/fake_devbench.py`: teach the fake `game` (list/load/save) and
  `GET /api/events` with lifecycle events, then test the helpers there. `pytest clients/python`.
- `ruff` via `pre-commit`.

## Done when

- Fake-server tests cover: load by name, loadLast, 404, blocked, timeout without `postLoadGame`, a dialog answered
  mid-load.
- A live run against flat AE (port 8930) loads a save and saves one through the helpers.
