# esp32_builtin_dac: ESP32 built-in DAC speaker for ESPHome

An ESPHome [external component](https://esphome.io/components/external_components/)
that makes the original ESP32's built-in 8-bit DAC (GPIO25 or GPIO26) usable as an
ESPHome `speaker`. Anything that plays to a speaker can then use it: `rtttl` tunes
(as sine waves), and in principle the speaker media player and announcements.

ESPHome's own `i2s_audio` speaker no longer supports the built-in DAC
(`dac_type` must be `external`). Boards that wire an amplifier to the DAC, such as
the LCDWiki E32R28T / E32N28T 2.8" display boards (FM8002E amplifier on GPIO26,
enable on GPIO4), are left without a way to make sound. This component feeds the DAC
through ESP-IDF's DAC continuous-mode driver instead.

Made for a bedside clock on the E32R28T. Builds with ESPHome 2026.10.2 (ESP-IDF
5.5.6) and 2026.11.3.

## Versions

- **1.0.1:** default clock with upsampling instead of the audio PLL; timeouts on
  every DAC write; the DMA queue never runs dry; log lines at each step (DAC on,
  amplifier on, DAC off and why); no deprecated ESPHome calls (builds warning-free
  on 2026.11). Meant to fix 1.0.0 hanging after the first sound on an E32R28T
  (hardware test pending).
- **1.0.0:** first release.

## Use

```yaml
external_components:
  - source: github://hartman8227/esphome-esp32-dac-speaker@v1.0.1

speaker:
  - platform: esp32_builtin_dac
    id: dac_speaker
    pin: GPIO26              # GPIO25 or GPIO26
    enable_pin:              # optional: the amplifier's enable / shutdown pin
      number: GPIO4
      inverted: true         # E32R28T: low = amplifier on

rtttl:
  speaker: dac_speaker
```

Options:

| Option | Default | Meaning |
|---|---|---|
| `pin` | `GPIO26` | DAC pin: GPIO25 (channel 0) or GPIO26 (channel 1) |
| `enable_pin` | none | Amplifier enable. Switched on after the DAC has settled at mid-level, off once the queued audio has played, so neither edge clicks |
| `enable_delay` | `120ms` | Silence after enabling the amplifier before audio starts (FM8002E wakes in 100 ms) |
| `buffer_duration` | `250ms` | Ring buffer between the audio source and the DAC |
| `timeout` | `500ms` | Stop (and switch the amplifier off) after this long without audio |
| `volume_range` | `36` | dB covered by the volume control (0..1 maps to -range..0 dB; 0 = silent) |
| `clock_source` | `default` | `default`: the 160 MHz clock (as in Espressif's DAC audio example). It cannot run the DAC below 19.6 kHz, so slower audio is upsampled by a whole factor (16 kHz to 32 kHz) with linear interpolation. `apll`: the audio PLL, at the stream's own rate |

## How it works

- Input: 16-bit PCM, mono or stereo (mixed down to mono), 8 to 48 kHz.
- The DAC runs in ESP-IDF continuous (DMA) mode. Nothing else may use I2S0 (the
  DAC's DMA goes through it), nor the APLL with `clock_source: apll`.
- Every DAC write has a 200 ms timeout. If the output stalls, the speaker logs an
  error, stops, and tries again on the next sound a second later instead of hanging.
- Volume is applied in software. 16 bits are reduced to the DAC's 8 with
  first-order noise shaping: the rounding error is pushed towards high frequencies,
  where a board's output filter removes it, so quiet sounds stay cleaner than with
  plain rounding on 256 levels.
- The DMA queue is kept short (32 ms at 32 kHz) so the amplifier can switch off
  soon after a sound ends, and always full, because the driver waits in a busy loop
  without a timeout when it runs dry.

Limits: 8-bit audio. On boards with a low-pass filter in front of the amplifier
(about 4 kHz on the E32R28T), music sounds like a small AM radio; speech, chimes
and alarms sound fine.

## Which chips

Only the original ESP32, with the ESP-IDF framework. Of the ESP32 family only the
ESP32 and the ESP32-S2 have a built-in DAC; the S2 (DAC on GPIO17 / GPIO18) is not
handled, and the S3, C3, C6, H2 and P4 have none. The build stops with a clear
message on any other chip.

## Licence

GPL-3.0-or-later (see `LICENSE`). You may use, copy, modify and share this
component, including in commercial products. If you distribute it, or firmware or
devices built with it, modified or not, you must make the corresponding source code
available under the same licence. ESPHome's own C++ is GPL-3.0 as well.
