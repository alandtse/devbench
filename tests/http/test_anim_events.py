"""anim publishes a watched actor's animation graph events on the event bus."""

from __future__ import annotations

import time

import pytest
import requests

from conftest import require_tool


pytestmark = pytest.mark.requires_player

# A vanilla humanoid base; the same one the actor idle tests spawn.
NPC_BASE = "0xA2C8E"


def events_since(client, since: int) -> tuple[int, list[dict]]:
    resp = requests.get(f"{client.base_url}/api/events", params={"since": since}, timeout=15)
    assert resp.status_code == 200, resp.status_code
    body = resp.json()
    return body["headSeq"], body["events"]


def anim_events(client, since: int, form_id: str, seconds: float, first_only: bool = False) -> list[dict]:
    """The anim.event payloads for form_id published after since, collected for seconds (or until the first one)."""
    found: list[dict] = []
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        _, events = events_since(client, since)
        since = max((e["seq"] for e in events), default=since)
        found += [e["data"] for e in events if e["topic"] == "anim.event" and e["data"]["formId"] == form_id]
        if found and first_only:
            break
        time.sleep(0.1)
    return found


@pytest.fixture
def npc(client, tool_schema):
    require_tool(tool_schema, "anim")
    placed = client.ok(
        "papyrus",
        {
            "action": "call",
            "script": "ObjectReference",
            "function": "PlaceAtMe",
            "self": {"form": "0x14"},
            "args": [{"form": NPC_BASE}, 1, False, False],
        },
    )["returned"]["formId"]
    form_id = f"0x{int(placed, 16):08X}"
    try:
        deadline = time.monotonic() + 20
        while not client.ok("inspect", {"kind": "refs", "formId": form_id})["refs"][0].get("actor", {}).get("loaded3D"):
            assert time.monotonic() < deadline, f"{form_id} never loaded its 3D"
            time.sleep(0.5)
        yield form_id
    finally:
        client.call("anim", {"action": "unwatch", "formId": form_id})
        client.call("actor", {"action": "stopLocomotion", "formId": form_id})
        client.call("papyrus", {"action": "call", "script": "ObjectReference", "function": "Disable", "self": {"form": form_id}, "args": [False]})


def test_watch_publishes_and_unwatch_stops(client, npc):
    watched = client.ok("anim", {"action": "watch", "formId": npc})
    assert watched["formId"] == npc and watched["watching"] is True and watched["graphs"] >= 1, watched
    since, _ = events_since(client, 2**63)
    client.ok("actor", {"action": "startLocomotion", "formId": npc})
    try:
        got = anim_events(client, since, npc, 10, first_only=True)
        assert got, "no anim.event within 10 s of the NPC starting to run"
        assert got[0]["tag"] and 0 <= got[0]["graph"] < watched["graphs"], got[0]

        assert client.ok("anim", {"action": "unwatch", "formId": npc})["watching"] is False
        since, _ = events_since(client, 2**63)
        assert not anim_events(client, since, npc, 2), "anim.event after unwatch"
    finally:
        client.ok("actor", {"action": "stopLocomotion", "formId": npc})


def test_a_second_watch_does_not_double_events(client, npc):
    client.ok("anim", {"action": "watch", "formId": npc})
    client.ok("anim", {"action": "watch", "formId": npc})
    since, _ = events_since(client, 2**63)
    client.ok("actor", {"action": "startLocomotion", "formId": npc})
    try:
        got = anim_events(client, since, npc, 3)
    finally:
        client.ok("actor", {"action": "stopLocomotion", "formId": npc})
    assert got, "no anim.event while the NPC ran"
    seen = [(e["graph"], e["tag"], e["payload"], e["ms"]) for e in got]
    assert len(seen) == len(set(seen)), seen


@pytest.mark.parametrize(
    "args, status",
    [({"action": "listen", "formId": "0x14"}, 400), ({"action": "watch"}, 400), ({"action": "watch", "formId": "0x0000000F"}, 404)],
    ids=["unknown-action", "no-formId", "not-an-actor"],
)
def test_rejects_bad_arguments(client, tool_schema, args, status):
    require_tool(tool_schema, "anim")
    got, body = client.call("anim", args)
    assert got == status, body
