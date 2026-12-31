"""Tests for the `gfx` tool. They read the HUD, write one scratch member on it and open the inventory once, so a loaded game is enough."""

from __future__ import annotations

import time

import pytest

from conftest import require_tool


HUD = "HUD Menu"


@pytest.fixture
def gfx(client, tool_schema):
    require_tool(tool_schema, "gfx")
    if HUD not in client.ok("menu", {"action": "list"})["openMenus"]:
        pytest.skip("needs the HUD open")


def test_get_reads_a_menu_with_a_budget(client, gfx):
    body = client.ok("gfx", {"op": "get", "menu": HUD, "path": "_root", "depth": 1})
    assert isinstance(body["value"], dict), body
    assert body["nodes"] > 0 and isinstance(body["truncated"], bool), body


def test_set_then_get_round_trips(client, gfx):
    path = "_root.devbenchGfxTest"
    client.ok("gfx", {"op": "set", "menu": HUD, "path": path, "value": 7})
    assert client.ok("gfx", {"op": "get", "menu": HUD, "path": path})["value"] == 7


def test_call_returns_the_value(client, gfx):
    body = client.ok("gfx", {"op": "call", "menu": HUD, "path": "_global.Math.max", "args": [2, 5]})
    assert body["value"] == 5, body


def test_batch_stops_at_the_first_failure(client, gfx):
    ops = [
        {"op": "get", "path": "_root"},
        {"op": "get", "path": "_root.devbenchGfxMissing.child"},
        {"op": "get", "path": "_root"},
    ]
    status, body = client.call("gfx", {"op": "batch", "menu": HUD, "ops": ops})
    assert status == 200, body
    assert body["ok"] is False and body["failedIndex"] == 1 and len(body["results"]) == 1, body


def test_a_closed_menu_is_404(client, gfx):
    status, _ = client.call("gfx", {"op": "get", "menu": "devbench no such menu", "path": "_root"})
    assert status == 404


def test_a_path_through_a_number_is_refused_not_a_crash(client, gfx):
    # GetMember on a number crashes the game in a release build, so this must stop at the type check.
    path = "_root.devbenchGfxNumber"
    client.ok("gfx", {"op": "set", "menu": HUD, "path": path, "value": 1})
    status, _ = client.call("gfx", {"op": "get", "menu": HUD, "path": path + ".child"})
    assert status == 400


def _read_object(client, menu, path, timeout=10.0):
    """(status, body) of the first read that gives an object, or of the last one before the timeout."""
    deadline = time.monotonic() + timeout
    while True:
        status, body = client.call("gfx", {"op": "get", "menu": menu, "path": path, "depth": 0})
        if (status == 200 and body["value"] == "<object>") or time.monotonic() > deadline:
            return status, body
        time.sleep(0.1)


def test_a_variable_whose_clip_was_removed_reads_as_undefined(client, gfx):
    # SkyUI's item card keeps ItemName while its quantity frame has no such text field. The engine converted that
    # reference through a null pointer. SkyUI is looked up in the load order: a gfx read that fails must not skip the test.
    mods = client.ok("inspect", {"kind": "mods"})
    if "skyui_se.esp" not in [p["name"].lower() for p in mods["plugins"] + mods["lightPlugins"]]:
        pytest.skip("needs SkyUI")
    menu, card = "InventoryMenu", "_root.Menu_mc.itemCardFadeHolder.ItemCard_mc"
    client.ok("console", {"action": "exec", "command": "player.additem 1397d 5"})
    client.ok("menu", {"action": "open", "name": menu})
    try:
        status, body = _read_object(client, menu, card + ".ItemName")
        assert status == 200 and body["value"] == "<object>", (status, body)
        client.ok("gfx", {"op": "call", "menu": menu, "path": card + ".ShowQuantityMenu", "args": [5]})
        body = client.ok("gfx", {"op": "get", "menu": menu, "path": card, "depth": 1})
        assert body["value"]["ItemName"] == "<undefined>", body
        assert client.ok("gfx", {"op": "get", "menu": menu, "path": card + ".ItemName"})["value"] == "<undefined>"
    finally:
        client.call("menu", {"action": "close", "name": menu})


@pytest.mark.parametrize("limit", [-1, 4294967296, 1.5, "x"])
def test_an_invalid_limit_is_refused(client, gfx, limit):
    status, body = client.call("gfx", {"op": "get", "menu": HUD, "path": "_root", "limit": limit})
    assert status == 400 and "limit" in body["error"], (status, body)


def test_args_must_be_an_array(client, gfx):
    status, body = client.call("gfx", {"op": "call", "menu": HUD, "path": "_global.Math.max", "args": {"a": 1}})
    assert status == 400 and "args" in body["error"], (status, body)


def test_ops_must_be_an_array(client, gfx):
    status, body = client.call("gfx", {"op": "batch", "menu": HUD, "ops": {"op": "get", "path": "_root"}})
    assert status == 400 and "ops" in body["error"], (status, body)


def test_a_depth_cut_reports_truncated(client, gfx):
    body = client.ok("gfx", {"op": "get", "menu": HUD, "path": "_root", "depth": 0})
    assert body["truncated"] is True, body


def test_the_node_budget_stops_a_huge_array(client, gfx):
    path = "_root.devbenchGfxBig"
    client.ok("gfx", {"op": "set", "menu": HUD, "path": path, "value": [0] * 25000})
    body = client.ok("gfx", {"op": "get", "menu": HUD, "path": path, "limit": 4294967295})
    assert body["truncated"] is True and body["nodes"] <= 20000, body
    assert len(body["value"]) < 20000, len(body["value"])
