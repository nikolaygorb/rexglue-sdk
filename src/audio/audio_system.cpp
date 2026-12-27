/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <rex/assert.h>
#include <chrono>
#include <string>

#include <rex/audio/audio_driver.h>
#include <rex/audio/audio_health.h>
#include <rex/audio/audio_system.h>
#include <rex/audio/flags.h>
#include <rex/audio/xma/decoder.h>
#include <rex/dbg.h>
#include <rex/logging.h>
#include <rex/math.h>
#include <rex/memory/ring_buffer.h>
#include <rex/platform.h>
#include <rex/stream.h>
#include <rex/string/buffer.h>
#include <rex/system/thread_state.h>
#include <rex/thread.h>
#include <rex/cvar.h>

#include "audio_callback_pacer.h"
#include "audio_thread_priority.h"

REXCVAR_DEFINE_INT32(
    audio_maxqframes, 8, "Audio",
    "Max buffered audio frames (range 4-64). Lower reduces latency but may cause stuttering.");

REXCVAR_DEFINE_INT32(audio_health_log_seconds, 10, "Audio",
                     "Seconds between audio health lines at info level. A line is logged only "
                     "when the output ran out of queued frames (gaps of silence, heard as "
                     "crackle) or a guest audio callback took longer than two frames (10.7 ms); "
                     "it also counts XMA decoders opened. 0 = off")
    .range(0, 3600);

REXCVAR_DEFINE_INT32(audio_thread_priority, 1, "Audio",
                     "Host priority of the audio worker and the XMA decoder thread: -2 lowest, "
                     "-1 below normal, 0 normal, 1 above normal (default), 2 highest. The worker "
                     "runs the guest's audio callback every 5.3 ms; above normal keeps busy game "
                     "threads from delaying it into gaps of silence")
    .range(-2, 2)
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

// Off on Windows: WASAPI takes about two frames at a time and never showed the fault, and the
// plain loop stays exactly as it was there.
REXCVAR_DEFINE_BOOL(audio_pace_callbacks, !REX_PLATFORM_WIN32, "Audio",
                    "Ask the game for audio frames evenly spaced in time (about one every 4.8 ms) "
                    "instead of as many at once as the device took. Devices that take several "
                    "frames at a time (Bluetooth, some PipeWire / PulseAudio setups) otherwise "
                    "get empty frames at each new sound, heard as crackle. On by default on "
                    "Linux and macOS")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(audio_adaptive_pacing, false, "Audio",
                    "Use device-queue feedback to pace guest audio callbacks near the console frame interval")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

// As with normal Microsoft, there are like twelve different ways to access
// the audio APIs. Early games use XMA*() methods almost exclusively to touch
// decoders. Later games use XAudio*() and direct memory writes to the XMA
// structures (as opposed to the XMA* calls), meaning that we have to support
// both.
//
// For ease of implementation, most audio related processing is handled in
// AudioSystem, and the functions here call off to it.
// The XMA*() functions just manipulate the audio system in the guest context
// and let the normal AudioSystem handling take it, to prevent duplicate
// implementations. They can be found in xboxkrnl_audio_xma.cc

