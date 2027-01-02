"""Tests for the `menu` tool.

The 'open' action is build-dependent (absent in some branches); the open/close
round-trip test guards on the live action enum and skips when 'open' is missing.
"""

from __future__ import annotations

import time

import pytest

from conftest import require_enum, require_tool, schema_enum


@pytest.fixture
def menu(tool_schema):
    return require_tool(tool_schema, "menu")


def test_list(client, menu):
    require_enum(menu, "action", "list")
    body = client.ok("menu", {"action": "list"})
    assert isinstance(body, dict), body
    assert isinstance(body.get("openMenus"), list), body
    assert isinstance(body.get("messageBoxOpen"), bool), body


def test_list_includes_registered(client, menu):
    # Consumer-registered menu handlers (C-ABI RegisterMenuHandler) surface under `registered`.
    if "invoke" not in schema_enum(menu, "action"):
        pytest.skip("menu 'invoke' action not in live schema (no extension support on this build)")
    body = client.ok("menu", {"action": "list"})
    assert isinstance(body.get("registered"), list), body


def test_invoke_selftest_roundtrips(client, menu):
    # The host registers a `devbench.selftest` handler through the public C-ABI (the ping pattern),
    # so invoke must route to it and echo the args back through the C-callback boundary.
    require_enum(menu, "action", "invoke")
    registered = client.ok("menu", {"action": "list"}).get("registered", [])
    if "devbench.selftest" not in registered:
        pytest.skip("devbench.selftest handler not registered on this build")
    body = client.ok("menu", {"action": "invoke", "name": "devbench.selftest", "foo": 42})
    assert body.get("invoked") is True, body
    assert body.get("echo", {}).get("foo") == 42, body

    desc = client.ok("menu", {"action": "describe", "name": "devbench.selftest"})
    assert desc.get("registered") is True and isinstance(desc.get("descriptor"), dict), desc


def test_invoke_unknown_menu_404(client, menu):
    require_enum(menu, "action", "invoke")
    status, body = client.call("menu", {"action": "invoke", "name": "NoSuchMenuXYZ"})
    assert status == 404, (status, body)
    assert isinstance(body, dict) and "error" in body, body


def test_choose_an_unknown_text_is_404(client, menu):
    require_enum(menu, "action", "choose")
    status, body = client.call("menu", {"action": "choose", "text": "devbench no such entry"})
    assert status == 404 and "devbench no such entry" in body["error"], (status, body)


def test_choose_needs_a_text(client, menu):
    require_enum(menu, "action", "choose")
    status, body = client.call("menu", {"action": "choose"})
    assert status == 400, (status, body)


def test_choose_in_a_closed_menu_is_404(client, menu):
    require_enum(menu, "action", "choose")
    status, body = client.call("menu", {"action": "choose", "name": "devbench no such menu", "text": "Quit"})
    assert status == 404 and "not open" in body["error"], (status, body)


@pytest.mark.parametrize("index", [-1, 1.9, True, "x", 4294967296])
def test_choose_refuses_a_bad_index(client, menu, index):
    require_enum(menu, "action", "choose")
    status, body = client.call("menu", {"action": "choose", "text": "devbench no such entry", "index": index})
    assert status == 400 and "index" in body["error"], (status, body)


def _choose_when_ready(client, name, text, **narrow):
    """The reply of the first `choose` the menu takes; until then it is opening or a panel slides."""
    for _ in range(30):
        status, body = client.call("menu", {"action": "choose", "name": name, "text": text, **narrow})
        if status == 200:
            return body
        time.sleep(0.2)
    pytest.fail(f"never chosen: {body}")


def _has_skyui(client):
    mods = client.ok("inspect", {"kind": "mods"})
    return "skyui_se.esp" in [p["name"].lower() for p in mods["plugins"] + mods["lightPlugins"]]


