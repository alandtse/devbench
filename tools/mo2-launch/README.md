# MO2 launch plugin

Lets a script or agent start a game through the right Mod Organizer 2 instance, with that instance's profile and virtual
file system, the same as pressing Run. With it, a mod's redeploy runs unattended: devbench `quit`, wait for the process
to exit, build (the build deploys into the MO2 mod folder), launch through MO2, wait for devbench `ping`.

MO2's own command line can't do this when more than one instance is open: `ModOrganizer.exe "moshortcut://:<title>"`
forwards to the MO2 started first, whichever instance's exe is called, and a title both instances share then runs in
the wrong game without an error.

## Files

- `devbench_launch.py`: the MO2 plugin (a plain `mobase.IPlugin`, MO2 2.5 / PyQt6). Once MO2's UI is up it serves the
  local pipe `mo2-<game short name>`: `mo2-fallout4vr`, `mo2-fallout4`. If another MO2 already serves that name (two
  open instances of one game), it logs a warning and stays off.
- `mo2_launch.py`: the client, standard library only.

## Install

Copy `devbench_launch.py` into each instance's `plugins\` folder and restart that MO2. It appears in Settings → Plugins
as "devbench launch", where it can be disabled. MO2's log shows `[devbench launch] listening on pipe mo2-...`.

## Use

```
python tools/mo2-launch/mo2_launch.py fo4vr info
python tools/mo2-launch/mo2_launch.py fo4vr run
python tools/mo2-launch/mo2_launch.py fo4 run "Creation Kit" --timeout 5 -- -someArg "a path with spaces"
```

`info` answers the game, instance folder, profile, the executables (title and binary) from the instance's
`ModOrganizer.ini`, the `default` one, and the title of a launch MO2 is still waiting on (`launching`).

`run` without a title starts the default: the one executable whose binary is a script-extender loader
(`f4se_loader.exe`, `f4sevr_loader.exe`, `skse64_loader.exe`, `sksevr_loader.exe`). It is refused when the instance has
none or several; name a title then. A title must be one of the configured ones. `run` starts the executable the way
MO2's Run button does:

- the current profile;
- the executable's configured arguments, unless the request gives some (after `--` for the client), which is refused
  until the plugin's `allow_arguments` setting is on in MO2's Settings → Plugins. MO2 joins a request's arguments with
  plain spaces, so the plugin quotes any with whitespace;
- the configured working directory, or else the binary's folder. MO2's `startApplication` leaves an empty one empty,
  and Fallout 4 VR started outside its folder fails to open `Data/F4SE/Plugins/version-1-2-72-0.csv` (BakaFramework's
  error box).

It then waits through MO2's `waitForApplication`. For `f4sevr_loader.exe`, `startApplication` stops tracking once the
loader exits, which leaves MO2 unlocked while the game runs and skips Root Builder's cleanup of the game folder when
it ends. One launch at a time: `run` is refused until MO2 stops waiting on the previous program, so right after a game
exits, retry a refused `run` after a second or two.

`run` answers `{"ok":true,"title":"...","launching":true}` before MO2 starts the program: with MO2's "lock GUI" setting
(`lock_gui=true`), MO2's launch call returns only once the program exits. A failed start therefore shows only in MO2
(its log or a dialog). devbench answers `ping` seconds before the game is ready, so wait for
`MainMenu` in `inspect kind=ui` before sending it anything (a `quit` during loading times out with a 504).

Client exit codes: 0 ok, 1 refused or failed, 2 nothing serves the pipe (that MO2 is closed or lacks the plugin), 3 no
answer within `--timeout` (30 s).

Two MO2 instances open at once share one usvfs instance (`mod_organizer_instance`, created by the MO2 started first):
one instance's usvfs log records the other's launches, and the second MO2 runs with the first one's usvfs settings.
Launches still worked in tests, but keep only the launching game's MO2 open when in doubt.

Protocol, for other clients: write one JSON line to `\\.\pipe\mo2-<game>`, read one JSON line back.
`{"cmd":"info"}`, `{"cmd":"run"}` (the default), `{"cmd":"run","title":"F4SE","args":[]}`; errors answer `{"ok":false,"error":"..."}`.