namespace rex::audio {

namespace {
constexpr std::chrono::milliseconds kWorkerShutdownTimeout{500};

// A guest frame: 256 samples at 48 kHz.
constexpr double kFrameMs = 256.0 * 1000.0 / 48000.0;
constexpr uint64_t kSlowCallbackUs = 2 * 256 * 1000000 / 48000;

void LogHealthWindow(const AudioHealth::Window& window, int64_t seconds, uint32_t queued_frames) {
  if (!window.Notable(kSlowCallbackUs)) {
    return;
  }
  REXAPU_INFO(
      "audio health, last {} s: {} gaps in the output ({} frames of silence, longest {:.1f} ms), "
      "fewest queued {}/{}; {} guest callbacks, slowest {:.1f} ms; {} XMA decoders opened",
      seconds, window.gaps, window.silent_frames, window.longest_gap_frames * kFrameMs,
      window.min_queue == AudioHealth::kNoQueueSample ? std::string("-")
                                                      : std::to_string(window.min_queue),
      queued_frames, window.callbacks, window.slowest_callback_us / 1000.0, window.xma_opens);
}
}  // namespace

AudioSystem::AudioSystem(runtime::FunctionDispatcher* function_dispatcher)
    : memory_(function_dispatcher->memory()),
      function_dispatcher_(function_dispatcher),
      worker_running_(false) {
  queued_frames_ = std::min(
      static_cast<uint32_t>(kMaximumQueuedFrames),
      std::max(static_cast<uint32_t>(REXCVAR_GET(audio_maxqframes)), static_cast<uint32_t>(4)));

  for (size_t i = 0; i < kMaximumClientCount; ++i) {
    client_semaphores_[i] = rex::thread::Semaphore::Create(0, queued_frames_);
    assert_not_null(client_semaphores_[i]);
    wait_handles_[i] = client_semaphores_[i].get();
  }
  shutdown_event_ = rex::thread::Event::CreateAutoResetEvent(false);
  assert_not_null(shutdown_event_);
  wait_handles_[kMaximumClientCount] = shutdown_event_.get();

  xma_decoder_ = std::make_unique<rex::audio::XmaDecoder>(function_dispatcher_);

  resume_event_ = rex::thread::Event::CreateAutoResetEvent(false);
  assert_not_null(resume_event_);
}

AudioSystem::~AudioSystem() {
  if (xma_decoder_) {
    xma_decoder_->Shutdown();
  }
}

X_STATUS AudioSystem::Setup(system::KernelState* kernel_state) {
  X_STATUS result = xma_decoder_->Setup(kernel_state);
  if (result) {
    return result;
  }

  worker_running_ = true;
  worker_thread_ = system::object_ref<system::XHostThread>(
      new system::XHostThread(kernel_state, 128 * 1024, 0, [this]() {
        WorkerThreadMain();
        return 0;
      }));

  worker_thread_->set_name("Audio Worker");
  worker_thread_->Create();
  ApplyAudioThreadPriority(worker_thread_->thread());

  return X_STATUS_SUCCESS;
}

void AudioSystem::WorkerThreadMain() {
  // Initialize driver and ringbuffer.
  Initialize();

  // Main run loop.
  uint32_t diag_pump_count = 0;
  using HealthClock = std::chrono::steady_clock;
  HealthClock::time_point health_window_start = HealthClock::now();
  AudioHealth::Get().Take();

  // Read once, at the worker's start (audio_pace_callbacks). Off: a semaphore count runs the
  // callback at once, as before.
  const bool adaptive = REXCVAR_GET(audio_adaptive_pacing);
  const bool paced = REXCVAR_GET(audio_pace_callbacks) || adaptive;
  AudioCallbackPacer<kMaximumClientCount> pacer(adaptive);
  constexpr std::chrono::milliseconds kIdleTimeout(500);

  while (worker_running_) {
    if (const int32_t seconds = REXCVAR_GET(audio_health_log_seconds); seconds > 0) {
      const HealthClock::time_point now = HealthClock::now();
      if (now - health_window_start >= std::chrono::seconds(seconds)) {
        LogHealthWindow(AudioHealth::Get().Take(),
                        std::chrono::duration_cast<std::chrono::seconds>(now - health_window_start)
                            .count(),
                        queued_frames_);
        health_window_start = now;
      }
    }

    // Paced: one frame for each client that is owed one, if it is due or its queue is low.
    if (paced) {
      for (size_t i = 0; i < kMaximumClientCount && worker_running_; ++i) {
        if (!pacer.owed(i)) {
          continue;
        }
        bool due = false;
        uint32_t generation = 0;
        {
          std::lock_guard<std::mutex> clients_lock(clients_mutex_);
          const ClientSlot& client = clients_[i];
          generation = client.generation;
          // The driver is destroyed only after its slot is reset under this mutex.
          AudioDriver* driver = client.in_use ? client.driver : nullptr;
          const int32_t depth = driver ? driver->queued_frame_count() : -1;
          const uint32_t device_frames = driver ? driver->device_buffer_frames() : 0;
          due = pacer.Due(i, client.generation, depth,
                          AudioCallbackPacer<kMaximumClientCount>::LowWater(queued_frames_,
                                                                            device_frames),
                          HealthClock::now(), std::max(2u, queued_frames_ - std::min(device_frames, queued_frames_)));
        }
        if (!due) {
          continue;
        }
        const HealthClock::time_point dispatch_time = HealthClock::now();
        if (RunClientCallback(i, generation, diag_pump_count)) {
          pacer.Dispatched(i, dispatch_time);
        } else {
          pacer.Drop(i);
        }
      }
      if (!worker_running_) {
        break;
      }
    }

    // These handles signify the number of submitted samples. Once we reach
    // 64 samples, we wait until our audio backend releases a semaphore
    // (signaling a sample has finished playing)
    const std::chrono::milliseconds timeout =
        paced ? pacer.Timeout(HealthClock::now(), kIdleTimeout) : kIdleTimeout;
    std::array<uint32_t, kMaximumClientCount> wait_generations;
    {
      std::lock_guard lock(clients_mutex_);
      for (size_t i = 0; i < kMaximumClientCount; ++i) {
        wait_generations[i] = clients_[i].generation;
      }
    }
    auto result =
        rex::thread::WaitAny(wait_handles_, rex::countof(wait_handles_), true, timeout);
    if (result.first == rex::thread::WaitResult::kFailed) {
      REXAPU_WARN("AudioWorker: WaitAny failed");
      // A wait that keeps failing returns at once.
      rex::thread::Sleep(std::chrono::milliseconds(1));
      continue;
    }

    if (result.first == rex::thread::WaitResult::kTimeout) {
      if (diag_pump_count < 5 && !paced) {
        REXAPU_NOISY_DEBUG("AudioWorker: WaitAny timed out (no semaphore signals)");
      }
    }

    if (result.first == thread::WaitResult::kSuccess && result.second == kMaximumClientCount) {
      // Shutdown event signaled.
      if (paused_) {
        pause_fence_.Signal();
        thread::Wait(resume_event_.get(), false);
        // The output played silence while the guest was paused: no gaps.
        AudioHealth::Get().Take();
        health_window_start = HealthClock::now();
        pacer.Restart(health_window_start);
      }

      continue;
    }

    if (result.first == rex::thread::WaitResult::kSuccess) {
      auto index = result.second;
      uint32_t generation;
      {
        std::lock_guard<std::mutex> clients_lock(clients_mutex_);
        const auto& client = clients_[index];
        if (!client.in_use || client.retiring) {
          continue;
        }
        generation = client.generation;
        if (generation != wait_generations[index]) {
          // A slot was registered during the wait. Return a consumed credit
          // if there is room; a full semaphore means it came from the old slot.
          client_semaphores_[index]->Release(1, nullptr);
          continue;
        }
      }
      if (paced) {
        pacer.Owe(index, generation, HealthClock::now());
      } else {
        RunClientCallback(index, generation, diag_pump_count);
      }
    }

    if (!worker_running_) {
      break;
    }
  }
  worker_running_ = false;

  // TODO(benvanik): call module API to kill?
}

bool AudioSystem::RunClientCallback(size_t index, uint32_t generation, uint32_t& diag_pump_count) {
  using HealthClock = std::chrono::steady_clock;

  // UnregisterClient waits on this after clearing in_use, so the client
  // can't go away while its callback runs.
  std::lock_guard<std::recursive_mutex> callback_lock(clients_[index].callback_mutex);

  uint32_t client_callback = 0;
  uint32_t client_callback_arg = 0;
  {
    std::lock_guard<std::mutex> clients_lock(clients_mutex_);
    if (clients_[index].in_use && clients_[index].generation == generation) {
      client_callback = clients_[index].callback;
      client_callback_arg = clients_[index].wrapped_callback_arg;
    }
  }

  if (!client_callback) {
    REXAPU_DEBUG("AudioWorker: semaphore signaled for client {} but callback is 0", index);
    return false;
  }
  if (diag_pump_count < 10) {
    REXAPU_DEBUG("AudioWorker: dispatching callback {:08X} with arg {:08X} for client {}",
                 client_callback, client_callback_arg, index);
  }
  SCOPE_profile_cpu_i("apu", "rex::audio::AudioSystem->client_callback");
  uint64_t args[] = {client_callback_arg};
  // A title's callback may wait for its own mixing thread, so this is
  // the time the guest took to produce the frame.
  const HealthClock::time_point callback_start = HealthClock::now();
  function_dispatcher_->Execute(worker_thread_->thread_state(), client_callback, args,
                                rex::countof(args));
  AudioHealth::Get().AddCallback(static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(HealthClock::now() - callback_start)
          .count()));
  if (diag_pump_count < 10) {
    REXAPU_DEBUG("AudioWorker: callback returned for client {}", index);
  }
  diag_pump_count++;
  return true;
}

