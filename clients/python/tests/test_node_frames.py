"""devbench-node-frames-1 files: the header, each frame's transforms, absent nodes, series and gaps."""

import json

import pytest

from devbench import NodeFrames, Transform, parse_node_frames

IDENTITY = [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0]


def node(x, y, z, scale=1.0):
    """A transform in the format's 13 numbers, at x, y, z with no rotation."""
    return [x, y, z, *IDENTITY, scale]


def node_file(names, frames, **header):
    """A node-frames file's text: frames are (frame, tMs, nodes) rows."""
    lines = [json.dumps({"format": "devbench-node-frames-1", "nodes": names, "startFrame": 100, **header})]
    lines += [json.dumps({"frame": f, "tMs": t, "nodes": nodes}) for f, t, nodes in frames]
    return "\n".join(lines) + "\n"


def test_parse_reads_the_header_and_each_frame():
    text = node_file(
        ["HMDNode", "RArm_Hand"],
        [(101, 0, [node(1, 2, 3), node(4, 5, 6, 0.5)]), (102, 11, [node(1, 2, 4), None])],
        root="scene",
    )

    track = parse_node_frames(text)

    assert isinstance(track, NodeFrames)
    assert track.names == ["HMDNode", "RArm_Hand"]
    assert track.start_frame == 100
    assert track.header["root"] == "scene"
    assert [f.frame for f in track.frames] == [101, 102]
    assert track.frames[1].t_ms == 11
    assert track.frames[0].nodes["RArm_Hand"] == Transform(
        pos=(4.0, 5.0, 6.0), rot=((1.0, 0.0, 0.0), (0.0, 1.0, 0.0), (0.0, 0.0, 1.0)), scale=0.5
    )
    assert track.frames[1].nodes["RArm_Hand"] is None


def test_series_is_one_node_in_every_frame():
    track = parse_node_frames(node_file(["Head"], [(1, 0, [node(0, 0, 1)]), (2, 11, [None]), (3, 22, [node(0, 0, 3)])]))

    assert [t.pos[2] if t else None for t in track.series("Head")] == [1.0, None, 3.0]
    with pytest.raises(KeyError):
        track.series("Nope")


def test_gaps_are_where_the_frame_counter_skips():
    frames = [(f, 0, [None]) for f in (10, 11, 12, 59, 60, 62)]

    assert parse_node_frames(node_file(["Head"], frames)).gaps() == [(12, 59), (60, 62)]


def test_a_header_only_file_has_no_frames():
    track = parse_node_frames(node_file(["Head"], []))

    assert track.frames == []
    assert track.gaps() == []


@pytest.mark.parametrize(
    ("text", "message"),
    [
        ("", "empty"),
        ('{"format": "other"}\n', "not a devbench-node-frames-1 file"),
        (node_file(["A", "B"], [(1, 0, [None])]), "frame 1 has 1 nodes, the header names 2"),
        (node_file(["A"], [(1, 0, [[1, 2, 3]])]), "3 numbers, not 13"),
    ],
)
def test_parse_refuses_what_is_not_the_format(text, message):
    with pytest.raises(ValueError, match=message):
        parse_node_frames(text)
