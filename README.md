# Timers

Bar-based multi-timer app for Pebble Time 2 (emery, 200x228), built from the
"Timer — v4, alerts & menus" HTML mockup.

## Face

Date / weather (Open-Meteo via pkjs, °F) / 12-hour clock with seconds, then up
to three timer bars sorted by time remaining. Each bar shows total duration
(left), remaining (center, LECO), and finish time (right). The colored fill
sweeps left as time runs out, inverting the text it passes under; tick marks
on the bottom edge show where alerts will fire. Red when ≤1:00 or done. DONE
blinks and holds for 30 s, then the row clears and the others slide up.

Timer colors are assigned per-slot: blue, orange, green; paused bars show a
pause glyph and freeze in place.

## Buttons

- UP/DOWN — select timer
- SELECT — play/pause (on a DONE row: acknowledge/clear)
- hold SELECT — actions: Restart, Alerts, Edit length, Remove
- BACK — presets menu; BACK again exits

Presets rows that match a live timer show a play/pause marker and jump back to
the face instead of starting a duplicate.

## Alerts

Stored as type + value (`PCT 50` or `ABS 60`), resolved against the duration
at fire time, so percent alerts rescale when the length is edited (absolute
alerts that no longer fit get dropped). Listed in firing order. END can be
silenced, not deleted; "repeat until dismissed" re-vibes every 4 s until a
button is pressed. Patterns: short/long/double natively, triple and the END
long×3 as custom VibePatterns.

## Wakeup

One wakeup is kept for the earliest upcoming alert/end across all timers
(rescheduled on every exit), set 2 s early so the app is foreground with a
red countdown banner when the vibe fires. On E_RANGE conflicts it slides
earlier in steps.

## Dev notes

- Build/install: `pebble build && pebble install --emulator emery`
- `press.py` sends real button events (incl. long presses) through the
  phonesim websocket — QEMU monitor `sendkey` can't hold a button and
  replays keys unpredictably. Usage:
  `~/.local/share/uv/tools/pebble-tool/bin/python press.py select:700 down`
- The fill-inversion is two passes of the same draw function: white text on
  the slot layer, black text on a clipped child layer whose frame is the fill
  width (drawn with a negative offset — child layers clip to frame, and
  `layer_set_bounds` origin tricks don't do what you'd hope).
- Emulator persist storage sometimes survives reinstalls, sometimes not;
  don't chase "persistence broken" during iteration.
