"""
MO2 plugin: start one of the instance's configured executables on request from a local pipe.

Install by copying this file into an instance's `plugins\\` folder and restarting that MO2.
Each MO2 serves the pipe `mo2-<game short name>` (`mo2-fallout4`, `mo2-fallout4vr`), so a
request reaches the instance that manages that game, whichever MO2 was started first. MO2's
own `moshortcut://` command line cannot do that: it forwards to the first MO2 started.

Protocol: one JSON line in, one JSON line out, then the server closes the connection.
  {"cmd": "info"}                             -> game, instance, profile, executables, default
  {"cmd": "run", "title": "F4SE", "args": []} -> {"ok": true, "title": "F4SE", "launching": true}
`run` without a title starts the default: the one executable whose binary is a script-extender
loader (`f4se_loader.exe`, `f4sevr_loader.exe`, ...); it is refused when there is none or several.
`run` answers before MO2 starts the program, so a failed start shows only in MO2 (log, dialog);
wait for the program itself (devbench `ping`) to know it came up. A second `run` is refused
until MO2 stops waiting on the first program (`info` shows it as "launching").
Errors answer {"ok": false, "error": "..."}. The client is `mo2_launch.py` next to this file.
"""

import ctypes
import json
import os
import time
from typing import Optional

import mobase
from PyQt6.QtCore import QCoreApplication, QSettings, QTimer, qInfo, qWarning
from PyQt6.QtNetwork import QLocalServer, QLocalSocket

LOG_PREFIX = "[devbench launch]"
MAX_REQUEST_BYTES = 64 * 1024
ALLOW_ARGS = "allow_arguments"
# Binaries `run` starts when the request names no title.
LOADER_BINARIES = {"f4se_loader.exe", "f4sevr_loader.exe", "skse64_loader.exe", "sksevr_loader.exe"}

_kernel32 = ctypes.windll.kernel32
_kernel32.GetProcessId.argtypes = [ctypes.c_void_p]
_kernel32.GetProcessId.restype = ctypes.c_uint32


def _quote(arg: str) -> str:
    """
    Quotes one argument for MO2, which joins `startApplication`'s list with plain spaces into
    the command line: an empty argument, or one with whitespace, is wrapped in double quotes
    unless it already is. Inner quotes are escaped and trailing backslashes doubled, since
    Windows reads `\\"` as a literal quote (`"C:\\dir\\"` would swallow its closing quote).
    """
    if arg and not any(c.isspace() for c in arg):
        return arg
    if len(arg) >= 2 and arg[0] == arg[-1] == '"':
        return arg
    body = arg.replace('"', '\\"')
    trailing = len(body) - len(body.rstrip("\\"))
    return '"' + body + "\\" * trailing + '"'


def _handle_value(handle: object) -> Optional[int]:
    """
    Reads `startApplication`'s result as a Windows HANDLE value; None when nothing started.
    The binding hands the HANDLE over as an integer, 0 / -1 for a failed start.
    """
    try:
        value = int(handle)  # type: ignore[call-overload]
    except (TypeError, ValueError):
        return None
    return None if value in (0, -1, 0xFFFFFFFFFFFFFFFF) else value