@pytest.mark.requires_player
def test_choose_presses_a_magic_category(client, menu, tool_schema):
    require_enum(menu, "action", "choose")
    require_tool(tool_schema, "gfx")
    name = "MagicMenu"

    def read(path, depth=0):
        return client.call("gfx", {"op": "get", "menu": name, "path": path, "depth": depth})[1].get("value")

    def assert_shows(path, index):
        # Only a press sets the filter of the item list; the selection alone does not show that the menu took it.
        panels = path[: path.index(".CategoriesListHolder")] if ".CategoriesListHolder" in path else path.rsplit(".", 1)[0]
        flag = read(f"{path}.entryList.{index}.flag")
        assert isinstance(flag, (int, float)), flag
        for _ in range(20):
            shown = [read(panels + leaf) for leaf in ("._ItemsList.filterer.iItemFilter", "._typeFilter.itemFilter")]
            if flag in shown:
                break
            time.sleep(0.1)
        assert flag in shown, (flag, shown)
        assert read(path + ".selectedIndex") == index

    client.ok("menu", {"action": "open", "name": name})
    try:
        start = _choose_when_ready(client, name, "all")
        path = start["list"]
        # A category without spells has filterFlag 0.
        others = [i for i, e in enumerate(read(path + ".entryList", 2)) if i != start["index"] and e.get("text") and e.get("filterFlag")]
        if not others:
            pytest.skip("the player's magic has one category")
        index = others[0]
        body = _choose_when_ready(client, name, read(f"{path}.entryList.{index}.text"), list=path)
        assert body["index"] == index, body
        assert_shows(path, index)

        body = _choose_when_ready(client, name, "all")
        assert body["chosen"].lower() == "all" and body["menu"] == name and body["list"] == path, body
        assert body["index"] == start["index"]
        assert_shows(path, body["index"])
    finally:
        client.ok("menu", {"action": "close", "name": name})


@pytest.mark.requires_player
def test_choose_survives_a_variable_whose_clip_was_removed(client, menu, tool_schema):
    # See the test of the same case in test_gfx.py: SkyUI's item card, whose quantity frame has no ItemName.
    require_enum(menu, "action", "choose")
    require_tool(tool_schema, "gfx")
    if not _has_skyui(client):
        pytest.skip("needs SkyUI")
    name, card = "InventoryMenu", "_root.Menu_mc.itemCardFadeHolder.ItemCard_mc"
    client.ok("console", {"action": "exec", "command": "player.additem 1397d 5"})
    client.ok("menu", {"action": "open", "name": name})
    try:
        _choose_when_ready(client, name, "all")
        for _ in range(30):  # ItemName must have referred to a clip before the frame without one
            body = client.ok("gfx", {"op": "get", "menu": name, "path": card, "depth": 1})
            if body["value"].get("ItemName") == "<object>":
                break
            time.sleep(0.2)
        assert body["value"].get("ItemName") == "<object>", body
        client.ok("gfx", {"op": "call", "menu": name, "path": card + ".ShowQuantityMenu", "args": [5]})
        body = client.ok("gfx", {"op": "get", "menu": name, "path": card, "depth": 1})
        assert body["value"]["ItemName"] == "<undefined>", body
        status, body = client.call("menu", {"action": "choose", "name": name, "text": "devbench no such entry"})
        assert status == 404 and "entries: '" in body["error"], (status, body)
    finally:
        client.call("menu", {"action": "close", "name": name})
        client.call("console", {"action": "exec", "command": "player.removeitem 1397d 5"})


@pytest.mark.requires_player
def test_choose_refuses_a_menu_behind_a_book(client, menu):
    require_enum(menu, "action", "choose")
    name, book = "InventoryMenu", "Book Menu"
    client.ok("menu", {"action": "open", "name": name})
    try:
        _choose_when_ready(client, name, "all")
        client.ok("menu", {"action": "readBook", "formId": "0001ACE6"})
        for _ in range(30):
            if book in client.ok("menu", {"action": "list"})["openMenus"]:
                break
            time.sleep(0.2)
        status, body = client.call("menu", {"action": "choose", "name": name, "text": "all"})
        assert status == 409 and f"behind {book}" in body["error"], (status, body)
        status, body = client.call("menu", {"action": "choose", "text": "all"})
        assert status == 404, (status, body)
    finally:
        client.call("menu", {"action": "close", "name": book})
        client.call("menu", {"action": "close", "name": name})


@pytest.mark.requires_player
def test_open_tween_roundtrip(client, menu):
    require_enum(menu, "action", "list")
    if "open" not in schema_enum(menu, "action"):
        pytest.skip("menu 'open' action not in live schema enum")

    target = "TweenMenu"

    def list_menus():
        return client.ok("menu", {"action": "list"}).get("openMenus", [])

    def wait_for(predicate, attempts=10, delay=0.3):
        for _ in range(attempts):
            menus = list_menus()
            if predicate(menus):
                return menus
            time.sleep(delay)
        return list_menus()

    # Open, then confirm it shows up (UI queue is async — poll).
    client.ok("menu", {"action": "open", "name": target})
    opened = wait_for(lambda m: target in m)
    assert target in opened, f"{target} not in openMenus after open: {opened}"

    # Close, then confirm it's gone.
    client.ok("menu", {"action": "close", "name": target})
    closed = wait_for(lambda m: target not in m)
    assert target not in closed, f"{target} still in openMenus after close: {closed}"
