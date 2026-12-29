/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <atomic>
#include <mutex>
#include <queue>
#include <stack>

#include <rex/audio/audio_driver.h>
#include <rex/audio/gap_ramp.h>
#include <rex/audio/channel_meter.h>
#include <rex/audio/downmix.h>
#include <rex/thread.h>

#include <SDL3/SDL.h>

namespace rex::audio::sdl {

class SDLAudioDriver : public AudioDriver {
 public:
  SDLAudioDriver(memory::Memory* memory, rex::thread::Semaphore* semaphore);
  ~SDLAudioDriver() override;

  bool Initialize();
  void SubmitFrame(uint32_t frame_ptr) override;
  void Shutdown();

  int32_t queued_frame_count() override;
  uint32_t device_buffer_frames() const override {
    return device_buffer_frames_.load(std::memory_order_relaxed);
  }

 protected:
  // Reads the device buffer size into device_buffer_frames_ and returns it in sample frames.
  int UpdateDeviceBufferFrames(SDL_AudioDeviceID device);

  static void SDLCallback(void* userdata, SDL_AudioStream* stream, int additional_amount,
                          int total_amount);

  rex::thread::Semaphore* semaphore_ = nullptr;

  SDL_AudioStream* sdl_stream_ = nullptr;
  bool sdl_initialized_ = false;
  uint8_t sdl_device_channels_ = 0;
  // The opened device's buffer in guest frames, rounded up; 0 if SDL did not say. Set where the
  // device opens (a reopen runs on the silent output's thread), read by the audio worker.
  std::atomic<uint32_t> device_buffer_frames_ = {0};

  static const uint32_t frame_frequency_ = 48000;
  static const uint32_t frame_channels_ = 6;
  static const uint32_t channel_samples_ = 256;
  static const uint32_t frame_samples_ = frame_channels_ * channel_samples_;
  static const uint32_t frame_size_ = sizeof(float) * frame_samples_;
  std::queue<float*> frames_queued_ = {};
  std::stack<float*> frames_unused_ = {};
  std::mutex frames_mutex_ = {};
  ChannelMeter channel_meter_;
  bool channel_meter_enabled_ = false;
  // For AudioHealth, touched by the callback only: silence is a gap once the
  // first frame has played; the frames of silence spliced in back to back.
  bool health_played_ = false;
  uint32_t health_silent_run_samples_ = 0;
  OutputMix output_mix_;
  GapRamp gap_ramp_;
};

}  // namespace rex::audio::sdl