class DevbenchLaunch(mobase.IPlugin):
    def __init__(self):
        super().__init__()
        self._organizer: Optional[mobase.IOrganizer] = None
        self._server: Optional[QLocalServer] = None
        self._pipe = ""
        self._clients: dict[QLocalSocket, bytearray] = {}
        # Title of the program a `run` started, until MO2 stops waiting on it.
        self._launching: Optional[str] = None

    def init(self, organizer: mobase.IOrganizer) -> bool:
        self._organizer = organizer
        # The managed game is only known once the UI is up, so the pipe opens there.
        organizer.onUserInterfaceInitialized(lambda _window: self._listen())
        return True

    def name(self) -> str:
        return "devbench launch"

    def author(self) -> str:
        return "ArthurHub"

    def description(self) -> str:
        return (
            "Serves a local pipe (mo2-<game>) that starts this instance's configured "
            "executables, so tools can launch the game through the right MO2."
        )

    def version(self) -> mobase.VersionInfo:
        return mobase.VersionInfo(1, 0, 0, mobase.ReleaseType.FINAL)

    def settings(self) -> list:
        return [
            mobase.PluginSetting(
                ALLOW_ARGS,
                "Let a launch request replace an executable's configured arguments",
                False,
            )
        ]

    def _listen(self) -> None:
        """
        Opens the pipe named after the managed game. Windows lets two servers share a pipe
        name, so a name another MO2 already serves is left to it rather than shared.
        """
        game = self._organizer.managedGame()
        self._pipe = "mo2-" + game.gameShortName().lower().replace(" ", "")

        probe = QLocalSocket()
        probe.connectToServer(self._pipe)
        if probe.waitForConnected(200):
            probe.abort()
            qWarning(f"{LOG_PREFIX} pipe {self._pipe} is served by another MO2; not listening")
            return

        server = QLocalServer()
        server.setSocketOptions(QLocalServer.SocketOption.UserAccessOption)
        if not server.listen(self._pipe):
            qWarning(f"{LOG_PREFIX} cannot listen on {self._pipe}: {server.errorString()}")
            return
        server.newConnection.connect(self._onNewConnection)
        self._server = server
        qInfo(f"{LOG_PREFIX} listening on pipe {self._pipe}")

    def _onNewConnection(self) -> None:
        """
        Takes each new client connection, with an empty request buffer, until it disconnects.
        """
        while self._server.hasPendingConnections():
            sock = self._server.nextPendingConnection()
            self._clients[sock] = bytearray()
            sock.readyRead.connect(lambda s=sock: self._onReadyRead(s))
            sock.disconnected.connect(lambda s=sock: self._drop(s))

    def _drop(self, sock: QLocalSocket) -> None:
        self._clients.pop(sock, None)
        sock.deleteLater()

    def _onReadyRead(self, sock: QLocalSocket) -> None:
        """
        Buffers a request until its newline, answers it and closes the connection; a connection
        is answered once, whatever else it sends. Runs on MO2's main thread (the server's
        signals), as `startApplication` needs.
        """
        buffer = self._clients.get(sock)
        if buffer is None:
            sock.readAll()
            return
        buffer += bytes(sock.readAll())
        if b"\n" not in buffer:
            if len(buffer) > MAX_REQUEST_BYTES:
                self._clients.pop(sock, None)
                self._reply(sock, {"ok": False, "error": "request too long"})
            return
        self._clients.pop(sock, None)
        line = bytes(buffer).split(b"\n", 1)[0]
        try:
            request = json.loads(line.decode("utf-8"))
            if not isinstance(request, dict):
                raise ValueError("request is not a JSON object")
            response = self._handle(request)
        except Exception as e:  # noqa: BLE001 - any failure is the client's answer
            response = {"ok": False, "error": f"{type(e).__name__}: {e}"}
        self._reply(sock, response)

    def _reply(self, sock: QLocalSocket, response: dict) -> None:
        """
        Sends the answer and closes the connection. A client that gave up and disconnected
        has had its socket deleted, and gets nothing.
        """
        try:
            sock.write((json.dumps(response) + "\n").encode("utf-8"))
            sock.flush()
            sock.disconnectFromServer()
        except RuntimeError:
            qWarning(f"{LOG_PREFIX} client left before its answer: {response}")

    def _instanceDir(self) -> str:
        """
        Folder holding the instance's ModOrganizer.ini: MO2's own folder for a portable instance
        (marked by `portable.txt`), else the base directory. `basePath()` alone is wrong when a
        portable instance moves its `base_directory` elsewhere (for example into the game folder).
        """
        app_dir = QCoreApplication.applicationDirPath()
        if os.path.isfile(os.path.join(app_dir, "portable.txt")):
            return app_dir
        return self._organizer.basePath()

    def _executables(self) -> list[dict]:
        """
        The instance's configured executables (title, binary, arguments, workingDirectory),
        read fresh from its ModOrganizer.ini.
        """
        ini = os.path.join(self._instanceDir(), "ModOrganizer.ini")
        settings = QSettings(ini, QSettings.Format.IniFormat)
        executables = []
        count = settings.beginReadArray("customExecutables")
        for i in range(count):
            settings.setArrayIndex(i)
            title = settings.value("title")
            if title:
                executables.append(
                    {key: str(settings.value(key) or "") for key in ("binary", "arguments", "workingDirectory")}
                    | {"title": str(title)}
                )
        settings.endArray()
        return executables

    def _defaultExecutable(self, executables: list[dict]) -> tuple[Optional[dict], str]:
        """
        The executable `run` starts without a title: the only one whose binary is a
        script-extender loader. Returns it and "", or None and why there is no default.
        """
        loaders = [e for e in executables if os.path.basename(e["binary"]).lower() in LOADER_BINARIES]
        if len(loaders) == 1:
            return loaders[0], ""
        if not loaders:
            return None, "no executable runs a script-extender loader"
        return None, "several executables run a script-extender loader: " + ", ".join(repr(e["title"]) for e in loaders)

    def _start(self, exe: dict, args: list[str]) -> None:
        """
        Runs a configured executable through MO2 the way its Run button does, then waits through
        MO2's `waitForApplication` so MO2 keeps its UI locked and runs its finished-run handling
        (Root Builder's cleanup) when the program ends: `startApplication` alone stops tracking
        once an F4SE loader exits. Empty `args` keep the configured arguments; the working
        directory is the configured one or else the binary's folder, which `startApplication`
        leaves empty (a game started outside its folder misses files it opens by relative path).
        Blocks until MO2 stops waiting; the outcome only reaches MO2's log.
        """
        title = exe["title"]
        try:
            profile = self._organizer.profileName()
            cwd = exe["workingDirectory"] or os.path.dirname(exe["binary"])
            qInfo(f"{LOG_PREFIX} starting {title!r} {args or exe['arguments']!r} in {cwd!r}, profile {profile!r}")
            began = time.monotonic()
            handle = _handle_value(self._organizer.startApplication(title, args, cwd, profile))
            if handle is None:
                qWarning(f"{LOG_PREFIX} MO2 did not start {title!r}")
                return
            pid = _kernel32.GetProcessId(handle) or None
            qInfo(f"{LOG_PREFIX} startApplication returned after {time.monotonic() - began:.1f}s (pid {pid})")
            # waitForApplication takes the handle over and closes it.
            began = time.monotonic()
            result = self._organizer.waitForApplication(handle, True)
            qInfo(f"{LOG_PREFIX} waitForApplication returned {result!r} after {time.monotonic() - began:.1f}s")
        except Exception as e:  # noqa: BLE001 - the client has its answer; the log is all that is left
            qWarning(f"{LOG_PREFIX} launching {title!r} failed: {type(e).__name__}: {e}")
        finally:
            self._launching = None

    def _handle(self, request: dict) -> dict:
        """
        Answers one request: `info` describes the instance; `run` checks the title against the
        configured executables (no title: the default loader) and schedules `_start`, answering
        before the launch. Only one launch at a time: `run` is refused until MO2 stops waiting
        on the previous program.
        """
        cmd = request.get("cmd")
        if cmd == "info":
            game = self._organizer.managedGame()
            executables = self._executables()
            default, _ = self._defaultExecutable(executables)
            return {
                "ok": True,
                "pipe": self._pipe,
                "game": game.gameName(),
                "instance": self._instanceDir(),
                "profile": self._organizer.profileName(),
                "executables": [{"title": e["title"], "binary": e["binary"]} for e in executables],
                "default": default["title"] if default else None,
                "launching": self._launching,
            }
        if cmd == "run":
            title = request.get("title")
            args = request.get("args") or []
            if title is not None and (not isinstance(title, str) or not title):
                return {"ok": False, "error": "'title' must be a non-empty string, or left out for the default"}
            if not isinstance(args, list) or not all(isinstance(a, str) for a in args):
                return {"ok": False, "error": "'args' must be a list of strings"}
            if args and not self._organizer.pluginSetting(self.name(), ALLOW_ARGS):
                return {"ok": False, "error": f"arguments are refused; turn on this plugin's {ALLOW_ARGS!r} setting in MO2"}
            if self._launching is not None:
                return {
                    "ok": False,
                    "error": f"{self._launching!r} is still running (or MO2 is still finishing it); retry once it has exited",
                }
            executables = self._executables()
            titles = [e["title"] for e in executables]
            if title is None:
                exe, why = self._defaultExecutable(executables)
                if exe is None:
                    return {"ok": False, "error": f"no default executable ({why}); name a title", "executables": titles}
                title = exe["title"]
            else:
                # startApplication also takes a file path; only configured titles are accepted.
                exe = next((e for e in executables if e["title"] == title), None)
                if exe is None:
                    return {"ok": False, "error": f"no executable titled {title!r}", "executables": titles}
            # With MO2's "lock GUI" setting, startApplication returns only once the program
            # exits, so the answer goes out first and the launch runs on the next event-loop turn.
            self._launching = title
            quoted = [_quote(a) for a in args]
            QTimer.singleShot(0, lambda: self._start(exe, quoted))
            return {"ok": True, "title": title, "launching": True}
        return {"ok": False, "error": f"unknown cmd {cmd!r}; use 'info' or 'run'"}


def createPlugin() -> mobase.IPlugin:
    return DevbenchLaunch()