int AudioSystem::FindFreeClient() {
  for (size_t i = 0; i < kMaximumClientCount; i++) {
    auto& client = clients_[i];
    if (!client.in_use && !client.retiring) {
      return i;
    }
  }

  return -1;
}

void AudioSystem::Initialize() {}

void AudioSystem::ResetClient(ClientSlot& client) {
  client.driver = nullptr;
  client.callback = 0;
  client.callback_arg = 0;
  client.wrapped_callback_arg = 0;
  client.in_use = false;
}

void AudioSystem::Shutdown() {
  if (!worker_running_) {
    return;
  }

  // Shut down XMA decoder first - its worker can stall in FFmpeg
  if (xma_decoder_) {
    xma_decoder_->Shutdown();
  }

  worker_running_ = false;
  shutdown_event_->Set();
  // A paused worker waits for the resume.
  resume_event_->Set();
  if (worker_thread_) {
    // The worker may be stuck inside a guest callback that is itself blocked on
    // guest objects (e.g. KeWaitForMultipleObjects), so terminating is the last
    // resort. Give it a chance to unwind first: TerminateThread abandons any
    // lock the thread holds, including the CRT heap lock.
    rex::thread::Thread* host_thread = worker_thread_->thread();
    bool exited = host_thread && rex::thread::Wait(host_thread, false, kWorkerShutdownTimeout) ==
                                     rex::thread::WaitResult::kSuccess;
    if (!exited) {
      REXAPU_WARN("Audio worker did not exit within {} ms; terminating",
                  kWorkerShutdownTimeout.count());
      worker_thread_->Terminate(0);
    }
    worker_thread_.reset();
  }

  // Destroy all active client drivers (closes SDL audio devices, stopping
  // callback threads) before the semaphores they reference are destroyed.
  uint32_t wrapped_callback_args[kMaximumClientCount] = {};
  {
    std::lock_guard<std::mutex> clients_lock(clients_mutex_);
    for (size_t i = 0; i < kMaximumClientCount; i++) {
      if (clients_[i].in_use) {
        DestroyDriver(clients_[i].driver);
        wrapped_callback_args[i] = clients_[i].wrapped_callback_arg;
        ResetClient(clients_[i]);
      }
    }
  }
  // Outside clients_mutex_, as the heap takes the global lock.
  for (uint32_t wrapped_callback_arg : wrapped_callback_args) {
    if (wrapped_callback_arg) {
      memory()->SystemHeapFree(wrapped_callback_arg);
    }
  }
}

