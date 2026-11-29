# MotionLamp ESP8266 — production-oriented revision

This package contains a revised firmware sketch for the ESP8266 Arduino core. It preserves the five battery-voltage-selected envelopes and browser editor, and adds three independently controlled PWM colour channels (RGB). The runtime, persistence, and input handling remain bounded and diagnosable.

## Files

- `MotionLamp_ESP8266_production.ino` — firmware sketch.

## Build target

Use the **ESP8266 Arduino core** and its bundled `EEPROM`, `ESP8266WiFi`, and `ESP8266WebServer` libraries. Select the exact board/module you are using in the Arduino IDE or PlatformIO. The sketch is designed around the ESP8266's 32-bit `unsigned int` and float storage layout; compile-time assertions guard the legacy EEPROM migration layout.

This revision has been compiled and exercised against host-side Arduino/ESP8266 API stubs with both GCC and Clang. It has **not** been compiled with the Xtensa ESP8266 toolchain or tested on a physical board in this environment. Complete the board-specific compile and electrical validation before deployment.

## Pin assumptions and wiring

The numeric GPIOs are used in the sketch, independent of board silkscreen labels:

| Function | GPIO | Common NodeMCU label | Assumption |
|---|---:|---|---|
| PIR input | 16 | D0 | Active-high, 3.3 V-compatible logic, defined low/high level |
| Red PWM | 5 | D1 | Active-high PWM channel; external current driver required |
| Green PWM | 4 | D2 | Active-high PWM channel; external current driver required |
| Blue PWM | 14 | D5 | Active-high PWM channel; external current driver required |
| Battery sense | ADC | A0 | Battery divider output connected to A0 |
| Setup button | 0 | D3 | Normally pulled HIGH; button pulls GPIO0 to GND after boot |

**GPIO0 is a boot-strap pin.** It must be HIGH while the ESP8266 resets. To request setup mode, power/reset the device with the button released, then hold the button to GND for at least 80 ms during the first two seconds after boot. Holding GPIO0 LOW during reset can prevent normal application boot and enter the ROM loader. Motion detection takes priority over the setup-button window.

**PIR electrical level:** GPIO16 is configured as a plain input. Provide a defined logic level; do not rely on an internal pull-up. Do not feed a 5 V PIR output directly into an ESP8266 GPIO. Use a 3.3 V-compatible output or suitable level shifting.

**RGB LED load:** GPIO5, GPIO4 and GPIO14 are logic-level PWM signals, not power outputs. Each channel needs its own suitable current-limiting resistor (for discrete LEDs) or rated MOSFET/transistor driver (for an LED strip or higher-current load). Share the ESP8266 and LED power-supply ground when using non-isolated drivers. Do not connect an LED strip or a high-current LED directly to a GPIO. Add gate/base pull-downs so the channels remain off while the ESP8266 is resetting. Keep each pin within the ESP8266's GPIO voltage/current limits.

The default output polarity is active-high. For a driver whose input is active-low, set `RGB_OUTPUT_ACTIVE_LOW` to `1` at compile time. This option inverts the PWM command at the output boundary; it does not remove the need for appropriate current limiting or a proper driver. GPIO4/5/14 are PWM-capable on the ESP8266 and are not the boot-strap pins used by GPIO0/2/15. GPIO14 is also the usual SPI clock pin, so do not use SPI on D5 while it is assigned to blue.

## Battery ADC calibration — important

`ADC_FULL_SCALE_VOLTS` is the voltage corresponding to an `analogRead(A0)` result of 1023 **at the board's A0 connector**. It is not necessarily the bare ESP8266 ADC range:

- Bare ESP8266 ADC input: maximum approximately **1.0 V**.
- Some development boards add an onboard divider and expose a wider A0 input range (commonly 3.3 V).

Set `ADC_FULL_SCALE_VOLTS` to match the actual board. Applying more than the permitted voltage to a bare ADC input can damage the chip. Confirm the board's schematic rather than assuming all ESP8266 boards have the same A0 divider.

The measured battery voltage is:

```text
battery_voltage = (analogRead(A0) / 1023.0)
                * ADC_FULL_SCALE_VOLTS
                * v_multiplier
```

`v_multiplier` is an additional calibration factor for the external battery divider and measurement error. Calibrate against a trusted multimeter at several battery voltages. The shipped default is only a starting value, not a guarantee of correct calibration.

## PIR wake and power modes

The safe default is:

```cpp
#define PIR_WAKE_BY_EXTERNAL_RESET 0
```

In this mode the ESP8266 remains awake and polls the PIR input with a short bounded delay. This avoids the original firmware's permanent-sleep failure, but it uses more idle power than deep sleep.

