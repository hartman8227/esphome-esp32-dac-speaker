// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 hartman8227 (https://github.com/hartman8227/esphome-esp32-dac-speaker)

#pragma once

#ifdef USE_ESP32

#include <atomic>
#include <memory>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "esphome/components/audio/audio.h"
#include "esphome/components/ring_buffer/ring_buffer.h"
#include "esphome/components/speaker/speaker.h"
#include "esphome/core/component.h"
#include "esphome/core/gpio.h"

namespace esphome::esp32_builtin_dac {

/// Speaker on the original ESP32's built-in 8-bit DAC, through ESP-IDF's DAC
/// continuous-mode driver (DMA).
///
/// - 16-bit PCM in, mono or stereo (mixed down), 8-48 kHz.
/// - Clock: the default 160 MHz clock, which cannot run the DAC below 19.6 kHz, so
///   audio is upsampled by a whole factor to 40 kHz or more (16 kHz -> 48 kHz) with
///   linear interpolation. Or the audio PLL (clock_source: apll), same output rate.
/// - Software volume: v in 0..1 is volume_range x (1 - v) ^ volume_curve dB below
///   full scale (0 = silent). Curve 1 gives even dB steps; above 1 the steps grow
///   towards the quiet end.
/// - 16-bit to 8-bit with first-order noise shaping at 40 kHz or more: the rounding
///   error is pushed towards high frequencies, where a board's output filter also
///   removes it. Quiet sounds stay cleaner than plain rounding on only 256 levels,
///   though 8 bits remain audibly grainy at low volume.
/// - Optional amplifier enable pin: on after the DAC has settled at mid-level, off
///   before the DAC stops, so neither edge reaches the speaker as a click.
class Esp32BuiltinDacSpeaker : public speaker::Speaker, public Component {
 public:
  float get_setup_priority() const override { return setup_priority::PROCESSOR; }
  void setup() override;
  void loop() override;
  void dump_config() override;

  void set_channel(uint8_t channel) { this->channel_ = channel; }
  void set_enable_pin(GPIOPin *pin) { this->enable_pin_ = pin; }
  void set_enable_delay(uint32_t ms) { this->enable_delay_ms_ = ms; }
  void set_buffer_duration(uint32_t ms) { this->buffer_duration_ms_ = ms; }
  void set_timeout(uint32_t ms) { this->timeout_ms_ = ms; }
  void set_volume_range(float db) { this->volume_range_db_ = db; }
  void set_volume_curve(float curve) { this->volume_curve_ = curve; }
  void set_use_apll(bool use_apll) { this->use_apll_ = use_apll; }

  size_t play(const uint8_t *data, size_t length, TickType_t ticks_to_wait) override;
  size_t play(const uint8_t *data, size_t length) override { return this->play(data, length, 0); }
  void start() override;
  void stop() override;
  void finish() override;
  bool has_buffered_data() const override;

  void set_volume(float volume) override;
  void set_mute_state(bool mute_state) override;

 protected:
  static void task_entry_(void *params);
  void run_task_();
  void update_gain_();

  enum Command : uint8_t { CMD_NONE = 0, CMD_START = 1, CMD_STOP = 2, CMD_FINISH = 3 };
  enum TaskState : uint8_t { TASK_IDLE = 0, TASK_STARTING, TASK_RUNNING, TASK_DONE, TASK_FAILED };

  std::atomic<uint8_t> command_{CMD_NONE};
  std::atomic<uint8_t> task_state_{TASK_IDLE};
  std::atomic<int32_t> gain_q15_{0};  // linear gain, 32768 = unity

  TaskHandle_t task_handle_{nullptr};
  std::weak_ptr<ring_buffer::RingBuffer> ring_buffer_;
  audio::AudioStreamInfo task_stream_info_;  // format of the run in progress
  uint32_t starting_since_{0};               // millis() when the current start began
  uint32_t retry_after_{0};                  // after a failed start: no new start before this millis()
  bool warned_slow_start_{false};
  bool use_apll_{false};

  GPIOPin *enable_pin_{nullptr};
  uint8_t channel_{1};
  uint32_t enable_delay_ms_{120};
  uint32_t buffer_duration_ms_{250};
  uint32_t timeout_ms_{500};
  float volume_range_db_{36.0f};
  float volume_curve_{1.0f};
};

}  // namespace esphome::esp32_builtin_dac

#endif  // USE_ESP32
