// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 hartman8227 (https://github.com/hartman8227/esphome-esp32-dac-speaker)

#include "esp32_builtin_dac_speaker.h"

#ifdef USE_ESP32

#include <driver/dac_continuous.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>

#include <algorithm>
#include <cstring>
#include <cmath>

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

namespace esphome::esp32_builtin_dac {

static const char *const TAG = "esp32_builtin_dac";

static constexpr uint32_t TASK_STACK_SIZE = 4096;
static constexpr UBaseType_t TASK_PRIORITY = 19;  // same as the i2s_audio speaker task
static constexpr size_t CHUNK_FRAMES = 256;       // frames converted per DAC write (16 ms at 16 kHz)
// DMA queue: 6 x 512 bytes = 1536 samples (the ESP32 puts each 8-bit sample in a 16-bit slot), 32 ms at
// 48 kHz. Kept short because whatever is queued still has to play out before the amplifier may switch off.
// The task keeps it full at all times, and only ever hands the driver whole blocks of BLOCK_SAMPLES: a very
// short DMA buffer can run out before the next is linked, and the driver then does not restart the DMA
// (seen on an E32R28T as "DAC output stalled" after rtttl's final 2-sample write). Espressif's driver notes
// also ask for more than 5 descriptors for this reason.
static constexpr size_t DMA_DESC_NUM = 6;
static constexpr size_t DMA_BUF_SIZE = 512;
static constexpr size_t BLOCK_SAMPLES = DMA_BUF_SIZE / 2;  // one full DMA buffer
static constexpr uint32_t DMA_QUEUE_SAMPLES = DMA_DESC_NUM * BLOCK_SAMPLES;
static constexpr int WRITE_TIMEOUT_MS = 200;      // a DAC write that takes longer than this means the DMA stalled
static constexpr uint8_t DAC_MID = 128;           // DAC code for silence (half supply)
// Output rate: upsample by the smallest whole factor that reaches this. The default clock cannot go
// below 19.6 kHz; 40 kHz or more also moves more of the noise-shaped rounding error above hearing.
static constexpr uint32_t MIN_OUTPUT_RATE = 40000;
static constexpr uint32_t MAX_UPSAMPLE = 6;  // 8 kHz -> 48 kHz
static constexpr uint32_t START_RETRY_MS = 1000;
static constexpr uint32_t SLOW_START_MS = 2000;

void Esp32BuiltinDacSpeaker::setup() {
  if (this->enable_pin_ != nullptr) {
    this->enable_pin_->setup();
    this->enable_pin_->digital_write(false);  // amplifier off
  }
  this->update_gain_();
}

void Esp32BuiltinDacSpeaker::dump_config() {
  ESP_LOGCONFIG(TAG,
                "ESP32 built-in DAC speaker:\n"
                "  Pin: GPIO%d (DAC channel %u)\n"
                "  Enable delay: %" PRIu32 " ms\n"
                "  Buffer: %" PRIu32 " ms, timeout %" PRIu32 " ms\n"
                "  Volume: %.0f dB range, curve %.2f\n"
                "  Clock: %s",
                this->channel_ == 0 ? 25 : 26, this->channel_, this->enable_delay_ms_, this->buffer_duration_ms_,
                this->timeout_ms_, this->volume_range_db_, this->volume_curve_,
                this->use_apll_ ? "audio PLL" : "default");
  LOG_PIN("  Enable pin: ", this->enable_pin_);
}

void Esp32BuiltinDacSpeaker::update_gain_() {
  int32_t g = 0;
  if (!this->is_silent_()) {
    const float v = std::min(this->volume_, 1.0f);
    // dB below full scale: volume_range x (1 - v) ^ volume_curve (curve 1 = even dB steps)
    const float db = -this->volume_range_db_ * powf(1.0f - v, this->volume_curve_);
    g = (int32_t) lroundf(32768.0f * powf(10.0f, db / 20.0f));
  }
  this->gain_q15_.store(g);
}

void Esp32BuiltinDacSpeaker::set_volume(float volume) {
  speaker::Speaker::set_volume(volume);
  this->update_gain_();
}

void Esp32BuiltinDacSpeaker::set_mute_state(bool mute_state) {
  speaker::Speaker::set_mute_state(mute_state);
  this->update_gain_();
}

void Esp32BuiltinDacSpeaker::start() {
  if (this->is_failed())
    return;
  if (this->state_ == speaker::STATE_STARTING || this->state_ == speaker::STATE_RUNNING)
    return;
  this->command_.store(CMD_START);
}

void Esp32BuiltinDacSpeaker::stop() { this->command_.store(CMD_STOP); }

void Esp32BuiltinDacSpeaker::finish() {
  // A finish only means something to a run that is starting or playing
  if (this->state_ == speaker::STATE_STARTING || this->state_ == speaker::STATE_RUNNING ||
      this->command_.load() == CMD_START) {
    this->command_.store(CMD_FINISH);
  }
}

bool Esp32BuiltinDacSpeaker::has_buffered_data() const {
  auto rb = this->ring_buffer_.lock();
  return rb != nullptr && rb->available() > 0;
}

size_t Esp32BuiltinDacSpeaker::play(const uint8_t *data, size_t length, TickType_t ticks_to_wait) {
  if (this->is_failed())
    return 0;
  if (this->state_ != speaker::STATE_RUNNING && this->state_ != speaker::STATE_STARTING)
    this->start();
  if (this->state_ != speaker::STATE_RUNNING) {
    vTaskDelay(ticks_to_wait);  // give a starting speaker the time the caller allowed
    return 0;
  }
  auto rb = this->ring_buffer_.lock();
  if (rb == nullptr)
    return 0;
  return rb->write_without_replacement((void *) data, length, ticks_to_wait);
}

void Esp32BuiltinDacSpeaker::loop() {
  const uint8_t ts = this->task_state_.load();

  if (ts == TASK_RUNNING && this->state_ == speaker::STATE_STARTING) {
    this->state_ = speaker::STATE_RUNNING;
    ESP_LOGD(TAG, "Running");
  }
  if (this->state_ == speaker::STATE_STARTING && !this->warned_slow_start_ &&
      millis() - this->starting_since_ > SLOW_START_MS) {
    this->warned_slow_start_ = true;
    ESP_LOGW(TAG, "Still starting after %" PRIu32 " ms", SLOW_START_MS);
  }
  if (ts == TASK_DONE || ts == TASK_FAILED) {
    // the task has ended; it frees its own resources
    this->task_handle_ = nullptr;
    this->task_state_.store(TASK_IDLE);
    this->state_ = speaker::STATE_STOPPED;
    if (ts == TASK_FAILED) {
      this->retry_after_ = millis() + START_RETRY_MS;
      ESP_LOGE(TAG, "Speaker failed (see the error above); next try in %" PRIu32 " ms", START_RETRY_MS);
    } else {
      ESP_LOGD(TAG, "Stopped");
    }
    // A start that arrived while stopping is still in command_ and is taken below
  }

  if (this->state_ == speaker::STATE_RUNNING || this->state_ == speaker::STATE_STARTING) {
    const uint8_t cmd = this->command_.load();
    if (cmd == CMD_STOP || cmd == CMD_FINISH)
      this->state_ = speaker::STATE_STOPPING;  // the task sees the command and winds down
  }

  if (this->state_ == speaker::STATE_STOPPED && this->task_handle_ == nullptr) {
    uint8_t cmd = this->command_.load();
    if (cmd == CMD_STOP || cmd == CMD_FINISH) {
      this->command_.compare_exchange_strong(cmd, CMD_NONE);  // nothing to stop
    } else if (cmd == CMD_START && (int32_t) (millis() - this->retry_after_) >= 0) {
      const auto &info = this->audio_stream_info_;
      if (info.get_bits_per_sample() != 16 || info.get_channels() < 1 || info.get_channels() > 2) {
        ESP_LOGE(TAG, "Unsupported audio: %u bits, %u channels (needs 16-bit mono or stereo)",
                 info.get_bits_per_sample(), info.get_channels());
        this->command_.store(CMD_NONE);
        return;
      }
      this->command_.store(CMD_NONE);
      this->task_stream_info_ = info;
      this->task_state_.store(TASK_STARTING);
      this->state_ = speaker::STATE_STARTING;
      this->starting_since_ = millis();
      this->warned_slow_start_ = false;
      if (xTaskCreate(Esp32BuiltinDacSpeaker::task_entry_, "builtin_dac", TASK_STACK_SIZE, this, TASK_PRIORITY,
                      &this->task_handle_) != pdPASS) {
        ESP_LOGE(TAG, "Could not create the speaker task");
        this->task_handle_ = nullptr;
        this->task_state_.store(TASK_IDLE);
        this->state_ = speaker::STATE_STOPPED;
        this->retry_after_ = millis() + START_RETRY_MS;
      }
    }
  }
}

void Esp32BuiltinDacSpeaker::task_entry_(void *params) {
  static_cast<Esp32BuiltinDacSpeaker *>(params)->run_task_();
  vTaskDelete(nullptr);
}

void Esp32BuiltinDacSpeaker::run_task_() {
  const audio::AudioStreamInfo info = this->task_stream_info_;
  const uint8_t channels = info.get_channels();
  const uint32_t in_rate = info.get_sample_rate();
  // Upsample by the smallest whole factor that reaches MIN_OUTPUT_RATE (16 kHz -> 48 kHz)
  uint32_t factor = 1;
  while (in_rate * factor < MIN_OUTPUT_RATE && factor < MAX_UPSAMPLE)
    factor++;
  const uint32_t out_rate = in_rate * factor;

  // Buffers first: if memory is short, fail before touching the DAC
  std::shared_ptr<ring_buffer::RingBuffer> rb =
      ring_buffer::RingBuffer::create(info.ms_to_bytes(this->buffer_duration_ms_),
                                      ring_buffer::RingBuffer::MemoryPreference::INTERNAL_FIRST);
  int16_t *in = new (std::nothrow) int16_t[CHUNK_FRAMES * channels];
  // output staging: one chunk of converted samples plus a partial block carried over
  const size_t out_cap = CHUNK_FRAMES * factor + BLOCK_SAMPLES;
  uint8_t *out = new (std::nothrow) uint8_t[out_cap];
  if (rb == nullptr || in == nullptr || out == nullptr) {
    ESP_LOGE(TAG, "Not enough memory for the audio buffers");
    // DIAGNOSTIC (branch diag-memory): what was asked for and what was there
    ESP_LOGE(TAG, "  ring %u B (%s), in %u B (%s), out %u B (%s); %u Hz, %u ch, %u bits",
             (unsigned) info.ms_to_bytes(this->buffer_duration_ms_), rb == nullptr ? "FAILED" : "ok",
             (unsigned) (CHUNK_FRAMES * channels * 2), in == nullptr ? "FAILED" : "ok", (unsigned) out_cap,
             out == nullptr ? "FAILED" : "ok", (unsigned) in_rate, (unsigned) channels,
             (unsigned) info.get_bits_per_sample());
    ESP_LOGE(TAG, "  heap: internal free %u, largest %u; 8-bit free %u, largest %u",
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned) heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned) heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    delete[] in;
    delete[] out;
    this->task_state_.store(TASK_FAILED);
    return;
  }

