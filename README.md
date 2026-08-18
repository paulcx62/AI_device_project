# Voice assistant — multi-board firmware

One codebase, one relay, several devices.

| Device | Env | Role | Started by |
|---|---|---|---|
| M5Stack Core2 + Module ASR + M5GO Bottom2 | `core2` | `ambient` | "Hi Max" wake word |
| Waveshare ESP32-S3 touch LCD | `waveshare_s3` | `handheld` | touch |

```
pio run -e core2 -t upload
pio run -e waveshare_s3 -t upload
```

## Structure

```
platformio.ini          one [env:] per device
include/board.h         the hardware interface — the ONLY place
                        differences are allowed
src/board_core2.cpp     M5Unified + FastLED + M5Unit-ASR
src/board_waveshare.cpp ES8311 + LovyanGFX panel  (STUB)
src/main.cpp            shared
```

Every board file is wrapped in `#ifdef BOARD_*`. PlatformIO compiles every
`.cpp` in `src/` for every environment, so without that guard the Waveshare
file would be compiled into the Core2 build and fail on missing drivers.

## Why LovyanGFX on both

M5GFX is built on LovyanGFX, and LovyanGFX takes a custom panel config for
the Waveshare display. Using it directly on both boards means the orb, the
layout and the status rendering are genuinely **shared code**, not written
twice behind an abstraction. Getting `LGFX_Waveshare` right is the entire
display porting cost.

## Why audio is abstracted but display isn't

`M5.Mic`/`M5.Speaker` and an ES8311 codec driver have genuinely different
shapes — and more importantly the Core2 is **half duplex** (mic and speaker
share one I2S peripheral, so you must stop one to start the other) while the
ES8311 is not. `boardIsFullDuplex()` exists so shared code branches on the
real difference instead of assuming one or the other.

## Migration order

The smoke test in `main.cpp` exists so the board layer can be validated on
hardware before any working firmware is moved. Migrate in this order, keeping
the Core2 building and running at every step — it's the known-good reference:

1. **Smoke test** — screen, touch, LEDs, haptics, battery, wake word
2. **Relay client** — WebSocket, `device.hello`, event parsing
3. **PCM ring** — buffering, back-pressure, prebuffer, playback service
4. **Turn state machine** — recording, VAD ownership, conversation mode
5. **Orb + UI** — rendering, status, sleep

## Constraints worth not rediscovering

These cost real debugging time on the Core2 build. They are properties of the
problem, not of that board, so they apply to every device:

- **Size the audio buffer for the whole response, not for jitter.** OpenAI
  generates speech faster than real time; a 50-second reply arrives in a few
  seconds. Undersized buffers discard the overflow, heard as chunks missing
  from the middle of sentences.
- **Apply back-pressure, don't drop.** When the ring fills, stop reading the
  socket. TCP delays the audio; dropping loses it permanently.
- **Never block inside the WebSocket read path.** Waiting there stops you
  reading the very frames you're waiting for.
- **`playRaw()` does not copy.** The buffer must outlive playback.
- **Rate-limit logging on failure paths.** A line per dropped chunk at 115200
  baud blocks the loop for hundreds of ms — the diagnostic becomes the fault.
- **`output_modalities` takes `["audio"]` OR `["text"]`, never both.**
- **One owner for turn boundaries.** If the relay runs server VAD, the device
  must not also commit; if it doesn't, the device must.
- **A tool call produces two responses.** The first carries a spoken
  acknowledgement plus the call; don't treat its `response.done` as the end
  of the turn.

## device.hello

Sent on connect so the relay knows what it's talking to:

```json
{"type":"device.hello","device":"tabletop-core2",
 "role":"ambient","caps":"screen,touch,mic,speaker,leds,haptics,battery,wakeword"}
```

`caps` decides which tools the relay exposes — no point offering `set_leds` to
a board with no lights. `role` selects the prompt fragment, so an ambient
device and a pocket device can behave differently without separate firmware
logic.