X_STATUS AudioSystem::RegisterClient(uint32_t callback, uint32_t callback_arg, size_t* out_index) {
  REXAPU_DEBUG("AudioSystem::RegisterClient: callback={:08X} callback_arg={:08X}", callback,
               callback_arg);
  // Outside clients_mutex_, as the heap takes the global lock.
  uint32_t ptr = memory()->SystemHeapAlloc(0x4);
  memory::store_and_swap<uint32_t>(memory()->TranslateVirtual(ptr), callback_arg);

  std::unique_lock<std::mutex> clients_lock(clients_mutex_);

  auto index = FindFreeClient();
  assert_true(index >= 0);
  if (index < 0) {
    clients_lock.unlock();
    memory()->SystemHeapFree(ptr);
    return X_STATUS_UNSUCCESSFUL;
  }
  REXAPU_DEBUG("AudioSystem::RegisterClient: using client index={} queued_frames={}", index,
               queued_frames_);

  auto client_semaphore = client_semaphores_[index].get();

  AudioDriver* driver;
  auto result = CreateDriver(index, client_semaphore, &driver);
  if (XFAILED(result)) {
    clients_lock.unlock();
    memory()->SystemHeapFree(ptr);
    return result;
  }
  assert_not_null(driver);

  auto& client = clients_[index];
  client.driver = driver;
  client.callback = callback;
  client.callback_arg = callback_arg;
  client.wrapped_callback_arg = ptr;
  client.in_use = true;
  ++client.generation;
  auto ret = client_semaphore->Release(queued_frames_, nullptr);
  assert_true(ret);

  if (out_index) {
    *out_index = index;
  }

  return X_STATUS_SUCCESS;
}