  dac_continuous_config_t cfg = {};
  cfg.chan_mask = this->channel_ == 0 ? DAC_CHANNEL_MASK_CH0 : DAC_CHANNEL_MASK_CH1;
  cfg.desc_num = DMA_DESC_NUM;
  cfg.buf_size = DMA_BUF_SIZE;
  cfg.freq_hz = out_rate;
  cfg.offset = 0;
  cfg.clk_src = this->use_apll_ ? DAC_DIGI_CLK_SRC_APLL : DAC_DIGI_CLK_SRC_DEFAULT;
  cfg.chan_mode = DAC_CHANNEL_MODE_SIMUL;

  dac_continuous_handle_t dac = nullptr;
  esp_err_t err = dac_continuous_new_channels(&cfg, &dac);
  if (err == ESP_OK) {
    err = dac_continuous_enable(dac);
    if (err != ESP_OK) {
      dac_continuous_del_channels(dac);
      dac = nullptr;
    }
  }
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "DAC start failed at %" PRIu32 " Hz (%s clock): %s", out_rate,
             this->use_apll_ ? "audio PLL" : "default", esp_err_to_name(err));
    delete[] in;
    delete[] out;
    this->task_state_.store(TASK_FAILED);
    return;
  }
  ESP_LOGD(TAG, "DAC on: %" PRIu32 " Hz in, %" PRIu32 " Hz out (%s clock)", in_rate, out_rate,
           this->use_apll_ ? "audio PLL" : "default");

  bool stalled = false;
  size_t fill = 0;  // samples staged in out[] and not yet written
  // Write the whole blocks staged in out[]; a partial block stays for the next call. Every write has a
  // timeout: if the DMA stops taking data, give up instead of hanging.
  auto flush_blocks = [&]() -> bool {
    const size_t n = fill - fill % BLOCK_SAMPLES;
    if (n == 0)
      return true;
    size_t loaded = 0;
    const esp_err_t e = dac_continuous_write(dac, out, n, &loaded, WRITE_TIMEOUT_MS);
    if (e != ESP_OK) {
      ESP_LOGE(TAG, "DAC output stalled (%s, %u of %u samples taken)", esp_err_to_name(e), (unsigned) loaded,
               (unsigned) n);
      stalled = true;
      return false;
    }
    std::memmove(out, out + n, fill - n);
    fill -= n;
    return true;
  };
  // Complete the partial block (if any) with silence, or add one block of silence, and write it
  auto pad_block = [&]() -> bool {
    const size_t pad = (fill % BLOCK_SAMPLES == 0) ? BLOCK_SAMPLES : BLOCK_SAMPLES - fill % BLOCK_SAMPLES;
    std::fill(out + fill, out + fill + pad, DAC_MID);
    fill += pad;
    return flush_blocks();
  };
  auto write_silence = [&](uint32_t ms) -> bool {
    uint32_t samples = out_rate * ms / 1000;
    do {
      const size_t before = fill;
      if (!pad_block())
        return false;
      const size_t added = BLOCK_SAMPLES - (before % BLOCK_SAMPLES);
      samples = samples > added ? samples - added : 0;
    } while (samples > 0);
    return true;
  };

  // Settle the DAC at mid-level, then wake the amplifier (FM8002E: 100 ms) on silence
  bool ok = write_silence(this->enable_delay_ms_ / 2 + 10);
  if (ok && this->enable_pin_ != nullptr) {
    this->enable_pin_->digital_write(true);
    ESP_LOGD(TAG, "Amplifier on");
    ok = write_silence(this->enable_delay_ms_);
  }

  const char *why = "stalled";
  if (ok) {
    this->ring_buffer_ = rb;
    this->task_state_.store(TASK_RUNNING);

    // First-order noise shaping: each sample's rounding error is carried into the next, which pushes the
    // error towards half the output rate (24 kHz). Measured (simulation, A-weighted, after a 3.4 kHz
    // filter): 4-5 dB less audible error than the same at 32 kHz; second-order shaping gained nothing,
    // because at low levels the error is distortion tied to the tone, not white noise.
    int32_t err_acc = 0;
    int32_t prev = 0;     // last input sample, the start of the next interpolation
    uint32_t last_audio = millis();
    const size_t frame_bytes = info.frames_to_bytes(1);

    while (true) {
      const uint8_t cmd = this->command_.load();
      if (cmd == CMD_STOP) {
        why = "stop";
        break;
      }
      // Never wait here: the DAC write below paces the loop, and the DMA queue must not run dry
      const size_t got = rb->read((void *) in, CHUNK_FRAMES * frame_bytes, 0);
      const size_t frames = got / frame_bytes;
      if (frames == 0) {
        if (cmd == CMD_FINISH && rb->available() == 0) {
          why = "finished";
          break;
        }
        if (millis() - last_audio > this->timeout_ms_) {
          why = "idle";
          break;
        }
        // nothing to play yet: one block of silence (5 ms at 48 kHz) keeps the DMA busy
        if (!pad_block())
          break;
        continue;
      }
      const int32_t g = this->gain_q15_.load();
      size_t o = fill;
      for (size_t i = 0; i < frames; i++) {
        const int32_t s = (channels == 2) ? ((int32_t) in[2 * i] + in[2 * i + 1]) / 2 : in[i];
        const int32_t cur = (s * g) >> 15;
        for (uint32_t k = 1; k <= factor; k++) {
          // linear interpolation from the previous sample (k = factor lands on this one)
          const int32_t v = prev + (cur - prev) * (int32_t) k / (int32_t) factor;
          const int32_t u = v + err_acc;   // plus the last rounding error (noise shaping)
          int32_t q = (u + 128) >> 8;      // round to 8 bits
          q = std::max<int32_t>(-128, std::min<int32_t>(127, q));
          err_acc = std::max<int32_t>(-256, std::min<int32_t>(256, u - (q << 8)));
          out[o++] = (uint8_t) (q + DAC_MID);
        }
        prev = cur;
      }
      fill = o;
      if (!flush_blocks())
        break;
      this->audio_output_callback_(frames, esp_timer_get_time());
      last_audio = millis();
    }
  }
  this->ring_buffer_.reset();

  // Let the queued audio play out (a write returns once its data is queued, not played),
  // then amplifier off, then let the DAC go
  if (!stalled)
    write_silence(DMA_QUEUE_SAMPLES * 1000 / out_rate + 20);
  if (this->enable_pin_ != nullptr) {
    this->enable_pin_->digital_write(false);
    if (!stalled)
      write_silence(20);
  }
  dac_continuous_disable(dac);
  dac_continuous_del_channels(dac);
  rb.reset();
  delete[] in;
  delete[] out;
  if (stalled)
    why = "stalled";  // also when it stalled while playing out the end
  ESP_LOGD(TAG, "DAC off (%s)", why);

  uint8_t cmd = this->command_.load();
  if (cmd == CMD_STOP || cmd == CMD_FINISH)
    this->command_.compare_exchange_strong(cmd, CMD_NONE);
  this->task_state_.store(stalled ? TASK_FAILED : TASK_DONE);
}

}  // namespace esphome::esp32_builtin_dac

#endif  // USE_ESP32
