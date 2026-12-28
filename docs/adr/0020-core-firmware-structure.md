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
└── (render.c, later)      pattern × overlay × brightness → SK9822 frames
core/main/                 ESP-IDF
├── pins.h                 all pins in one place
├── encoder.c/.h           PCNT, quadrature x4, glitch filter 1 µs, accum_count
├── storage.c/.h           NVS: odometer (`nvs`), calibration (`cfg`)
└── main.c                 start-up, tasks, backend of core_link
common/src/up_lights.c     end light logic (ADR 0018), already shared with the simulator
```

### Tasks

| Task | CPU | Priority | Period | Work |
|---|---|---|---|---|
| ride | 1 | 20 | 1 ms | read the encoder, odometer, lights; later the render loop |
| link | 0 | 10 | 5 ms | UART1, `core_link`, commands from the dash |
| storage | 0 | 2 | 100 ms | flash writes (odometer, calibration, later settings and presets) |

- The shared state (odometer, lights, calibration history) is guarded by one
  spinlock that is held for a few microseconds only. Flash writes and UART
  writes happen outside of it, so they never delay the ride task (ADR 0003).
- `CONFIG_FREERTOS_HZ=1000` for the 1 ms period. When the strips are driven, the
  frame clock of the render loop replaces the tick as time base of the ride task.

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
   test pattern; measure frame rate and jitter (ADR 0003).
3. **Rendering:** pattern with box filter, overlay, brightness split, current
   limit, end lights (ADR 0011, 0012, 0018), `core/app/render.c` with host tests.
4. **Settings and presets in `cfg`:** LED settings saved 2 s after the last
   change, user presets, preview slot (ADR 0011–0013); replaces `preset_ram.c`.
5. **Ride test** on the scooter: calibration, latency, brake light threshold.

## Consequences

- After step 1 the dash shows real data, and the calibration can be done on the
  scooter before any LED is lit.
- The odometer logic is tested on the host (`core/app/test/test_odometer.c`,
  part of `sh common/test/run.sh`).
- User presets written with the editor are lost on a core restart until step 4.
- A preset in RAM takes ~12 KB of heap on core (no PSRAM, ADR 0007); step 4 reads
  presets from flash on demand instead.
