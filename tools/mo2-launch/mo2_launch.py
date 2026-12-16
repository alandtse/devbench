"""
Client for the `devbench_launch.py` MO2 plugin: ask the MO2 that manages a game to start one
of its executables, or to describe itself.

  python mo2_launch.py fo4vr info
  python mo2_launch.py fo4vr run
  python mo2_launch.py fo4 run ["Creation Kit"] [--timeout 5] [-- args for the executable...]

`run` without a title starts the instance's script-extender loader (`info` shows it as "default").
Arguments after `--` replace the executable's configured ones; with none, MO2 uses the configured.
Prints the plugin's JSON answer. `run` answers once MO2 has the request, before the program is
up: wait for the game itself (devbench `ping`). Exit codes: 0 ok, 1 the plugin refused or failed,
2 no MO2 serves that game's pipe (that MO2 is closed or lacks the plugin), 3 no answer in time.
"""

import argparse
import json
import sys
import threading
import time

ALIASES = {"fo4": "mo2-fallout4", "fo4vr": "mo2-fallout4vr"}
ERROR_PIPE_BUSY = 231


def pipe_name(game: str) -> str:
    """
    Maps a game alias (`fo4`, `fo4vr`), a game short name (`Fallout4VR`) or a full pipe name
    (`mo2-fallout4vr`) to the plugin's pipe name.
    """
    key = game.lower().replace(" ", "")
    if key in ALIASES:
        return ALIASES[key]
    return key if key.startswith("mo2-") else "mo2-" + key


def open_pipe(name: str, attempts: int = 10):
    """
    Opens the named pipe, retrying briefly while the server is busy with another client.
    """
    path = "\\\\.\\pipe\\" + name
    for _ in range(attempts):
        try:
            return open(path, "r+b", buffering=0)
        except OSError as e:
            if getattr(e, "winerror", None) != ERROR_PIPE_BUSY:
                raise
            time.sleep(0.1)
    return open(path, "r+b", buffering=0)


def request(name: str, payload: dict, timeout: float) -> dict:
    """
    Sends one JSON request line and returns the JSON answer. Raises FileNotFoundError when
    nothing serves the pipe, TimeoutError when no answer arrives within `timeout` seconds,
    OSError for other pipe failures and ValueError for an answer that is missing or not JSON.
    """
    pipe = open_pipe(name)
    result: dict = {}

    def exchange() -> None:
        try:
            pipe.write((json.dumps(payload) + "\n").encode("utf-8"))
            data = bytearray()
            while b"\n" not in data:
                chunk = pipe.read(4096)
                if not chunk:
                    break
                data += chunk
            if b"\n" not in data:
                raise ValueError(f"the connection closed without a complete answer ({len(data)} bytes)")
            result["answer"] = json.loads(bytes(data).split(b"\n", 1)[0].decode("utf-8"))
        except Exception as e:  # noqa: BLE001 - reported to the caller
            result["error"] = e

    worker = threading.Thread(target=exchange, daemon=True)
    worker.start()
    worker.join(timeout)
    if worker.is_alive():
        # The worker stays blocked in read(); the process exits with it (daemon thread).
        raise TimeoutError(f"no answer on pipe {name} within {timeout:g}s (is MO2 showing a dialog?)")
    pipe.close()
    if "error" in result:
        raise result["error"]
    return result["answer"]


def split_argv(argv: list[str]) -> tuple[list[str], list[str]]:
    """
    Splits the command line at the first `--`: the client's own arguments before it, the
    executable's arguments after it (kept verbatim, a later `--` included).
    """
    if "--" in argv:
        i = argv.index("--")
        return argv[:i], argv[i + 1 :]
    return argv, []


def main(argv: list[str]) -> int:
    """
    Parses the command line, sends the request and prints the answer as JSON; every failure
    is printed as {"ok": false, "error": ...} and returned as the documented exit code.
    """
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("game", help="fo4, fo4vr, a game short name, or a pipe name")
    parser.add_argument("cmd", choices=["info", "run"])
    parser.add_argument("title", nargs="?", help="executable title, for run (default: the script-extender loader)")
    parser.add_argument("--timeout", type=float, default=30.0, help="seconds to wait for MO2's answer")
    own, exe_args = split_argv(argv)
    opts = parser.parse_args(own)

    payload: dict = {"cmd": opts.cmd}
    if opts.cmd == "run":
        if opts.title:
            payload["title"] = opts.title
        payload["args"] = exe_args

    name = pipe_name(opts.game)
    try:
        answer = request(name, payload, opts.timeout)
    except FileNotFoundError:
        error = f"nothing serves pipe {name}: open that game's MO2 (with the devbench launch plugin)"
        print(json.dumps({"ok": False, "error": error}))
        return 2
    except TimeoutError as e:
        print(json.dumps({"ok": False, "error": str(e)}))
        return 3
    except (OSError, ValueError) as e:
        print(json.dumps({"ok": False, "error": f"pipe {name}: {type(e).__name__}: {e}"}))
        return 1
    print(json.dumps(answer, indent=2))
    return 0 if answer.get("ok") else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
