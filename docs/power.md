# Power consumption

Measurements of a sensor box (Heltec Wireless Tracker v1.1 on the V2 carrier
board, all modules plugged in) with a Nordic PPK2, December 2026. The PPK2
supplied 3.7 V to the battery connector, with no battery fitted. The box was
on the 15-minute interval and did not move between uplinks. All currents are
at 3.7 V.

## Summary

| Stage | Deep sleep | Charge per timer wake-up | Average | 4900 mAh lasts |
|---|---|---|---|---|
| Start | 2.07-2.67 mA, drifting | - | 10.5 mA | 19.4 days |
| Deep-sleep fixes | 0.88 mA | 7.63 C | 9.32 mA | 21.9 days |
| Display lines parked while awake | 0.86 mA | 5.71 C | 7.16 mA | 28.5 days |
| Light sleep before the receive windows | 0.86 mA | 5.57 C | 7.01 mA | 29.1 days |

Average = (charge per wake-up + sleep current x the rest of the 900 s) / 900 s.
None of the changes affect what or how long the box measures.

![20 minutes after power-on](power/overview.png)

## Deep sleep: 0.86 mA

The box itself (board, MicroSD module, accelerometer, regulator) sleeps at
56 uA. The plug-in modules account for the rest:

| Part | Sleep current |
|---|---|
| ESP32-S3 and board | 26 uA |
| Accelerometer, wake on motion, low-power mode | 10 uA |
| Motion wake source (ext0) | 20 uA |
| TSL2591 breakout (blue clone) | 380-740 uA |
| LTR390 (Adafruit), its LED | ~165 uA |
| SCD41, idle | ~150 uA |
| Microphone | ~6 uA |
| Slide switch off: GPIO17 floats | +65 uA |

What the firmware does before deep sleep (`prepareDeepSleep()`), and what each
item was worth:

- **Radio:** RadioLib could leave the SX1262 in standby (+1.8 mA).
  `sleep()` on a radio that is already asleep wakes it and the command is
  lost, so `standby()` comes first.
- **Power switches:** the pins for Vext and the SEN55's boost converter floated
  and switched them partly on (+1-9 mA, drifting). They are now held low.
- **Display lines:** the e-ink's lines floated, and the sleep current crept up
  by a few mA after each refresh. They are now held low, and also need
  `gpio_deep_sleep_hold_en()` because they are digital pads.
- **Button:** as a wake source GPIO0 becomes an RTC pin without a pull-up
  (+127 uA). The RTC pull-up is enabled.
- **Accelerometer:** `Set_X_ODR(12.5)` keeps the LSM6DSR in high-performance
  mode (380 uA). Low-power mode at 12.5 Hz takes 10 uA and still wakes on
  motion.
- **Not done:** holding the radio's SPI lines low costs 650 uA through the
  MicroSD module's pull-ups, so they float, and the pull-ups hold them high.
- **Not done:** the SCD41 is not powered down, because that would reset its
  automatic calibration.

## Awake: 41 s and 5.57 C per timer wake-up

![Timer wake-up](power/timer-wake.png)

| Part of the wake-up | Time | Average | Charge |
|---|---|---|---|
| Boot, settings, SD copy, LoRaWAN session | 1.2 s | 38 mA | 0.04 C |
| SEN55 power-on and reset | 0.3 s | 45 mA | 0.02 C |
| Measurements: 30 s microphone window, SEN55 on | 30.6 s | 170 mA | 5.20 C |
| Uplink (TX) | 0.1 s | 85 mA | 0.01 C |
| Light sleep until RX1 | 4.8 s | 4.9 mA | 0.02 C |
| RX1 with downlink, CSV log | 1.2 s | 48 mA | 0.06 C |
| E-ink refresh | 2.6 s | 85 mA | 0.22 C |
| **Total** | **40.7 s** | **137 mA** | **5.57 C** |

The 30 s measurement window is 93% of the awake charge, and 82% of all charge.
The SEN55 alone draws about 100 mA of it. That window is not shortened:
Sensirion specifies 30 s of start-up for PM readings at low concentrations
(50-100 particles/cm3), and the microphone measures over the same 30 s. The
CO2, temperature, light and UV readings run inside the window and cost no
extra time.

What changed while awake:

![Before and after](power/before-after.png)

- **Display lines:** the colour display, powered by Vext, shares RST, DC, SCK
  and MOSI with the e-ink. With Vext off, a high line fed the colour display,
  and through Vext the GNSS, via its protection diodes: +50 mA for the whole
  wake-up. The lines are now parked low whenever Vext is off and the e-ink is
  not refreshing (`displayBusPark()`).
- **Light sleep:** without help, RadioLib waits for the receive windows (5 s
  to RX1, 1 s more to RX2) with the CPU running at 45 mA. A sleep callback
  (`lwSleep()`) now light-sleeps through those waits at 4.9 mA.
  - **The timing catch:** light sleep stops the crystal timer, and ESP-IDF moves
    `millis()` on using the internal RC oscillator, calibrated over only a few
    cycles. Over 5 s that was 15 ms off once, enough to open RX1 too early and
    miss an SF7 downlink.
  - **The fix:** the callback now times the sleep itself against a 1024-cycle
    calibration, and the receive windows have a 10 ms margin each side
    (`scanGuardA`).

## Power-on and tracking

![Power-on](power/power-on.png)

A power-on (or a button wake-up) differs from a timer wake-up:

- **Join:** it joins the network, which takes 5.4 s at 107 mA.
- **Vext:** Vext stays on for the colour display, and so for the GNSS, for the
  whole cycle (about +60 mA).
- **Two measurements and a tracking uplink:** a Wi-Fi scan of 2.4 s at 286 mA,
  then the tracking uplink, 7.4 s at 234 mA.

The 101 s take 22 C, as much as four timer wake-ups. A tracking uplink by
itself costs about 2.4 C. They only happen on events (power-on, switch-off,
tamper, theft), so they are left out of the battery estimate above.

## Remaining improvements (hardware)

| Change | Saves |
|---|---|
| TSL2591 clone: its regulator oscillates in dropout on 3.3 V. Replace the module (or remove its regulator and feed 3Vo). | 0.4-0.7 mA in sleep, 6-10% of the average |
| LTR390: cut the LED jumper on the Adafruit board | ~0.17 mA in sleep |
| GPIO17 (slide switch): ~10 MOhm pull-down, as R1 is 1 MOhm to 3V3 | 65 uA with the switch off |
| Colour display: its own RST line, or series resistors on the shared lines. During an e-ink refresh RST and DC must be high, and still feed it (~42 mA for 2.5 s). | ~0.1 C per wake-up, ~1.5% |