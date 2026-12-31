"""Capability-safe checks for the versioned synthetic input interface.

These tests deliberately do not inject a key: discovery/status is safe at the main menu and
on unattended CI, while mutation belongs in an explicitly owned live automation scenario.
"""

from __future__ import annotations

from conftest import require_enum, require_tool


def test_input_capability_contract(client, tool_schema):
    desc = require_tool(tool_schema, "input")
    require_enum(desc, "action", "capabilities")
    body = client.ok("input", {"action": "capabilities"})
    assert body.get("contract") == {
        "name": "devbench.input",
        "version": {"major": 2, "minor": 0},
    }, body
    keyboard = body.get("capabilities", {}).get("keyboard", {})
    assert keyboard.get("available") is True, body
    assert keyboard.get("encoding") == "DirectInputScanCode", body
    assert keyboard.get("injection") == "Skyrim.BSInputEventQueue", body
    assert {"status", "down", "up", "tap", "sequence", "releaseAll"} <= set(
        keyboard.get("actions", [])
    ), body
    keys = keyboard.get("keys")
    assert isinstance(keys, list) and keys, body
    expected = {
        "enter": (0x1C, "directInputScanCode", "keyboard", 0x1C),
        "mouseLeft": (0x100, "mouseButton", "mouse", 0),
        "mouseRight": (0x101, "mouseButton", "mouse", 1),
        "mouseMiddle": (0x102, "mouseButton", "mouse", 2),
    }
    by_name = {k.get("key"): k for k in keys}
    for name, want in expected.items():
        key = by_name.get(name)
        assert key is not None, (name, body)
        got = (key["scancode"], key["codeDomain"], key["engineDevice"], key["engineId"])
        assert got == want, (name, key)
    vr_set = body.get("capabilities", {}).get("vrTrackedSet", {})
    assert vr_set.get("atomicDevices") == ["hmd", "left", "right"], body
    assert vr_set.get("passThroughWhenInactive") is True, body
    assert "observe" in vr_set.get("actions", []), body


def test_keyboard_input_status_is_safe_without_player(client, tool_schema):
    desc = require_tool(tool_schema, "input")
    require_enum(desc, "action", "status")
    body = client.ok("input", {"action": "status", "device": "keyboard"})
    assert body.get("contract") == {
        "name": "devbench.input",
        "version": {"major": 2, "minor": 0},
    }, body
    assert isinstance(body.get("ready"), bool), body
    assert isinstance(body.get("held"), list), body


def test_mouse_does_not_type(client, tool_schema):
    desc = require_tool(tool_schema, "input")
    require_enum(desc, "action", "type")
    status, body = client.call("input", {"device": "mouse", "action": "type", "text": "x"})
    assert status == 400, body
