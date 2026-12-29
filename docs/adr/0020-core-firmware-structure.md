# ADR 0020: core firmware – structure, pins and order of work

- Status: Proposed
- Date: 2026-12-27

## Context

The hardware has arrived (strips, encoder, housing on the swing arm). Until now
core only had a bring-up firmware and two test firmwares
(`core/test/flash_endurance`, `core/test/link_responder`). The behaviour of core
is decided in ADR 0003, 0004, 0009, 0011–0015 and 0018; this ADR fixes how the
firmware is built from that, which pins it uses and in which order it is written.

The same rule as on the dash applies (ADR 0019): logic that does not need the
hardware is platform-independent C and is tested on the host.

## Decision

### Structure

```
core/app/                  platform-independent, unit-tested on the host
├── odometer.c/.h          counts → position_mm, total_mm, trip/total, speed,
│                          save policy, calibration ride (ADR 0009, 0014, 0015)
├── core_link.c/.h         protocol of the core side (ADR 0004)
├── preset_cfg.c/.h        presets and LED settings in flash (ADR 0011–0013)
├── sk9822.c/.h            SK9822 frame encoding (ADR 0003)
└── render.c/.h            pattern × overlay × brightness, current limit, end
                           lights → current and PWM per LED (ADR 0011, 0012, 0018)
core/main/                 ESP-IDF
├── pins.h                 all pins in one place
├── encoder.c/.h           PCNT, quadrature x4, glitch filter 1 µs, accum_count
├── storage.c/.h           NVS: odometer (`nvs`), calibration and presets (`cfg`)
├── strips.c/.h            SPI2/SPI3 with DMA, frame clock (hardware timer)
└── main.c                 start-up, tasks, backend of core_link
common/src/up_lights.c     end light logic (ADR 0018), already shared with the simulator
```

### Tasks

| Task | CPU | Priority | Period | Work |
|---|---|---|---|---|
| ride | 1 | 20 | frame clock | read the encoder, odometer, lights, render, strip output |
| link | 0 | 10 | 5 ms | UART1, `core_link`, commands from the dash, scenes for the renderer, presets and settings (with their flash writes) |
| storage | 0 | 2 | 100 ms | flash writes of odometer and calibration |

- The shared state (odometer, lights, calibration history) is guarded by one
  spinlock that is held for a few microseconds only. Flash writes and UART
  writes happen outside of it, so they never delay the ride task (ADR 0003).
- `CONFIG_FREERTOS_HZ=1000` (1 ms period of step 1). Since step 2 the frame clock
  is the time base of the ride task.

### Frame clock and strip output (step 2)

- A hardware timer (1 µs resolution) wakes the ride task with a fixed period.
  Right after the tick the task reads the encoder, updates the odometer and the
  lights, renders, encodes both frames and queues both SPI transfers (DMA) back
  to back; then it waits for both to finish and for the next tick.
- Period = transfer time of one frame + 150 µs (`FRAME_MARGIN_US`), rounded up to
  50 µs; recomputed when the strip layout changes.
- Frame: 32 zero bits, 32 bits per LED, 32 zero bits and n/2 more clock edges
  (`SK9822_FRAME_BYTES`), SPI mode 0, 10 MHz.
- One transmit buffer per strip is enough: the next frame is rendered only after
  both transfers have finished.
- Step 2 showed a dim test pattern; since step 3 the renderer fills the frames.

Measured in step 2 (CPU at 160 MHz, test pattern) on the S3 without strips
connected, default layout (72 + 2 × 4 LEDs, frame 333 bytes = 266 µs on the
wire), standing:

| Value | Result |
|---|---|
| Frame clock | 450 µs → 2222 fps (stutter 1.8 mm at 4 m/s) |
| Period between two frame starts | 423 … 499 µs in normal operation (once 567 µs right after the start) |
| Tick → both transfers started | ≤ 135 µs |
| Tick → both transfers finished | 409 µs on average, ≤ 450 µs |
| Missed ticks | 0 |

