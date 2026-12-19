# Frame probes

Record named scalar values once per engine frame into a ring buffer and read them back as CSV or JSON.
Built for judging fast motion (grass flutter in storms) where a screenshot burst is too slow and too noisy:
a probe costs a few floats per frame, so there is no encoding cost and no resolution dependence, and the
series gives a real frequency spectrum.

## Why a probe and not a burst

`capture action=burst` kept 4 of 72 frames at 2560x1440 because PNG encoding is slower than presentation. A
probe samples a value the plugin already has, so it avoids that cost. A frame the clock tick never observes
still gets no row; `missedFrames` counts those.

## Who owns what

- devbench owns the recorder: the ring buffer, the frame clock, the export and the `probe` tool.
- A plugin owns its values. It registers a sampler through the C-ABI and decides what the number means.
  Open Shaders registers the grass spring field's flutter term (`Response.w`) at fixed world points.

## C-ABI

Appended to `IDevBenchInterface001` after `ClearNotice`; call only when `GetBuildNumber() >= 14200`.

```cpp
// Called on the main thread once per engine frame while the probe is recorded. Must be fast and
// must not block. Write the value and return true; return false when there is no value this frame.
// a_sourceFrame is the engine frame the value was measured on: a GPU readback that lands a few
// frames late reports the frame it describes. `read` shows that frame only with `includeSource=true`; by default each
// value sits at the row's sampling frame, so the series is shifted. Leave it untouched
// (it starts as the current frame) when the value is current.
using ProbeFn = bool (*)(void* a_ctx, float* a_value, std::int32_t* a_sourceFrame);

virtual bool RegisterProbe(const char* a_name, const char* a_description, ProbeFn a_sampler, void* a_ctx) = 0;
virtual bool UnregisterProbe(const char* a_name) = 0;
```

- `a_name`: 1 to 64 characters from `A-Z a-z 0-9 _ . : -`. Prefix with the plugin, for example
  `openshaders.grass.flutter.p0`.
- `RegisterProbe` returns false if the name already existed (the sampler is replaced) or the name is invalid.
- At most 32 probes may be registered.
- A sampler must stay valid until `UnregisterProbe`, which returns only after a sampler call in flight on
  another thread has finished, so the context may be freed on return. Unregistering during a recording ends
  that column for the rest of that recording, even if the name is registered again; its rows stay in the
  buffer. Registering an existing name swaps the sampler in place and keeps its column.

## Tool: `probe`

| action  | arguments                                                                                   | result                                                            |
| ------- | ------------------------------------------------------------------------------------------- | ----------------------------------------------------------------- |
| `list`  | none                                                                                        | registered probes (`name`, `description`) and the recording state |
| `start` | `names` (default every registered probe), `frames` (ring capacity, default 3600, max 36000) | recording started; refused with 409 while one runs                |
| `stop`  | optional `recordingId`                                                                      | recording stopped; the buffer is kept                             |
| `read`  | `format` (`json` default, or `csv`), `sinceFrame`, `limit`                                  | rows with `frame > sinceFrame`, oldest first                      |
| `clear` | optional `recordingId`                                                                      | empties the buffer; refused while recording                       |

A row is `frame` (engine frame counter), `gameMs` (devbench game clock, which honors time scale and the fixed
step), then one value per probe. A probe with no value this frame reads `null` in JSON and empty in CSV.
With `includeSource=true`, each probe also gets a `<name>.srcFrame` column.

`start` returns a `recordingId`. `stop`, `read` and `clear` take it optionally and answer 409 when it is no
longer the current recording, so a client resuming late cannot act on a recording another client started.
Integer arguments are range checked and refused with 400 rather than truncated.

`read` also reports `rows`, `capacity`, `dropped` (rows overwritten by the ring), `missedFrames` (engine frames
that passed with no row, for example a loading screen or a stall), and `recording`.

## Frame clock

Sampling rides `GameClock::Tick`, which already runs once per engine frame on the main thread. Starting a
recording engages the clock; stopping releases it. Rows are therefore one per engine frame the tick observes, in order. A frame it skips has no row; those gaps are
counted in `missedFrames` rather than hidden.

## Not in this change

- A cheaper `capture burst` (hold frames in memory, `subrect`): separate work.
- Video capture: dropped, since compression noise would hide a small-motion signal.
- The spectrum itself: read the CSV and analyze it outside the game.

## Open Shaders side

Read the flutter value into a small staging buffer on its render thread, keep the latest texel values and the
frame each belongs to, and have the sampler copy them out. The sampler runs on the main thread, so it must not
wait on the GPU.
