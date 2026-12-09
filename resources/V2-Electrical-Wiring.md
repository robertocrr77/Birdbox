# Birdbox V2 electrical wiring

[Open the complete V2 electrical diagram (SVG)](V2-Complete-Electrical-Diagram.svg).

This diagram follows the V2 KiCad netlist and includes the direct battery and speaker wiring outside the motherboard. Match terminals to the actual modules before applying power. ESP32 numbers below are GPIO labels.

## Current USB breadboard setup

As of 2026-12-07, the existing breadboard wiring is still in place with the
USB debug build of the motherboard firmware (`main/main.c`) flashed. The ESP32 is powered by USB. The
battery and charger module, external voltage regulator, volume potentiometer,
and main power switch are absent from this setup. The external control LED
remains wired to `3V3_PERIPH`.

The control LED was dark before USB was unplugged. The motherboard firmware reported
that it commanded GPIO22 HIGH from startup, but the microSD initialization
timed out twice. The LED observation refers to the external rail indicator.
Measure 3V3 to GND at the SD module with USB reconnected to verify the switched
rail at the load.

## Power distribution

```text
LiPo + ── TP4056 B+                  TP4056 USB-C ── charging USB
LiPo − ── TP4056 B−                  TP4056 OUT− ── system GND

TP4056 OUT+ ── J5.1 ── SW1 pole A (1–2) ── J5.2 ── XL63020 VIN
XL63020 GND IN and GND OUT ── system GND
XL63020 VOUT ── J7.1 ── SW1 pole B (4–5) ── J7.2 ── +3V3_AON

+3V3_AON
    ├── ESP32-C6-Zero 3V3
    ├── PIR VCC (J1.1)
    └── Q1 source ── [Q1 switched channel] ── Q1 drain ── +3V3_PERIPH
            │                                                ├── microSD 3V3 (J2.1)
            │                                                ├── MAX98357A VIN
            │                                                └── RV1 high end
            │
            └── R1 100 kΩ ── Q1 gate ── R4 1 kΩ ── Q2 collector
                                                       Q2 emitter ── GND
ESP32 GPIO22 ── R2 10 kΩ ──┬── Q2 base
                           └── R3 100 kΩ ── GND
```

- **Q1 NDP6020P** uses pin 1 gate, pin 2 drain (also the tab), and pin 3 source. **Q2 PN2222A** uses pin 1 emitter, pin 2 base, and pin 3 collector in the KiCad design and onsemi reference. Check the actual Q2 lead assignment before applying power.
- **SW1** closes pins 1–2 on pole A and 4–5 on pole B when ON. Pins 3 and 6 are unwired. Set SW1 OFF when charging or connecting ESP32 USB. Disconnect ESP32 USB and charger USB for battery operation. Measure the regulator's output before connecting it to the ESP32.
- **System GND** is the TP4056 protected OUT−. Connect both regulator ground terminals, ESP32 GND, PIR GND, microSD GND, amplifier GND, RV1 low end, LDR return and C1 return to this net. Keep LiPo B− on the charger's B− terminal only. Verify battery polarity, protected terminal labels and charge-current compatibility on the actual parts.

## Signals and off-board wiring

| From | To |
| --- | --- |
| PIR OUT | J1.2 → GPIO0 |
| PIR GND | J1.3 → system GND |
| GPIO1, GPIO2, GPIO3 | Amplifier DIN, BCLK, LRCLK respectively |
| GPIO18, GPIO19, GPIO20, GPIO21 | microSD CS (J2.2), MOSI (J2.3), CLK (J2.4), MISO (J2.5) respectively |
| microSD GND | J2.6 → system GND |
| RV1 10 kΩ wiper, pin 2 | GPIO5 |
| RV1 pins 1 and 3 | +3V3_PERIPH and system GND respectively |
| GPIO14 | R5 100 kΩ → GPIO4 / J6.1 |
| GPIO4 / J6.1 | LDR R6 → J6.2 / system GND, and C1 100 nF → system GND |
| Amplifier speaker + and − | Direct to the two terminals of the 4 Ω speaker. Keep both terminals isolated from ground. |

GAIN and SD_MODE have no motherboard connections. Check the actual amplifier breakout's enable arrangement. Confirm the PIR terminal order against the physical unit. Check boot/reset at both ends of the volume range and under bright and dark conditions because GPIO4 and GPIO5 are strapping pins. [Waveshare ESP32-C6-Zero pinout](https://docs.waveshare.com/ESP32-C6-Zero?variant=ESP32-C6-Zero#pinout-definition)

## Breadboard stage 1 — GPIO22 switched rail

