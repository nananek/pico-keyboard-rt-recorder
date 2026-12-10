# Recording format

## Version 1 JSON

Recordings persist Pico-captured timing as delta times. The first event's `dt_us` is zero; each following value is the elapsed Pico time since the preceding stored event.

```json
{
  "version": 1,
  "name": "recording-20260901-143512",
  "duration_us": 124202,
  "events": [
    {"dt_us": 0, "report": [0, 0, 11, 0, 0, 0, 0, 0]},
    {"dt_us": 82431, "report": [0, 0, 0, 0, 0, 0, 0, 0]},
    {"dt_us": 41771, "report": [0, 0, 12, 0, 0, 0, 0, 0]}
  ]
}
```

## Rules

- `duration_us` is the timestamp offset of the final event from the first event.
- A version-1 `report` is exactly an 8-byte Boot Keyboard report: modifier, reserved, then six keycodes.
- The recorder receives Pico `timestamp_us` values, chooses the first value as `recording_epoch`, and converts subsequent timestamps to relative offsets. It may then derive `dt_us` for persistence.
- The playback feeder accumulates `dt_us` into monotonic absolute offsets before applying speed scaling and sending `QUEUE_EVENT` messages.
- Names and IDs must be validated before use as filesystem paths. Store atomically so interrupted writes never replace a valid recording with partial JSON.

## Mouse events (format v2, not implemented yet)

Pico now emits `RECORD_EVENT` for a captured relative mouse as
`timestamp_us, report_len = 5, buttons, dx, dy, wheel, pan`, exactly like a
keyboard event but shorter (14-byte payload instead of 17). Version 1 above
defines `report` as exactly 8 bytes and its recorder validates the 17-byte
payload, so a v1 file cannot store a mouse event.

A version-2 JSON must therefore carry the per-event `report_len` (and, for
readability, a kind such as `"mouse_rel"`):

```json
{
  "version": 2,
  "name": "recording-20260901-143512",
  "duration_us": 124202,
  "events": [
    {"dt_us": 0, "report_len": 8, "report": [0, 0, 11, 0, 0, 0, 0, 0]},
    {"dt_us": 1240, "report_len": 5, "report": [1, 12, 0, 0, 0]},
    {"dt_us": 830, "report_len": 5, "report": [0, 0, 0, 0, 0]}
  ]
}
```

Until `zero/app/` is extended, its recorder rejects any `RECORD_EVENT` whose
payload is not 17 bytes with `report_len == 8`: recording with a mouse attached
therefore records nothing on the Zero side and surfaces a protocol error. The
Pico firmware already emits the mouse events; only the Zero-side validator and
persistence need the v2 change. Playback of v2 events needs no Pico change,
because `QUEUE_EVENT` already dispatches on `report_len` (5 = relative mouse).

The persistence format may migrate to a binary representation later, but the playback semantics—Pico-derived capture time and absolute Pico-epoch playback offsets—must remain unchanged.