void AudioSystem::SubmitFrame(size_t index, uint32_t samples_ptr) {
  SCOPE_profile_cpu_f("apu");

  static uint32_t submit_count = 0;
  if (submit_count < 10) {
    REXAPU_DEBUG("AudioSystem::SubmitFrame called: index={} samples_ptr={:08X}", index,
                 samples_ptr);
    submit_count++;
  }

  std::lock_guard<std::mutex> clients_lock(clients_mutex_);
  assert_true(index < kMaximumClientCount);
  // A title can submit a last frame after unregistering its client.
  if (!clients_[index].driver) {
    return;
  }
  (clients_[index].driver)->SubmitFrame(samples_ptr);
}

void AudioSystem::UnregisterClient(size_t index) {
  SCOPE_profile_cpu_f("apu");

  assert_true(index < kMaximumClientCount);
  AudioDriver* driver;
  {
    std::lock_guard<std::mutex> clients_lock(clients_mutex_);
    if (!clients_[index].in_use) {
      return;
    }
    driver = clients_[index].driver;
    clients_[index].retiring = true;
    ++clients_[index].generation;
    // wrapped_callback_arg is leaked: a callback in flight may hold it.
    ResetClient(clients_[index]);
  }

  // Wait for a callback in flight. Not under clients_mutex_: the callback
  // re-enters (SubmitFrame).
  clients_[index].callback_mutex.lock();
  clients_[index].callback_mutex.unlock();

  if (driver) {
    DestroyDriver(driver);
  }

  // Drain the semaphore of its count.
  auto client_semaphore = client_semaphores_[index].get();
  rex::thread::WaitResult wait_result;
  do {
    wait_result = rex::thread::Wait(client_semaphore, false, std::chrono::milliseconds(0));
  } while (wait_result == rex::thread::WaitResult::kSuccess);
  assert_true(wait_result == rex::thread::WaitResult::kTimeout);
  {
    std::lock_guard lock(clients_mutex_);
    clients_[index].retiring = false;
  }
}

bool AudioSystem::Save(stream::ByteStream* stream) {
  stream->Write(kAudioSaveSignature);

  // Count the number of used clients first.
  // Any gaps should be handled gracefully.
  uint32_t used_clients = 0;
  for (size_t i = 0; i < kMaximumClientCount; i++) {
    if (clients_[i].in_use) {
      used_clients++;
    }
  }

  stream->Write(used_clients);
  for (uint32_t i = 0; i < kMaximumClientCount; i++) {
    auto& client = clients_[i];
    if (!client.in_use) {
      continue;
    }

    stream->Write(i);
    stream->Write(client.callback);
    stream->Write(client.callback_arg);
    stream->Write(client.wrapped_callback_arg);
  }

  return true;
}

bool AudioSystem::Restore(stream::ByteStream* stream) {
  if (stream->Read<uint32_t>() != kAudioSaveSignature) {
    REXAPU_ERROR("AudioSystem::Restore - Invalid magic value!");
    return false;
  }

  uint32_t num_clients = stream->Read<uint32_t>();
  for (uint32_t i = 0; i < num_clients; i++) {
    auto id = stream->Read<uint32_t>();
    assert_true(id < kMaximumClientCount);

    auto& client = clients_[id];

    // Reset the semaphore and recreate the driver ourselves.
    if (client.driver) {
      UnregisterClient(id);
    }

    std::lock_guard clients_lock(clients_mutex_);
    client.callback = stream->Read<uint32_t>();
    client.callback_arg = stream->Read<uint32_t>();
    client.wrapped_callback_arg = stream->Read<uint32_t>();

    auto client_semaphore = client_semaphores_[id].get();

    AudioDriver* driver = nullptr;
    auto status = CreateDriver(id, client_semaphore, &driver);
    if (XFAILED(status)) {
      REXAPU_ERROR(
          "AudioSystem::Restore - Call to CreateDriver failed with status "
          "{:08X}",
          status);
      ResetClient(client);
      return false;
    }

    assert_not_null(driver);
    client.driver = driver;
    client.in_use = true;
    ++client.generation;
    auto ret = client_semaphore->Release(queued_frames_, nullptr);
    assert_true(ret);
  }

  return true;
}

void AudioSystem::Pause() {
  if (paused_) {
    return;
  }
  paused_ = true;

  // Kind of a hack, but it works.
  shutdown_event_->Set();
  pause_fence_.Wait();

  xma_decoder_->Pause();
}

void AudioSystem::Resume() {
  if (!paused_) {
    return;
  }
  paused_ = false;

  resume_event_->Set();

  xma_decoder_->Resume();
}

}  // namespace rex::audio
