# View assets

`inspect kind=assets` lists the meshes and textures the current view draws and how much of the picture each one fills.
It reads the running game and changes nothing. Skyrim SE, AE and VR; in VR the view is the one between the eyes, as with
`refs` and `onScreen`.

It is a kind of its own and not an option of `refs` because what it lists are the shapes that are drawn. Much of a view
belongs to no reference (land, distant land and objects, grass, water, sky), and a reference is often many shapes.

## Arguments

| argument        | default | meaning                                                                            |
| --------------- | ------- | ---------------------------------------------------------------------------------- |
| `limit`         | 100     | objects listed, and entries of each summary; 0 to 5000                             |
| `includeHidden` | false   | list objects and shapes that are hidden or too small too; `counts` always has them |
| `files`         | true    | look up where each mesh and texture in the summaries is loaded from                |

## Reply

`schema` is 1. It goes up when a key is renamed, removed or changes meaning; new keys can appear without that.

| key                                | content                                                                                                 |
| ---------------------------------- | ------------------------------------------------------------------------------------------------------- |
| `vr`, `picture`                    | which game; `width` and `height` of the picture used for measuring                                      |
| `counts`                           | `objects`, `shapes`, objects per state, and nodes skipped as `fadedOut`, `switchedOff`, `withoutShader` |
| `sky`                              | `weather`, `lastWeather`, `climate`, and the `share` no solid surface covers                            |
| `cell`                             | the cell the player is in                                                                               |
| `matched`, `returned`, `truncated` | objects before and after `limit`                                                                        |
| `objects`                          | largest share first, see below                                                                          |
| `meshes`, `textures`, `plugins`    | `{ total, truncated, items }`, largest share first                                                      |
| `coverage`                         | `complete`, `truncatedBy`, `nodesVisited`, `notCovered`, `reliability`                                  |

An object has `category`, `ref` and `base` (null for what belongs to no reference; then `node` names the scene node),
`mesh`, `state`, `share`, `drawnShare` (hidden parts included), `behindSeeThrough`, `screen` (as in `refs`, or null) and `shapes`.
Every form carries `plugin`, where it comes from, and `lastPlugin`, the last plugin to override it. Water adds `water`;
land adds `cell` and `landTextures`, each with its texture set and the grass that can grow on it.

A shape has `node`, `shader`, `feature`, `solid`, `state`, `share`, `behindSeeThrough`, `textureSet` (the TXST record, null
when the textures come from the mesh file) and `textures`: `{ slot, path, from, loaded, setPath? }`. `whyUnknown` says why a
shape could not be measured. A shape of an actor has `part`: `{ kind: "worn" | "skin", item, addon, mesh }` or
`{ kind: "head", headPart, headFile, mesh }`; `headFile` is where the game looks for the exported head.

`from` says how a texture's path is known:

| `from`          | the path is                                                                                       |
| --------------- | ------------------------------------------------------------------------------------------------- |
| `texture`       | the name of the texture in the material; `setPath` is added when its texture set names another    |
| `textureSet`    | what the material's texture set names for the slot; most textures in SE have no name of their own |
| `material`      | what an effect material names                                                                     |
| `landTexture`   | what the land texture's record names                                                              |
| `convention`    | the file the game uses for that block of distant land or trees                                    |
| `engineDefault` | null: a plain texture the engine made for a slot without a file, or whose file did not load       |
| null            | unknown, `path` is null; for example a texture made while the game runs                           |

Items of `plugins` are `{ name, share, objects, uses }`: every plugin that made or last changed a record behind what is
seen. `uses` names the records: `ref`, `base`, `worn`, `head`, `textureSet`, `land`, `grass`, `water`, `cell`, `lighting`,
`sky`. Share and objects are 0 for one that only the weather, cell or lighting uses.

Items of `meshes` and `textures` are `{ path, share, objects, slots?, file }`. An NPC's exported head file is in `meshes`. `file` is `{ source, archive? }` with `source`
`loose`, `archive`, `missing` or `other`, and null when it was not looked up. Matching files to mods is left to the caller.

## How far to trust it

devbench draws the real triangles of every shape in view into a small picture of its own, on the processor and off the main
thread, and counts the samples each shape wins.

- `hidden` means solid surfaces cover every sample of it. Of two solid surfaces in exactly the same place, one counts as hidden.
- `visible` and `partly` are upper bounds. Foliage, fences, hair, glass, smoke, fog and water hide nothing here, since
  their holes are not known. `behindSeeThrough` is the share of a solid surface that lies behind foliage-like surfaces or water.
- `tooSmall` covers fewer than two samples, or only its undrawn back faces the camera.
- `outside` is counted but never listed: its bounds touch the view, its triangles do not.
- `sky` is the state of the sky's own shapes; how much sky shows is `share` in the `sky` key.
- `unknown` could not be drawn: grass and distant trees, whose places only the graphics card has, particles, and meshes without vertex
  data in memory. They come with a rectangle where their bounds allow one.
- Near land is drawn from the cell's own height map, since only the graphics card has its vertices.
- Distant land is lowered inside the loaded cells, as the game's shader does, so it does not hide the real ground there.
- Shares in the summaries add up overlapping shapes and stop at 1. A shape that uses one file in several slots counts once.
- A texture a plugin puts in a material without a name is reported under the path it replaced.

In VR each eye sees a little past the edge of the view between the eyes, so what only one eye sees there is missing. The
headset's own HUD panels hang in the scene and are listed as `effect`, in front of everything, hiding nothing.

Things move between a screenshot and this call. To pair the two exactly, stop time first (`tfc 1` in the console).

Not covered: menus, HUD and screen effects, anything a plugin draws outside the scene graph, and in first person the arms and weapon.
`coverage.notCovered` repeats this with counts for the view.

## From a picture to a mod list

This works on a running game, not on an image file: save the reply with the screenshot.

1. Call with `limit` 5000 and check that nothing is truncated and `coverage.complete` is true. That does not cover what is
   `tooSmall`: when `counts.tooSmall` is not 0, call again with `includeHidden` and look up the files of those objects too.
   The summaries leave them out, so they have no `file`; `forms` with `action=asset` checks one path.
2. Look up every `loose` file by its path and every file in a named `archive` by that archive in the mod manager's record of
   which mod owns which file (Vortex: `vortex.deployment.json` in `Data`).
3. A file that is `missing`, `other` or in an `archive` with a null name is unresolved. Search the record, then the archives,
   for its path; a `missing` one may have been made by a plugin while the game ran.
4. Look up every name in `plugins` the same way, then add the masters of those plugins.

What this cannot find, because no file or record in the scene names it: script-extender plugins and their settings
(shader and physics mods, ENB), skeletons, animations, physics files, body slider presets, and plugins overridden by a later one.

## Checked in game

2026-12-31, each list compared with a screenshot of the same view:

- AE 1.7.104: Dragonsreach, and two Whiterun exteriors (inside the gate, and by the stables). References `refs` puts on
  screen but this list lacks were the player, editor markers, lights and two objects at the edge of the picture.
- VR 1.4.15 with SteamVR's null driver: the same two exteriors.
- From inside the gate, in both games, every file and plugin led to a mod through Vortex's manifest, or to the base game and
  its Creation Club plugins.
- A call took 0.06 s indoors and 0.3 to 0.6 s outdoors.

Not checked: SE 1.5.97, and the picture in a real headset.