[Open the Stage 1 protoboard electrical diagram (SVG)](V2-Protoboard-Power.svg).

1. With USB disconnected, build only Q1, Q2 and R1–R4 as drawn. Use the ESP32's **3V3** pin for +3V3_AON and its **GND** for system GND. Leave the charger, battery, regulator, PIR, light circuit, amplifier, microSD and volume knob disconnected.
2. Connect **Q1 drain / +3V3_PERIPH → 1 kΩ test resistor → red LED anode**. Connect the LED cathode to GND. Put the LED on the switched rail so it indicates power at the load.
3. Plug in ESP32 USB and run these commands from the Birdbox root in an activated ESP-IDF terminal. Substitute the board's actual COM port.

   ```powershell
   idf.py -C tests/peripheral-power build
   idf.py -C tests/peripheral-power -p COM3 flash monitor
   ```

4. Confirm the startup marker `FW=birdbox-peripheral-power-test` and that the LED is dark. Type `on` and press Enter. The LED should light and a multimeter from Q1 drain to GND should read close to the voltage from Q1 source to GND (about 3.3 V). Type `off` and confirm the LED goes dark. During OFF, the gate should be close to the source voltage. During ON, the gate should be near GND.
5. Reset the ESP32 with the LED lit and confirm it returns to OFF. If the LED stays lit with GPIO22 LOW, disconnect USB and check Q1 source/drain orientation first. A dark LED gives a visual check only. For a separate OFF-voltage measurement, power down and replace the LED branch with a 10 kΩ resistor from drain to GND, then check for near 0 V in OFF.

The onboard RGB LED lights on `on` and goes dark on `off` or reset. The terminal prints digital pad readback for GPIO22 and GPIO14. GPIO14 follows the same command as a comparison pin for measurements on the bare ESP32. The external LED and meter show the switched rail's response. This stage uses a light load. Peripheral inrush, rail droop, back-power and battery operation will need measurements with the corresponding modules connected.

Exit the monitor with **Ctrl+]**. To restore the player, run `idf.py -p COM3 flash monitor` from the Birdbox root with the V2 hardware ready.

## Breadboard stage 2 — PIR deep-sleep wake

With USB disconnected, keep the Stage 1 switch and external LED wired. Add the PIR using the actual module's terminal labels. Connect **VCC to +3V3_AON**, **GND to common GND**, and **OUT to GPIO0**. Leave the other loads disconnected.

1. Flash the updated standalone firmware using the Stage 1 command and the board's current COM port.
2. Let the PIR settle. Run `pir` to confirm GPIO0 reads 0 when clear and 1 when triggered.
3. Optionally send `on` to start with the external LED lit. Wait until GPIO0 reads 0, then send `sleep`. Both LEDs should go out. If GPIO0 is still high, the firmware stays awake and asks for a retry.
4. Trigger the PIR. The external LED should light and stay on. While awake, the firmware automatically reports the wake source, PIR level and GPIO22 readback on changes and every five seconds. Look for `wake=PIR (EXT1)` after a motion wake. USB serial disconnects during deep sleep and may require reopening the monitor with `monitor --no-reset` after the COM port returns. The external LED gives a visible wake indication.
5. Let the PIR clear before repeating. A reset also brings the test firmware back to the console. This test checks functional wake and switching. The USB-powered setup does not establish battery sleep current.

With the light divider installed, send `on` to excite it on GPIO14. The status line reports GPIO4 in calibrated millivolts (or raw ADC counts if calibration is unavailable). It reports the reading as inactive when GPIO14 is LOW.

## Breadboard stage 3 ? motion-triggered SD reads

Use a FAT32 card with `1_mono.mp3` through `6_mono.mp3` in its root. With the
standalone test firmware running, send `on`, let the PIR go LOW, then trigger
it. The console prints the path and the number of bytes read across the full
file. The awake test requires 100 ms of stable LOW to arm and 100 ms of
stable HIGH to trigger. A held HIGH counts once. Each accepted rising edge
advances the sequence, including on failure.
A reset restarts at track 1. The motion test reads the files and releases the SPI pins after each read.
Motion reads do not decode audio or apply light gating.
Send `off` to turn the peripheral rail off.

## Breadboard stage 4 - manual full-track playback

With power disconnected, connect the speaker as shown in the wiring table.
Flash the breadboard test firmware, send `on`, then send `play`. The console
reports the I2S sample rate and 30% digital amplitude. The command plays track 1 to the end and reports the amount of audio sent.
It does not advance the motion-test playlist. Wait for `Playback complete`,
then send `off` and check that the external rail LED goes dark.
