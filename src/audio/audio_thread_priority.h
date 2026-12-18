/**
 * @file        audio/audio_thread_priority.h
 * @brief       Host priority of the SDK's audio threads (audio_thread_priority)
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */
#pragma once

#include <algorithm>

#include <rex/audio/flags.h>
#include <rex/thread.h>

namespace rex::audio {

// Gives a started audio thread the priority audio_thread_priority names. At 0
// it keeps the priority it was created with.
inline void ApplyAudioThreadPriority(rex::thread::Thread* thread) {
  if (!thread) {
    return;
  }
  switch (std::clamp(REXCVAR_GET(audio_thread_priority), -2, 2)) {
    case -2:
      thread->set_priority(rex::thread::ThreadPriority::kLowest);
      break;
    case -1:
      thread->set_priority(rex::thread::ThreadPriority::kBelowNormal);
      break;
    case 1:
      thread->set_priority(rex::thread::ThreadPriority::kAboveNormal);
      break;
    case 2:
      thread->set_priority(rex::thread::ThreadPriority::kHighest);
      break;
    default:
      break;
  }
}

}  // namespace rex::audio