- The frame rate is lower than the ~3700 fps estimated in ADR 0003/0018: the SPI
  driver of ESP-IDF adds ~140 µs per frame (queueing, interrupts) to the 266 µs
  on the wire. Still well below the LED pitch.
- The start of a frame varies by up to ~50 µs (0.2 mm at 4 m/s), far below the
  0.8 ms that ADR 0003 names as visible.
- Possible later: a leaner SPI path (own interrupt handling or one polling
  transfer) to get closer to the wire time. Only if the stutter is visible.

### Pins (ESP32-S3 N16R8 DevKitC-1 clone)

| GPIO | Function | Note |
|---|---|---|
| 4 | encoder A | PCNT; pull-up 1–4.7 kΩ to 3.3 V |
| 5 | encoder B | PCNT; pull-up 1–4.7 kΩ to 3.3 V |
| 17 | UART1 TX → dash GPIO33 | ADR 0006 |
| 18 | UART1 RX ← dash GPIO31 | ADR 0006 |
| 11 | left strip data (SPI2 MOSI) | IO_MUX pin of SPI2 |
| 12 | left strip clock (SPI2 CLK) | IO_MUX pin of SPI2 |
| 13 | right strip data (SPI3 MOSI) | through the GPIO matrix (fine at 10 MHz) |
| 14 | right strip clock (SPI3 CLK) | through the GPIO matrix |

Not used: GPIO35–37 (in-package PSRAM), GPIO19/20 (USB), GPIO0/3/45/46
(strapping), GPIO43/44 (UART0, console). No level shifter: the SK9822 are driven
with 3.3 V signals over a few centimetres (to be checked on the strips; if the
first LED does not read the data reliably, a 74AHCT125 is added).

`ENCODER_REVERSE` in `pins.h` swaps the counting direction if forward counts
down after mounting.

### Rendering (step 3)

`core/app/render.c` follows ADR 0011, 0012 and 0018 and the editor preview
(`tools/preset-editor/render.js`). Decided here:

- **Order and direction:** all LED arrays run from the rear to the front (rear
  end, main part, front end). LED j of the main part covers the ground from
  `position + j × pitch` to `position + (j + 1) × pitch`, and the overlay starts
  at the rear end, as in the editor. With the data input at the rear (default,
  ADR 0018) this is the order on the wire.
- **Position:** the net position of the odometer in µm (ADR 0015); integer
  arithmetic for the segment walk, single-precision floats for the light.
- **Segment walk:** the segment at the rear end is carried over from frame to
  frame, so the cost per frame does not depend on the number of segments.
- **Scene:** everything that only changes with the settings (segments in linear
  light, overlay × global brightness per LED, layout, limit) is prepared by the
  link task in the one of two scene buffers that is not in use (2 × 33 KB) and
  handed to the ride task between two frames. The render loop never waits.
- **Global brightness** is a linear factor, as in the editor: 50 % is half the
  light, which looks brighter than half. A perceptual curve would have to be
  changed in the editor and on core together.
- **No gamma at the output:** the SK9822 dim linearly (current × PWM), so the
  linear value goes to the strip directly ("gamma-encoded" in ADR 0011 does not
  apply to these LEDs). Colours and segment brightness are converted from sRGB
  to linear light when the scene is built.
- **Current and PWM:** per LED the lowest of the 31 current steps that still
  reaches the brightest channel, the rest by PWM (ADR 0012).
- **Current limit:** estimate per frame = 1 mA per LED + 20 mA per colour
  channel at full level, both strips. Above the limit only the pattern is
  scaled down in that frame. The limit is a constant (`LIMIT_MA` = 400 mA, safe
  for a USB port on the bench) until the supply on the scooter is decided; a
  setting on the dash needs a protocol change (ADR 0004).
- **"Try on strip"** (ADR 0013): a pattern sent to the preview slot is shown
  until a pattern is selected.
- **CPU clock 240 MHz** instead of the default 160 MHz.

