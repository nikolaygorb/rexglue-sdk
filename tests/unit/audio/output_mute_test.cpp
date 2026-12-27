/**
 * @file        audio/output_mute_test.cpp
 * @brief       When the audio output is muted: audio_mute and audio_mute_unfocused
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 * @license     BSD 3-Clause License
 */
#include <catch2/catch_test_macros.hpp>

#include <rex/audio/downmix.h>
#include <rex/audio/flags.h>
#include <rex/cvar.h>

using rex::audio::IsOutputMuted;
using rex::audio::SetOutputWindowFocused;

namespace {

// Leaves the defaults behind for the other tests of the process.
struct Restore {
  ~Restore() {
    REXCVAR_SET(audio_mute, false);
    REXCVAR_SET(audio_mute_unfocused, false);
    SetOutputWindowFocused(true);
  }
};

}  // namespace

TEST_CASE("The focus changes nothing unless asked to", "[audio][mute]") {
  Restore restore;
  REQUIRE_FALSE(REXCVAR_GET(audio_mute_unfocused));
  CHECK_FALSE(IsOutputMuted());
  SetOutputWindowFocused(false);
  CHECK_FALSE(IsOutputMuted());
}

TEST_CASE("audio_mute_unfocused mutes only while the focus is away", "[audio][mute]") {
  Restore restore;
  REXCVAR_SET(audio_mute_unfocused, true);
  // No window has told anything yet, or the window has the focus.
  CHECK_FALSE(IsOutputMuted());
  SetOutputWindowFocused(false);
  CHECK(IsOutputMuted());
  // The option can change while the window is in the background.
  REXCVAR_SET(audio_mute_unfocused, false);
  CHECK_FALSE(IsOutputMuted());
  REXCVAR_SET(audio_mute_unfocused, true);
  SetOutputWindowFocused(true);
  CHECK_FALSE(IsOutputMuted());
}

TEST_CASE("audio_mute mutes whatever the focus is", "[audio][mute]") {
  Restore restore;
  REXCVAR_SET(audio_mute, true);
  for (bool unfocused_option : {false, true}) {
    REXCVAR_SET(audio_mute_unfocused, unfocused_option);
    for (bool focused : {false, true}) {
      SetOutputWindowFocused(focused);
      CHECK(IsOutputMuted());
    }
  }
}
