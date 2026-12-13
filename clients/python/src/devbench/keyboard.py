"""The keyboard and mouse through devbench's input tool: keys and mouse buttons queued into the game's own input queue
(window focus does not matter), typed text and the menu cursor (Fallout 4, flat and VR).

Keys and buttons are held as one owner: devbench releases a hold when its lease (max_hold_ms) runs out, on a load and
on a new game, and release_all lets go of every key the owner holds.
"""

from __future__ import annotations

import http.client
import time
from collections.abc import Sequence
from typing import Any, Literal

from devbench.client import Devbench, DevbenchError

# a key as the input tool takes it: a name of the catalog (Keyboard.keys()) or a DirectInput scan code
Key = str | int

Button = Literal["left", "right", "middle"]
_BUTTONS = ("left", "right", "middle")


class _Owned:
    """
    One owner's keys and buttons, released on exit: a context manager whose exit calls release_all, and never hides
    an exception already unwinding.
    """

    def __init__(self, bench: Devbench, owner: str) -> None:
        self.bench = bench
        self.owner = owner

    def __enter__(self) -> _Owned:
        return self

    def __exit__(self, exc_type: type[BaseException] | None, *exc_info: object) -> None:
        if exc_type is None:
            self.release_all()
            return
        try:
            self.release_all()
        except (OSError, http.client.HTTPException, DevbenchError):
            pass  # the exception already unwinding is the failure to report

    def _call(self, device: str, action: str, **args: Any) -> dict[str, Any]:
        return self.bench.tool("input", device=device, action=action, owner=self.owner, **args)

    def release_all(self) -> dict[str, Any]:
        """Let go of every key and mouse button this owner holds; returns devbench's answer."""
        return self._call("keyboard", "releaseAll")


class Keyboard(_Owned):
    """
    devbench's keyboard as one owner. Every call returns once devbench has queued it: tap and sequence once their keys
    are released. The game sees a queued key on its next frame, so read what it did by waiting on the game's state.
    """

    def __enter__(self) -> Keyboard:
        return self

    def capabilities(self) -> dict[str, Any]:
        """The keyboard's capabilities: ready, actions, limits, the key catalog. A missing tool raises DevbenchError."""
        return self.bench.tool("input", action="capabilities").get("capabilities", {}).get("keyboard", {})

    def ready(self) -> bool:
        """Whether devbench can queue keys now (False on a game or runtime without the keyboard device)."""
        caps = self.capabilities()
        return bool(caps.get("available") and caps.get("ready"))

    def keys(self) -> dict[str, int]:
        """The key catalog: name -> DirectInput scan code (mouseLeft / mouseRight / mouseMiddle are 256-258)."""
        return {key["key"]: key["scancode"] for key in self.capabilities().get("keys", [])}

    def tap(self, key: Key, duration_ms: int | None = None) -> dict[str, Any]:
        """Press a key and release it after duration_ms (devbench's 50 when None); returns once it is released."""
        args: dict[str, Any] = {"key": key}
        if duration_ms is not None:
            args["durationMs"] = duration_ms
        return self._call("keyboard", "tap", **args)

    def down(self, key: Key, max_hold_ms: int | None = None) -> dict[str, Any]:
        """
        Hold a key until up, release_all or its lease max_hold_ms (devbench's 5000 when None) runs out. The same owner
        again is idempotent; a key another owner holds raises DevbenchError (409).
        """
        args: dict[str, Any] = {"key": key}
        if max_hold_ms is not None:
            args["maxHoldMs"] = max_hold_ms
        return self._call("keyboard", "down", **args)

    def up(self, key: Key) -> dict[str, Any]:
        """Release a key this owner holds."""
        return self._call("keyboard", "up", key=key)

    def sequence(self, events: Sequence[dict[str, Any]]) -> dict[str, Any]:
        """
        Run a list of {action: tap | down | up | wait, key?, durationMs?, afterMs?} in order and return once it ends.
        devbench checks it first: one that does not release every key it presses is refused whole (DevbenchError).
        """
        return self._call("keyboard", "sequence", events=list(events))

    def hold(self, key: Key, duration_ms: int) -> dict[str, Any]:
        """Hold a key for duration_ms, repeated every frame as a held key is, and return once it is released."""
        return self.chord([key], duration_ms)

    def chord(self, keys: Sequence[Key], duration_ms: int = 50) -> dict[str, Any]:
        """
        Press keys in order (modifiers first: ["leftControl", "S"]), hold them duration_ms, and release them in reverse
        order; returns once all are released.
        """
        if not keys:
            raise ValueError("no key given")
        events: list[dict[str, Any]] = [{"action": "down", "key": key} for key in keys]
        events.append({"action": "wait", "durationMs": duration_ms})
        events += [{"action": "up", "key": key} for key in reversed(keys)]
        return self.sequence(events)

    def type(self, text: str) -> dict[str, Any]:
        """
        Type text into the focused text field (Fallout 4: posted to the game's window as typed characters). A
        character outside the system's code page arrives as '?'. A game without it raises DevbenchError.
        """
        return self._call("keyboard", "type", text=text)

    def held(self) -> list[dict[str, Any]]:
        """The keys held now, by every owner: each with its key (name), scancode, owner, heldForMs and remainingMs."""
        return self.bench.tool("input", device="keyboard", action="status").get("held", [])


