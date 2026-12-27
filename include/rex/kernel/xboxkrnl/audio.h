#pragma once
/**
 * @file        rex/kernel/xboxkrnl/audio.h
 * @brief       Speaker configuration values reported by XAudioGetSpeakerConfig
 *              and the ducker settings titles read
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <atomic>
#include <cstdint>
#include <optional>
#include <string_view>

namespace rex::kernel::xboxkrnl {

// XCONFIG_USER_AUDIO_FLAGS: the low word is the analog mode, the high word the
// digital one. Titles mix 5.1 frames whatever this says; some choose their
// surround panning, matrix encoding or a stereo mix from it.
constexpr uint32_t kAudioFlagDolbyProLogic = 0x00000001;
constexpr uint32_t kAudioFlagAnalogMono = 0x00000002;
constexpr uint32_t kAudioFlagDigitalStereo = 0x00000000;
constexpr uint32_t kAudioFlagDolbyDigital = 0x00010000;

// The value for the audio_speaker_config setting: "dolby_digital" (the
// console default, digital 5.1 with Pro Logic on the analog output),
// "pro_logic" (analog surround matrixed into stereo), "stereo" (digital
// stereo), "mono". Anything else gives no value.
inline std::optional<uint32_t> SpeakerConfigFromSetting(std::string_view setting) {
  if (setting == "dolby_digital") {
    return kAudioFlagDolbyDigital | kAudioFlagDolbyProLogic;
  }
  if (setting == "pro_logic") {
    return kAudioFlagDolbyProLogic;
  }
  if (setting == "stereo") {
    return kAudioFlagDigitalStereo;
  }
  if (setting == "mono") {
    return kAudioFlagAnalogMono;
  }
  return std::nullopt;
}

// The console's ducker lowers the game's sound while a chat voice is heard.
// Titles that mix for themselves (XAudio2 and Wwise ones) read its settings and
// apply it: they compare a channel's level with the threshold and, once it is
// reached, lower the others to the level for the hold time.
//
// There is no chat to duck for, so until a title sets its own values the
// threshold is one no level reaches and the level changes nothing. The times
// are never used then; they are not 0 because titles divide by what they make
// of them. The console's own defaults are not known.
struct DuckerSettings {
  static constexpr float kUnreachableThreshold = 1.0e9f;

  std::atomic<bool> enabled{false};
  std::atomic<float> level{1.0f};
  std::atomic<float> threshold{kUnreachableThreshold};
  std::atomic<float> attack_time{1.0f};
  std::atomic<float> release_time{1.0f};
  std::atomic<float> hold_time{1.0f};
};

}  // namespace rex::kernel::xboxkrnl
