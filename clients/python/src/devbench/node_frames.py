"""Per-frame node transforms in devbench's devbench-node-frames-1 format, which Fallout 4's nodes trackStop and
Skyrim's record nodes both write: a header line, then one JSON line per sampled frame.

A node's transform is world space: pos, the 3x3 rotation as rows, and scale. A node absent in a frame is None. frame
is the engine's frame counter, so frames the game did not draw (most of a load) show as gaps in it.
"""

from __future__ import annotations

import json
from dataclasses import dataclass
from itertools import pairwise
from typing import Any

FORMAT = "devbench-node-frames-1"

Vec3 = tuple[float, float, float]


@dataclass(frozen=True)
class Transform:
    """A node's world transform in one frame: position, rotation rows and uniform scale."""

    pos: Vec3
    rot: tuple[Vec3, Vec3, Vec3]
    scale: float


@dataclass(frozen=True)
class NodeFrame:
    """One sampled frame: the engine frame counter, ms since sampling began, and each node's transform or None."""

    frame: int
    t_ms: int
    nodes: dict[str, Transform | None]


@dataclass(frozen=True)
class NodeFrames:
    """
    A whole file: the node names in order, the frame counter when sampling began, the frames, and the header as
    written (Fallout's names the root, Skyrim's the reference's formId).
    """

    names: list[str]
    start_frame: int
    frames: list[NodeFrame]
    header: dict[str, Any]

    def series(self, name: str) -> list[Transform | None]:
        """One node's transform in every frame, in order; KeyError for a name that was not sampled."""
        if name not in self.names:
            raise KeyError(name)
        return [frame.nodes[name] for frame in self.frames]

    def gaps(self) -> list[tuple[int, int]]:
        """
        Each place the frame counter skips between two samples, as (frame before, frame after): frames that were not
        sampled, such as a load's.
        """
        return [(a.frame, b.frame) for a, b in pairwise(self.frames) if b.frame - a.frame > 1]


def _transform(values: list[float] | None) -> Transform | None:
    """A transform from the format's 13 numbers [tx,ty,tz, r00..r22 row by row, scale], or None for null."""
    if values is None:
        return None
    if len(values) != 13:
        raise ValueError(f"a node transform has {len(values)} numbers, not 13")
    v = [float(x) for x in values]
    return Transform(
        pos=(v[0], v[1], v[2]), rot=((v[3], v[4], v[5]), (v[6], v[7], v[8]), (v[9], v[10], v[11])), scale=v[12]
    )


def parse_node_frames(text: str) -> NodeFrames:
    """
    Parse a devbench-node-frames-1 file. A missing or different header, or a frame whose node count does not match
    the header's names, raises ValueError.
    """
    lines = [line for line in text.splitlines() if line.strip()]
    if not lines:
        raise ValueError("an empty node-frames file")
    header = json.loads(lines[0])
    if not isinstance(header, dict) or header.get("format") != FORMAT:
        raise ValueError(f"not a {FORMAT} file (format: {header.get('format') if isinstance(header, dict) else None})")
    names = list(header["nodes"])
    frames = []
    for line in lines[1:]:
        row = json.loads(line)
        values = row["nodes"]
        if len(values) != len(names):
            raise ValueError(f"frame {row['frame']} has {len(values)} nodes, the header names {len(names)}")
        frames.append(
            NodeFrame(
                frame=row["frame"],
                t_ms=row["tMs"],
                nodes={name: _transform(value) for name, value in zip(names, values, strict=True)},
            )
        )
    return NodeFrames(names=names, start_frame=header.get("startFrame", -1), frames=frames, header=header)
