"""inspect kind=ray casts Havok rays through the loaded physics world."""

from __future__ import annotations

import math

import pytest

from conftest import require_enum


pytestmark = pytest.mark.requires_player

PLAYER = "0x00000014"


@pytest.fixture
def cast(client, tool_schema):
    require_enum(tool_schema["inspect"], "kind", "ray")

    def run(rays, **args):
        return client.ok("inspect", {"kind": "ray", "rays": rays, **args})

    return run


@pytest.fixture
def pos(client) -> list[float]:
    return client.ok("inspect", {"kind": "scene"})["position"]


@pytest.fixture
def actors(client) -> list[str]:
    refs = client.ok("inspect", {"kind": "refs", "formType": "Actor", "limit": 1000})["refs"]
    return sorted({PLAYER, *(ref["formId"] for ref in refs)})


def down(p: list[float], depth: float = 500) -> list[float]:
    return [p[0], p[1], p[2] + 50, p[0], p[1], p[2] - depth]


def test_ray_down_hits_the_floor(cast, pos, actors):
    out = cast([down(pos)], ignore=actors)
    assert out["count"] == 1
    hit = out["rays"][0]
    assert hit["hit"] is True, hit
    assert hit["point"][2] < pos[2] + 50, hit
    assert hit["distance"] == pytest.approx(pos[2] + 50 - hit["point"][2], abs=0.1), hit


def test_clear_ray_reports_no_hit(cast, pos, actors):
    hit = cast([[pos[0], pos[1], pos[2] + 50, pos[0], pos[1], pos[2] + 60]], ignore=actors)["rays"][0]
    assert hit["hit"] is False and hit["exhausted"] is False, hit
    assert hit["point"] is None and hit["distance"] is None and hit["formId"] is None, hit


def test_ignored_reference_is_stepped_past(cast, pos, actors):
    floor = cast([down(pos)], ignore=actors)["rays"][0]["formId"]
    if not floor:
        pytest.skip("the floor here has no reference (terrain)")
    hit = cast([down(pos)], ignore=[*actors, floor])["rays"][0]
    assert hit["skipped"] >= 1 and hit["formId"] != floor, hit


def test_exhausted_skip_budget_is_reported(cast, pos, actors):
    eye = [pos[0], pos[1], pos[2] + 60]
    fan = {"around": {"n": 64, "length": 6000}}
    found = cast([eye], ignore=actors, fields=["formId"], repeat=32, **fan)["formId"]
    i = next((i for i, ids in enumerate(found) if len(ids) >= 9 and None not in ids[:9]), None)
    if i is None:
        pytest.skip("no ray with 9 reference hits here")
    ignore = sorted({*actors, *filter(None, found[i])})
    hit = cast([eye], ignore=ignore, **fan)["rays"][i]
    assert hit["hit"] is False and hit["exhausted"] is True and hit["skipped"] == 8, hit
    assert cast([eye], ignore=ignore, repeat=4, fields=["exhausted"], **fan)["exhausted"][i] == [True]


def test_fields_match_the_object_reply(cast, pos, actors):
    rays = [down(pos), [pos[0], pos[1], pos[2] + 50, pos[0], pos[1], pos[2] + 60]]
    full = cast(rays, ignore=actors)["rays"]
    columns = cast(rays, ignore=actors, fields=["hit", "blocked", "z", "formId"])
    assert "rays" not in columns and columns["count"] == 2
    assert columns["hit"] == [r["hit"] for r in full]
    assert columns["blocked"] == [r["hit"] or r["exhausted"] for r in full]
    assert columns["z"] == [r["point"][2] if r["hit"] else None for r in full]
    assert columns["formId"] == [r["formId"] for r in full]


def test_repeat_lists_every_hit_along_the_ray(cast, pos, actors):
    ray = down(pos, 3000)
    zs = cast([ray], ignore=actors, fields=["z"], repeat=16)["z"][0]
    assert zs and zs == sorted(zs, reverse=True), zs
    start, by_hand = ray[:3], []
    while len(by_hand) < 16:
        hit = cast([start + ray[3:]], ignore=actors)["rays"][0]
        if not hit["hit"]:
            break
        by_hand.append(hit["point"][2])
        start = [ray[0], ray[1], hit["point"][2] - 2]
    assert zs == pytest.approx(by_hand, abs=0.5)


def test_around_matches_explicit_rays(cast, pos, actors):
    eye = [pos[0], pos[1], pos[2] + 100]
    explicit = [
        eye + [eye[0] + 3000 * math.sin(a), eye[1] + 3000 * math.cos(a), eye[2]]
        for a in (2 * math.pi * i / 8 for i in range(8))
    ]
    got = cast([eye], ignore=actors, around={"n": 8, "length": 3000}, fields=["distance"])["distance"]
    want = cast(explicit, ignore=actors, fields=["distance"])["distance"]
    assert [d is None for d in got] == [d is None for d in want]
    assert [d for d in got if d is not None] == pytest.approx([d for d in want if d is not None], abs=0.5)


@pytest.mark.parametrize("args", [{"rays": []}, {"ignore": ["NoSuchEditorId_dvb_test"]}], ids=["no-rays", "unresolved-ignore"])
def test_rejects_bad_arguments(client, cast, pos, args):
    status, body = client.call("inspect", {"kind": "ray", "rays": [down(pos)], **args})
    assert status == 400, body