Setting `PIR_WAKE_BY_EXTERNAL_RESET` to `1` enables the optional external-reset arrangement. In that mode the firmware enters `ESP.deepSleep(0)` and requires external circuitry to generate a short, clean LOW pulse on **RST** when motion occurs. The PIR logic level must also remain visible on GPIO16 long enough after reset for the firmware to sample it. Use a properly designed transistor/open-collector or pulse-conditioning circuit; do **not** connect a PIR output directly to RST. Validate pulse polarity, duration, reset release, and PIR hold time on the actual hardware. A PIR output that only produces a short pulse may reset the module but disappear before the firmware samples GPIO16.

`ESP.deepSleep(0)` disables the RTC timer wake source. Without a physical reset event the chip will remain asleep. GPIO16 is not a general-purpose interrupt/wake pin for this design.

## Configuration access

1. Enter setup with the GPIO0 procedure above.
2. Open the serial monitor at **115200 baud**. The device prints the soft-AP address, SSID, and the initial AP password locally over serial.
3. Connect to the AP. The default SSID is `MotionLampAP`; the initial password is generated from the device chip ID rather than shared across all devices. This is not a cryptographic secret: change it to a unique password in the editor.
4. Open the printed AP IP address (commonly `192.168.4.1`). The web login is HTTP Basic authentication with username `admin` and the current AP password.
5. Save changes. A restart is required before changed AP credentials take effect.

The setup AP closes after **two minutes without an authenticated request**. Authenticated page requests and test completion refresh this inactivity window. A running or queued envelope test keeps setup active. The AP accepts up to two clients.

The old firmware's shared password `12345678` is still accepted when loading an existing legacy EEPROM configuration; the serial log warns when it is detected. Change it promptly.

The AP and its HTTP interface are intended for local commissioning, not exposure to an untrusted network. HTTP Basic authentication is not TLS encryption; the wireless AP's WPA2 password is part of the local protection boundary.

## Envelope editor format and behaviour

- There are five profiles, selected by battery-voltage range in ascending profile index order.
- Voltage bounds are inclusive. If ranges overlap, the first matching profile wins.
- Each profile contains exactly 60 `R,G,B,durationMs` records separated by semicolons.
- Red, green and blue are independently controlled from `0..255` for every step. Equal channel values produce neutral greys/white; setting only one channel produces that primary colour; intermediate combinations produce mixed colours. Examples: red `255,0,0`, amber `255,96,12`, cyan `0,255,255`, and white `255,255,255`.
- The browser editor displays a colour swatch for each step. Select a swatch, choose the RED/GREEN/BLUE edit channel, then use Up/Down to adjust that channel by 15. Left/Right moves between steps. The other two channels and the step duration are preserved.
- Duration is `0..4294967294` milliseconds. A zero duration marks an unused step; unused entries must be `0,0` and must trail all active steps.
- Each profile must contain at least one active step.
- Loop point is an active step index (`0..activeStepCount-1`) or `255` to disable motion-triggered looping.
- New motion while an envelope is running jumps to that profile's loop point, when enabled. It does not start a second concurrent envelope.
- The editor supports arrow-key step selection and per-channel colour adjustment. Unused steps cannot be colour-edited until assigned a nonzero duration.

## Persistence and recovery

New settings are stored as version 3 records with a CRC-32 over the configuration payload. A failed validation or failed EEPROM commit does not replace the live RAM configuration. The RGB step layout deliberately retains the previous 8-byte step stride and duration offset: the three colour bytes occupy the old brightness byte and its former padding, with an explicit zeroed reserved byte. On boot, the firmware checks the v3 record, then attempts migration from the previous v2 CRC-protected record, then from the original layout (legacy init marker at EEPROM byte 1 and config at byte offset 2), and otherwise installs defaults. Legacy monochrome brightness is copied to all three channels, preserving its brightness and timing as neutral white. This can increase total LED current compared with a single-channel installation; check the power supply, MOSFETs, wiring and thermal limits before enabling full-white output. You do not need to erase EEPROM when upgrading. If EEPROM is unavailable, defaults remain in RAM and the serial log reports the condition.

The CRC detects accidental corruption; it is not a redundancy scheme and does not guarantee recovery from power loss during a flash-sector erase/write. Use a stable supply during configuration writes.

## Verification performed

The RGB revision was syntax-checked with host-side Arduino/ESP8266 API stubs using GCC with strict warnings for both normal polling and optional external-reset compile paths, and with Clang for the normal polling path. A focused RGB test harness reports **29 tests passed** under both GCC and Clang. It covers the 8-byte EEPROM step layout, factory colour profiles, strict RGB step parsing and limits, invalid/trailing records, reserved-byte handling, CRC-32, and migration from both v2 and original monochrome EEPROM records.

These checks are not a substitute for compiling with the exact Xtensa ESP8266 board package, measuring the actual A0 scale, validating the PIR/RST circuit, or testing Wi-Fi, PWM output polarity, RGB colour balance and thermal/current behaviour on hardware.
