# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 hartman8227 (https://github.com/hartman8227/esphome-esp32-dac-speaker)

"""Speaker platform for the original ESP32's built-in 8-bit DAC (GPIO25 / GPIO26).

ESPHome's i2s_audio speaker no longer supports the built-in DAC. This platform
feeds it through ESP-IDF's DAC continuous-mode driver instead, so anything that
plays to a speaker (rtttl, the speaker media player, announcements) can use
boards whose amplifier hangs off the DAC, such as the E32R28T / "CYD" boards.

    speaker:
      - platform: esp32_builtin_dac
        id: dac_speaker
        pin: GPIO26
        enable_pin: {number: GPIO4, inverted: true}   # amplifier shutdown pin
"""

from esphome import pins
import esphome.codegen as cg
from esphome.components import audio, esp32, speaker
from esphome.components.esp32.const import VARIANT_ESP32
import esphome.config_validation as cv
from esphome.const import CONF_ENABLE_PIN, CONF_ID, CONF_PIN, CONF_TIMEOUT

AUTO_LOAD = ["audio", "ring_buffer"]
DEPENDENCIES = ["esp32"]

CONF_BUFFER_DURATION = "buffer_duration"
CONF_CLOCK_SOURCE = "clock_source"
CONF_ENABLE_DELAY = "enable_delay"
CONF_VOLUME_RANGE = "volume_range"
CONF_VOLUME_CURVE = "volume_curve"

esp32_builtin_dac_ns = cg.esphome_ns.namespace("esp32_builtin_dac")
Esp32BuiltinDacSpeaker = esp32_builtin_dac_ns.class_(
    "Esp32BuiltinDacSpeaker", cg.Component, speaker.Speaker
)


def _validate_dac_pin(value):
    value = pins.internal_gpio_output_pin_number(value)
    if value not in (25, 26):
        raise cv.Invalid("The ESP32's DAC is on GPIO25 (channel 0) or GPIO26 (channel 1)")
    return value


def _set_stream_limits(config):
    # 16-bit PCM in, mono or stereo (stereo is mixed down), any rate the APLL can clock
    audio.set_stream_limits(
        min_bits_per_sample=16,
        max_bits_per_sample=16,
        min_channels=1,
        max_channels=2,
        min_sample_rate=8000,
        max_sample_rate=48000,
    )(config)
    return config


CONFIG_SCHEMA = cv.All(
    # Chip first, so a wrong chip gets this message rather than a pin error.
    # Only the original ESP32 and the ESP32-S2 have a built-in DAC; the S2 is not supported here.
    cv.only_on_esp32,
    esp32.only_on_variant(
        supported=[VARIANT_ESP32],
        msg_prefix="The esp32_builtin_dac speaker (it drives the original ESP32's DAC)",
    ),
    speaker.SPEAKER_SCHEMA.extend(
        {
            cv.GenerateID(): cv.declare_id(Esp32BuiltinDacSpeaker),
            cv.Optional(CONF_PIN, default="GPIO26"): _validate_dac_pin,
            cv.Optional(CONF_ENABLE_PIN): pins.gpio_output_pin_schema,
            cv.Optional(CONF_ENABLE_DELAY, default="120ms"): cv.positive_time_period_milliseconds,
            cv.Optional(CONF_BUFFER_DURATION, default="250ms"): cv.positive_time_period_milliseconds,
            cv.Optional(CONF_TIMEOUT, default="500ms"): cv.positive_time_period_milliseconds,
            cv.Optional(CONF_VOLUME_RANGE, default=36.0): cv.float_range(min=6.0, max=48.0),
            # dB below full scale = volume_range x (1 - volume) ^ volume_curve; 1 = even dB steps
            cv.Optional(CONF_VOLUME_CURVE, default=1.0): cv.float_range(min=0.5, max=3.0),
            # default: the 160 MHz clock Espressif's DAC audio example uses (minimum 19.6 kHz, so
            # slower audio is upsampled); apll: the audio PLL at the stream's own rate
            cv.Optional(CONF_CLOCK_SOURCE, default="default"): cv.one_of("default", "apll", lower=True),
        }
    ).extend(cv.COMPONENT_SCHEMA),
    _set_stream_limits,
)


async def to_code(config):
    esp32.include_builtin_idf_component("esp_driver_dac")
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await speaker.register_speaker(var, config)

    cg.add(var.set_channel(0 if config[CONF_PIN] == 25 else 1))
    if CONF_ENABLE_PIN in config:
        pin = await cg.gpio_pin_expression(config[CONF_ENABLE_PIN])
        cg.add(var.set_enable_pin(pin))
    cg.add(var.set_enable_delay(config[CONF_ENABLE_DELAY].total_milliseconds))
    cg.add(var.set_buffer_duration(config[CONF_BUFFER_DURATION].total_milliseconds))
    cg.add(var.set_timeout(config[CONF_TIMEOUT].total_milliseconds))
    cg.add(var.set_volume_range(config[CONF_VOLUME_RANGE]))
    cg.add(var.set_volume_curve(config[CONF_VOLUME_CURVE]))
    cg.add(var.set_use_apll(config[CONF_CLOCK_SOURCE] == "apll"))