def _check_button(button: str) -> None:
    if button not in _BUTTONS:
        raise ValueError(f"button must be one of {', '.join(_BUTTONS)}, not {button!r}")


class Mouse(_Owned):
    """
    devbench's mouse as one owner (Fallout 4): buttons are the keyboard device's mouse keys, so they share its leases
    and release_all; move places the game's menu cursor, in its own pixels (the screen's, from the top left). A real
    mouse moves the cursor on from where move put it.
    """

    def __enter__(self) -> Mouse:
        return self

    def cursor(self) -> dict[str, Any]:
        """The menu cursor: x, y, min, max and registeredCursors (how many menus show it)."""
        return self.bench.tool("input", device="mouse", action="status")["cursor"]

    def move(self, x: float, y: float) -> dict[str, Any]:
        """Put the menu cursor at x, y (clamped to its min / max) and return it as cursor() does."""
        return self._call("mouse", "move", x=x, y=y)["cursor"]

    def click(self, button: Button = "left", duration_ms: int | None = None) -> dict[str, Any]:
        """Press a button and release it after duration_ms (devbench's 50 when None); returns once it is released."""
        _check_button(button)
        args: dict[str, Any] = {"button": button}
        if duration_ms is not None:
            args["durationMs"] = duration_ms
        return self._call("mouse", "click", **args)

    def click_at(self, x: float, y: float, button: Button = "left", duration_ms: int | None = None) -> dict[str, Any]:
        """Move the cursor to x, y, then click there."""
        self.move(x, y)
        return self.click(button, duration_ms)

    def down(self, button: Button = "left", max_hold_ms: int | None = None) -> dict[str, Any]:
        """Hold a button until up, release_all or its lease max_hold_ms (devbench's 5000 when None) runs out."""
        _check_button(button)
        args: dict[str, Any] = {"button": button}
        if max_hold_ms is not None:
            args["maxHoldMs"] = max_hold_ms
        return self._call("mouse", "down", **args)

    def up(self, button: Button = "left") -> dict[str, Any]:
        """Release a button this owner holds."""
        _check_button(button)
        return self._call("mouse", "up", button=button)

    def drag(
        self,
        start: Sequence[float],
        end: Sequence[float],
        *,
        button: Button = "left",
        steps: int = 10,
        step_ms: int = 50,
    ) -> dict[str, Any]:
        """
        Press a button at start, move the cursor to end in steps moves step_ms apart (so the game sees it move over
        several frames), and release it there; the button is released also when a move fails. Returns the cursor.
        """
        if steps < 1:
            raise ValueError("steps must be at least 1")
        self.move(*start)
        time.sleep(step_ms / 1000)
        self.down(button)
        try:
            cursor: dict[str, Any] = {}
            for step in range(1, steps + 1):
                time.sleep(step_ms / 1000)
                t = step / steps
                cursor = self.move(start[0] + (end[0] - start[0]) * t, start[1] + (end[1] - start[1]) * t)
            time.sleep(step_ms / 1000)
        finally:
            self.up(button)
        return cursor