Measured with the renderer (240 MHz, built-in pattern "Streifen", default
layout, without strips connected, standing):

| Value | Result |
|---|---|
| Frame clock | 450 µs → 2222 fps, unchanged |
| Tick → both transfers started (odometer, lights, render, encode) | 84 µs on average, ≤ 170 µs |
| Tick → both transfers finished | 384 µs on average, ≤ 470 µs |
| Period between two frame starts | 423 … 476 µs |
| Missed ticks | 0 |

The light of a frame therefore leaves ~0.35 ms after the encoder was read
(84 µs + 266 µs on the wire), constant from frame to frame.

### Presets and settings in flash (step 4)

`core/app/preset_cfg.c` replaces the RAM store of step 1 on core. It keeps the
rules and slot numbers of `dash/app/preset_ram.c` (which stays the store of the
demo core and the simulator). Decided here:

- **Where:** NVS namespace `preset` in the partition `cfg`, one blob per user
  slot (`p16` … `p47`, `o8` … `o15`) and one for the settings (`set`). Reached
  through a key/blob interface, so the logic is tested on the host with a fake.
- **Blob of a slot:** version, present flag, revision, name (16 bytes), then
  the segment count and the packed segments (pattern, ≤ 12.3 KB) or the 8
  overlay bytes. A deleted slot keeps a 4-byte blob with its revision counter,
  so a new preset in the slot gets a new revision, also after a restart.
- **Settings blob (11 bytes):** version, global brightness, active pattern and
  overlay slot, strip layout, light brightness, brake light on/off and
  threshold. Switching states (signals, light on) are not stored (ADR 0018).
- **In RAM:** an index of the user slots (name, revision, pattern length,
  overlay values), the settings and the pattern being tried (~14 KB together).
  A pattern is read from flash when it is selected, requested or changed.
- **When flash is written:** a preset saved or deleted from the editor at once
  (the ACK carries the result; a failed write leaves the slot as it was).
  Settings, active slots and overlay sliders 2 s after the last change
  (ADR 0012): one drag gives one write. An overlay being dragged changes its
  revision with every step in RAM; only the last one is written.
- **Who writes:** the link task, not the storage task: the preset logic then
  needs no locking, and the answer to the dash can wait for the result. A write
  delays STATUS by a few milliseconds, far below the 500 ms timeout.
- **`preset_list_rev`** is derived from the stored revision counters, so it
  changes with every write and does not start again after a restart.
- **Damaged or unknown blobs** count as empty slots, an active slot that no
  longer exists falls back to slot 0, settings out of range are clamped.
- **Write errors** set bit 1 of `error_bits` (ADR 0004) until the next write
  succeeds.

Not checked yet: how long the render loop stops while the flash is written
(flash operations halt code that runs from flash on both CPUs). To be measured
with an odometer save while the strips run.

### Connectors on the core housing

Two round connectors (SP13 type) that cannot be swapped: 4 pins for supply and
UART, 5 pins for the strip signals. Pin 1 is GND on both. The round socket on
the dash housing has the same assignment as connector 1 (cable wired 1:1).

Connector 1, 4 pins – supply and UART (core ↔ dash):

| Pin | Signal | core (S3) | dash (P4) |
|---|---|---|---|
| 1 | GND | GND | GND |
| 2 | 5 V | 5 V pin | 5 V from the power bank |
| 3 | core TX → dash RX | GPIO17 | GPIO33 |
| 4 | dash TX → core RX | GPIO18 | GPIO31 |

Connector 2, 5 pins – strip signals:

| Pin | Signal | core (S3) |
|---|---|---|
| 1 | GND | GND |
| 2 | left strip data | GPIO11 |
| 3 | left strip clock | GPIO12 |
| 4 | right strip data | GPIO13 |
| 5 | right strip clock | GPIO14 |

Cable of connector 1: Cat6 patch cable (stranded wires, ~100 Ω per twisted pair).
Every signal shares its pair with a GND wire; TX and RX are never in one pair.

