"""camera get reports the menu visibility `tm` toggles and the field of view `fov` sets."""

from __future__ import annotations

import time

import pytest

from conftest import require_tool


pytestmark = pytest.mark.requires_player


def wait_for(client, key, done):
    deadline = time.monotonic() + 5
    while True:
        value = client.ok("camera", {"action": "get"})[key]
        if done(value) or time.monotonic() > deadline:
            return value
        time.sleep(0.05)


def test_get_reports_menu_visibility(client, tool_schema):
    require_tool(tool_schema, "camera")
    before = client.ok("camera", {"action": "get"})["showMenus"]
    assert isinstance(before, bool), before
    try:
        client.ok("console", {"command": "tm"})
        assert wait_for(client, "showMenus", lambda v: v is not before) is not before
    finally:
        if client.ok("camera", {"action": "get"})["showMenus"] is not before:
            client.ok("console", {"command": "tm"})
    assert wait_for(client, "showMenus", lambda v: v is before) is before


def test_get_reports_world_fov(client, tool_schema):
    require_tool(tool_schema, "camera")
    before = client.ok("camera", {"action": "get"})["worldFov"]
    target = 60.5 if before > 70 else 80.5
    try:
        client.ok("console", {"command": f"fov {target}"})
        assert wait_for(client, "worldFov", lambda v: abs(v - target) < 0.01) == pytest.approx(target, abs=0.01)
    finally:
        client.ok("console", {"command": f"fov {before}"})
    assert wait_for(client, "worldFov", lambda v: abs(v - before) < 0.01) == pytest.approx(before, abs=0.01)
