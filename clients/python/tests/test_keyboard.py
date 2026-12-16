"""
Keyboard and mouse: the arguments each call sends as its owner, chords as balanced sequences, release on exit (also
when the block fails), the cursor answers, button names, and a drag that releases its button when a move fails.
"""

import pytest

import devbench.keyboard
from devbench import DevbenchError, Keyboard, Mouse


class _Input:
    """
    A scripted input tool: records each call; refuse makes an action answer 409; the cursor follows move, and a move
    away from the origin answers 400 while bad_moves is set.
    """

    def __init__(self):
        self.calls = []
        self.refuse = set()
        self.keyboard = {"available": True, "ready": True, "keys": [{"key": "W", "scancode": 17}]}
        self.cursor = {"x": 0, "y": 0, "min": [0, 0], "max": [1920, 1080], "registeredCursors": 1}
        self.bad_moves = False

    def __call__(self, args):
        self.calls.append(args)
        action = args.get("action")
        if action in self.refuse:
            return 409, {"ok": False, "error": f"{action} refused"}
        if action == "capabilities":
            return {"capabilities": {"keyboard": self.keyboard}}
        if args.get("device") == "mouse" and action in ("move", "status"):
            if action == "move" and self.bad_moves and args["x"] > 0:
                return 400, {"ok": False, "error": "bad move"}
            if action == "move":
                self.cursor = {**self.cursor, "x": int(args["x"]), "y": int(args["y"])}
            return {"device": "mouse", "action": action, "cursor": self.cursor}
        if action == "status":
            return {"device": "keyboard", "held": [{"key": "W", "owner": "e2e"}]}
        return {"ok": True}

    def sent(self):
        """Each call without the owner, which test_owner checks once."""
        return [{key: value for key, value in call.items() if key != "owner"} for call in self.calls]


@pytest.fixture
def tool(fake):
    script = _Input()
    fake.tools["input"] = script
    return script


@pytest.fixture
def slept(monkeypatch):
    """The waits drag made, without waiting."""
    waits = []
    monkeypatch.setattr(devbench.keyboard.time, "sleep", waits.append)
    return waits


def test_owner_goes_on_every_call(bench, tool):
    keyboard = Keyboard(bench, "e2e")
    keyboard.tap("W")
    Mouse(bench, "e2e").click()
    assert [call["owner"] for call in tool.calls] == ["e2e", "e2e"]


def test_ready_and_keys_read_the_keyboard_capability(bench, tool):
    keyboard = Keyboard(bench, "e2e")
    assert keyboard.ready()
    assert keyboard.keys() == {"W": 17}
    tool.keyboard = {"available": True, "ready": False}
    assert not keyboard.ready()


def test_key_actions_send_the_tool_arguments(bench, tool):
    keyboard = Keyboard(bench, "e2e")
    keyboard.tap("W")
    keyboard.tap("tab", duration_ms=100)
    keyboard.down("leftShift", max_hold_ms=2000)
    keyboard.up("leftShift")
    keyboard.type("Frik")
    assert tool.sent() == [
        {"device": "keyboard", "action": "tap", "key": "W"},
        {"device": "keyboard", "action": "tap", "key": "tab", "durationMs": 100},
        {"device": "keyboard", "action": "down", "key": "leftShift", "maxHoldMs": 2000},
        {"device": "keyboard", "action": "up", "key": "leftShift"},
        {"device": "keyboard", "action": "type", "text": "Frik"},
    ]


def test_chord_presses_in_order_and_releases_in_reverse(bench, tool):
    Keyboard(bench, "e2e").chord(["leftControl", "S"], 80)
    assert tool.sent()[0]["events"] == [
        {"action": "down", "key": "leftControl"},
        {"action": "down", "key": "S"},
        {"action": "wait", "durationMs": 80},
        {"action": "up", "key": "S"},
        {"action": "up", "key": "leftControl"},
    ]
    with pytest.raises(ValueError):
        Keyboard(bench, "e2e").chord([])


def test_hold_is_a_one_key_chord(bench, tool):
    Keyboard(bench, "e2e").hold("W", 1000)
    assert tool.sent()[0]["events"] == [
        {"action": "down", "key": "W"},
        {"action": "wait", "durationMs": 1000},
        {"action": "up", "key": "W"},
    ]


def test_held_reads_status(bench, tool):
    assert Keyboard(bench, "e2e").held() == [{"key": "W", "owner": "e2e"}]


def test_exit_releases_all(bench, tool):
    with Keyboard(bench, "e2e") as keyboard:
        keyboard.down("W")
    assert tool.sent()[-1] == {"device": "keyboard", "action": "releaseAll"}


def test_exit_on_an_exception_releases_and_keeps_the_exception(bench, tool):
    tool.refuse.add("releaseAll")
    with pytest.raises(RuntimeError, match="the test failed"):
        with Mouse(bench, "e2e") as mouse:
            mouse.down()
            raise RuntimeError("the test failed")
    assert tool.sent()[-1]["action"] == "releaseAll"


def test_a_refused_release_raises_without_an_exception(bench, tool):
    tool.refuse.add("releaseAll")
    with pytest.raises(DevbenchError):
        with Keyboard(bench, "e2e"):
            pass


def test_mouse_buttons_and_cursor(bench, tool):
    mouse = Mouse(bench, "e2e")
    assert mouse.move(100, 200)["x"] == 100
    assert mouse.cursor()["y"] == 200
    mouse.click("right", duration_ms=80)
    mouse.down("middle", max_hold_ms=1000)
    mouse.up("middle")
    assert tool.sent()[2:] == [
        {"device": "mouse", "action": "click", "button": "right", "durationMs": 80},
        {"device": "mouse", "action": "down", "button": "middle", "maxHoldMs": 1000},
        {"device": "mouse", "action": "up", "button": "middle"},
    ]
    with pytest.raises(ValueError):
        mouse.click("back")
    assert len(tool.calls) == 5


def test_click_at_moves_then_clicks(bench, tool):
    Mouse(bench, "e2e").click_at(10, 20)
    assert [(call["action"], call.get("x")) for call in tool.sent()] == [("move", 10), ("click", None)]


def test_drag_moves_in_steps_between_down_and_up(bench, tool, slept):
    cursor = Mouse(bench, "e2e").drag((0, 0), (100, 50), steps=4, step_ms=20)
    actions = [call["action"] for call in tool.sent()]
    assert actions == ["move", "down", "move", "move", "move", "move", "up"]
    assert [(call["x"], call["y"]) for call in tool.sent() if call["action"] == "move"][1:] == [
        (25, 12.5),
        (50, 25),
        (75, 37.5),
        (100, 50),
    ]
    assert cursor["x"] == 100
    assert slept == [0.02] * 6


def test_drag_releases_its_button_when_a_move_fails(bench, tool, slept):
    tool.bad_moves = True
    with pytest.raises(DevbenchError, match="bad move"):
        Mouse(bench, "e2e").drag((0, 0), (10, 10), steps=2)
    assert tool.sent()[-1] == {"device": "mouse", "action": "up", "button": "left"}