| Pair | Wire 1 | Wire 2 |
|---|---|---|
| 1 | core TX → dash RX (pin 3) | GND (pin 1) |
| 2 | dash TX → core RX (pin 4) | GND (pin 1) |
| 3 | 5 V (pin 2) | GND (pin 1) |
| 4 | 5 V (pin 2) | GND (pin 1) |

- All four GND wires are joined on pin 1 at both ends, both 5 V wires on pin 2.
- A shield, if present, is connected to GND at the dash end only.
- With ~100 Ω line impedance and 30–40 Ω output resistance of an ESP32 pin, the
  matching series resistor would be 56–68 Ω; the 100 Ω of ADR 0004 damp slightly
  more, which does not matter at 115200 baud. Either value is fine.

- core is supplied through connector 1. The 5 V of the strips come over separate,
  thicker wires from the handlebar to the other end of the strips, not through
  connector 2; its GND is the reference of the signals.
- 100 Ω in series in each TX line, soldered between the TX pin of the sending
  board and its connector (ADR 0004): one at GPIO17 on core, one at GPIO31 on
  the dash. Optional 33–100 Ω in series in the four strip signals at the S3.
- The cable end that delivers 5 V (from the handlebar) should carry the socket
  contacts, so no live pins are exposed.
- The encoder is soldered inside the housing (GPIO4/5, pull-ups to 3.3 V also
  when it is supplied with 5 V).

### Details decided here

- **Default factor:** 52,360 nm per count (600 PPR encoder, 2,400 counts per
  turn, 40 mm friction wheel) until the first calibration (ADR 0014).
- **Speed:** position difference over the last 50 ms (10 samples of 5 ms). The
  dash smooths further for the display (200–500 ms), the brake light has its own
  filter (ADR 0018).
- **Standing** (for saving on stop, ADR 0009): |speed| ≤ 30 mm/s for 1 s.
- **Trip reset** is stored at once (a user action, not bounded by distance but
  rare). "Save now" is ignored if nothing was travelled since the last save.
- **Odometer record:** one blob (version, total in mm, trip in mm, write counter;
  21 bytes) in namespace `odo` of the partition `nvs`. `total_mm` in STATUS is
  the low 32 bits of the stored total in mm, so it continues after a restart.
- **Calibration:** factor and history as one blob in namespace `calib` of the
  new partition `cfg` (512 KB, appended to the partition table; the positions of
  `nvs`, the app and `flashtest` are unchanged).
- **No automatic erase** of an NVS partition that fails to initialise: this would
  delete the odometer. core then runs without storing and reports it in the new
  `error_bits` of STATUS: bit 0 odometer storage, bit 1 `cfg` storage (ADR 0004).

### Order of work

1. **Encoder, odometer, calibration, link** (this step): real distance and speed
   on the dash, odometer and calibration stored. Presets and LED settings still in
   RAM (`dash/app/preset_ram.c`, built-in presets only survive a restart), the
   strips are dark.
2. **Strip output:** SK9822 frames on SPI2/SPI3 with DMA, fixed frame clock,
   test pattern; measure frame rate and jitter (ADR 0003). Done except for the
   check with real strips (signal levels at 3.3 V, 10 MHz on the real wiring).
3. **Rendering:** pattern with box filter, overlay, brightness split, current
   limit, end lights (ADR 0011, 0012, 0018), `core/app/render.c` with host tests.
   Done except for the check with real strips.
4. **Settings and presets in `cfg`:** LED settings saved 2 s after the last
   change, user presets, preview slot (ADR 0011–0013); replaces `preset_ram.c`.
   Done; tested on the host, on the device only the start-up so far.
5. **Ride test** on the scooter: calibration, latency, brake light threshold.

## Consequences

- After step 1 the dash shows real data, and the calibration can be done on the
  scooter before any LED is lit.
- The odometer logic is tested on the host (`core/app/test/test_odometer.c`,
  part of `sh common/test/run.sh`).
- Since step 4 user presets and LED settings survive a restart of core.
