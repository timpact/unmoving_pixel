# Link responder (ADR 0004, 0006, 0019)

Test firmware for the core board (ESP32-S3). It runs the core side of the UART
protocol (`core/app/core_link.c`) with the simulated ride of the PC simulator
(`dash/sim/sim_core.c`) and presets in RAM (`dash/app/preset_ram.c`). The dash
then talks to real hardware over UART before the core firmware exists.

## Wiring

| core (S3) | dash (P4) |
|---|---|
| GPIO17 (TX) | GPIO33 (RX) |
| GPIO18 (RX) | GPIO31 (TX) |
| GND | GND |

## Build and flash

    cd core/test/link_responder
    idf.py set-target esp32s3 build flash monitor

On the dash, switch the demo core off (`idf.py menuconfig` → "dash
(unmoving_pixel)" → "Demo mode: simulated core instead of the UART link" off), then build and flash the dash. The dash
log shows "core connected"; without the link the ride screen shows "--".

User presets live in the RAM of the S3 and are lost on its restart.
