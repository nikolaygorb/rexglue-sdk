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

// Disable warnings about unused parameters for kernel functions
#pragma GCC diagnostic ignored "-Wunused-parameter"

#include <atomic>

#include <rex/audio/audio_system.h>
#include <rex/cvar.h>
#include <rex/kernel/xboxkrnl/audio.h>
#include <rex/kernel/xboxkrnl/private.h>
#include <rex/logging.h>
#include <rex/hook.h>
#include <rex/types.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xtypes.h>

namespace rex::kernel::xboxkrnl {
using namespace rex::system;

REXCVAR_DEFINE_STRING(audio_speaker_config, "dolby_digital", "Audio",
                      "Speaker setup reported to the game (XAudioGetSpeakerConfig): dolby_digital "
                      "(the console default: digital 5.1, Pro Logic on the analog output), "
                      "pro_logic (analog surround matrixed into stereo), stereo, mono. The game "
                      "mixes 5.1 either way; some choose their surround panning or a stereo mix "
                      "from it. A value the game sets itself (XAudioSetSpeakerConfig) wins")
    .allowed({"dolby_digital", "pro_logic", "stereo", "mono"})
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

namespace {
// What the title set with XAudioSetSpeakerConfig, read back by
// XAudioGetSpeakerConfig (xenia-edge keeps it the same way). The host output
// keeps its own layout: only the value reported to the title changes.
std::atomic<uint32_t> g_speaker_config{0};
std::atomic<bool> g_speaker_config_set{false};

DuckerSettings g_ducker;
}  // namespace

u32 XAudioGetSpeakerConfig_entry(mapped_u32 config_ptr) {
  if (!config_ptr) {
    return X_E_INVALIDARG;
  }
  if (g_speaker_config_set.load(std::memory_order_acquire)) {
    *config_ptr = g_speaker_config.load(std::memory_order_relaxed);
    return X_ERROR_SUCCESS;
  }
  *config_ptr = SpeakerConfigFromSetting(REXCVAR_GET(audio_speaker_config))
                    .value_or(kAudioFlagDolbyDigital | kAudioFlagDolbyProLogic);
  return X_ERROR_SUCCESS;
}

u32 XAudioSetSpeakerConfig_entry(u32 config) {
  g_speaker_config.store(config, std::memory_order_relaxed);
  g_speaker_config_set.store(true, std::memory_order_release);
  return X_ERROR_SUCCESS;
}

u32 XAudioGetVoiceCategoryVolumeChangeMask_entry(mapped_void driver_ptr, mapped_u32 out_ptr) {
  assert_true((driver_ptr.guest_address() & 0xFFFF0000) == 0x41550000);

  rex::thread::MaybeYield();

  // Checking these bits to see if any voice volume changed.
  // I think.
  *out_ptr = 0;
  return X_ERROR_SUCCESS;
}

u32 XAudioGetVoiceCategoryVolume_entry(u32 unk, mapped_f32 out_ptr) {
  // Expects a floating point single. Volume %?
  *out_ptr = 1.0f;

  return X_ERROR_SUCCESS;
}

u32 XAudioEnableDucker_entry(u32 enable) {
  g_ducker.enabled.store(enable != 0, std::memory_order_relaxed);
  return X_ERROR_SUCCESS;
}

u32 XAudioIsDuckerEnabled_entry() {
  return g_ducker.enabled.load(std::memory_order_relaxed) ? 1 : 0;
}

// The values are singles in f1. As stubs the getters left there whatever the
// title had computed last, and it ducked its sound by that.
f32 XAudioGetDuckerLevel_entry() {
  return g_ducker.level.load(std::memory_order_relaxed);
}

u32 XAudioSetDuckerLevel_entry(f32 value) {
  g_ducker.level.store(value, std::memory_order_relaxed);
  return X_ERROR_SUCCESS;
}

f32 XAudioGetDuckerThreshold_entry() {
  return g_ducker.threshold.load(std::memory_order_relaxed);
}

u32 XAudioSetDuckerThreshold_entry(f32 value) {
  g_ducker.threshold.store(value, std::memory_order_relaxed);
  return X_ERROR_SUCCESS;
}

f32 XAudioGetDuckerAttackTime_entry() {
  return g_ducker.attack_time.load(std::memory_order_relaxed);
}

u32 XAudioSetDuckerAttackTime_entry(f32 value) {
  g_ducker.attack_time.store(value, std::memory_order_relaxed);
  return X_ERROR_SUCCESS;
}

f32 XAudioGetDuckerReleaseTime_entry() {
  return g_ducker.release_time.load(std::memory_order_relaxed);
}

u32 XAudioSetDuckerReleaseTime_entry(f32 value) {
  g_ducker.release_time.store(value, std::memory_order_relaxed);
  return X_ERROR_SUCCESS;
}

f32 XAudioGetDuckerHoldTime_entry() {
  return g_ducker.hold_time.load(std::memory_order_relaxed);
}

u32 XAudioSetDuckerHoldTime_entry(f32 value) {
  g_ducker.hold_time.store(value, std::memory_order_relaxed);
  return X_ERROR_SUCCESS;
}

u32 XAudioRegisterRenderDriverClient_entry(mapped_u32 callback_ptr, mapped_u32 driver_ptr) {
  REXKRNL_DEBUG("XAudioRegisterRenderDriverClient called! callback_ptr={:08X} driver_ptr={:08X}",
                callback_ptr.guest_address(), driver_ptr.guest_address());
  if (!callback_ptr) {
    return X_E_INVALIDARG;
  }

  uint32_t callback = callback_ptr[0];

  if (!callback) {
    return X_E_INVALIDARG;
  }
  uint32_t callback_arg = callback_ptr[1];

  auto* audio_system =
      static_cast<audio::AudioSystem*>(REX_KERNEL_STATE()->emulator()->audio_system());

  size_t index;
  auto result = audio_system->RegisterClient(callback, callback_arg, &index);
  if (XFAILED(result)) {
    return result;
  }

  assert_true(!(index & ~0x0000FFFF));
  *driver_ptr = 0x41550000 | (static_cast<uint32_t>(index) & 0x0000FFFF);
  return X_ERROR_SUCCESS;
}

u32 XAudioUnregisterRenderDriverClient_entry(mapped_void driver_ptr) {
  assert_true((driver_ptr.guest_address() & 0xFFFF0000) == 0x41550000);

  auto* audio_system =
      static_cast<audio::AudioSystem*>(REX_KERNEL_STATE()->emulator()->audio_system());
  audio_system->UnregisterClient(driver_ptr.guest_address() & 0x0000FFFF);
  return X_ERROR_SUCCESS;
}

u32 XAudioSubmitRenderDriverFrame_entry(mapped_void driver_ptr, mapped_void samples_ptr) {
  assert_true((driver_ptr.guest_address() & 0xFFFF0000) == 0x41550000);

  static uint32_t submit_krnl_count = 0;
  if (submit_krnl_count < 10) {
    REXKRNL_DEBUG("XAudioSubmitRenderDriverFrame: driver={:08X} samples={:08X}",
                  driver_ptr.guest_address(), samples_ptr.guest_address());
    submit_krnl_count++;
  }

  auto* audio_system =
      static_cast<audio::AudioSystem*>(REX_KERNEL_STATE()->emulator()->audio_system());
  audio_system->SubmitFrame(driver_ptr.guest_address() & 0x0000FFFF, samples_ptr.guest_address());

  return X_ERROR_SUCCESS;
}

}  // namespace rex::kernel::xboxkrnl

REX_EXPORT(__imp__XAudioGetSpeakerConfig, rex::kernel::xboxkrnl::XAudioGetSpeakerConfig_entry)
REX_EXPORT(__imp__XAudioSetSpeakerConfig, rex::kernel::xboxkrnl::XAudioSetSpeakerConfig_entry)
REX_EXPORT(__imp__XAudioGetVoiceCategoryVolumeChangeMask,
           rex::kernel::xboxkrnl::XAudioGetVoiceCategoryVolumeChangeMask_entry)
REX_EXPORT(__imp__XAudioGetVoiceCategoryVolume,
           rex::kernel::xboxkrnl::XAudioGetVoiceCategoryVolume_entry)
REX_EXPORT(__imp__XAudioEnableDucker, rex::kernel::xboxkrnl::XAudioEnableDucker_entry)
REX_EXPORT(__imp__XAudioIsDuckerEnabled, rex::kernel::xboxkrnl::XAudioIsDuckerEnabled_entry)
REX_EXPORT(__imp__XAudioGetDuckerLevel, rex::kernel::xboxkrnl::XAudioGetDuckerLevel_entry)
REX_EXPORT(__imp__XAudioSetDuckerLevel, rex::kernel::xboxkrnl::XAudioSetDuckerLevel_entry)
REX_EXPORT(__imp__XAudioGetDuckerThreshold, rex::kernel::xboxkrnl::XAudioGetDuckerThreshold_entry)
REX_EXPORT(__imp__XAudioSetDuckerThreshold, rex::kernel::xboxkrnl::XAudioSetDuckerThreshold_entry)
REX_EXPORT(__imp__XAudioGetDuckerAttackTime, rex::kernel::xboxkrnl::XAudioGetDuckerAttackTime_entry)
REX_EXPORT(__imp__XAudioSetDuckerAttackTime, rex::kernel::xboxkrnl::XAudioSetDuckerAttackTime_entry)
REX_EXPORT(__imp__XAudioGetDuckerReleaseTime,
           rex::kernel::xboxkrnl::XAudioGetDuckerReleaseTime_entry)
REX_EXPORT(__imp__XAudioSetDuckerReleaseTime,
           rex::kernel::xboxkrnl::XAudioSetDuckerReleaseTime_entry)
REX_EXPORT(__imp__XAudioGetDuckerHoldTime, rex::kernel::xboxkrnl::XAudioGetDuckerHoldTime_entry)
REX_EXPORT(__imp__XAudioSetDuckerHoldTime, rex::kernel::xboxkrnl::XAudioSetDuckerHoldTime_entry)
REX_EXPORT(__imp__XAudioRegisterRenderDriverClient,
           rex::kernel::xboxkrnl::XAudioRegisterRenderDriverClient_entry)
REX_EXPORT(__imp__XAudioUnregisterRenderDriverClient,
           rex::kernel::xboxkrnl::XAudioUnregisterRenderDriverClient_entry)
REX_EXPORT(__imp__XAudioSubmitRenderDriverFrame,
           rex::kernel::xboxkrnl::XAudioSubmitRenderDriverFrame_entry)

REX_EXPORT_STUB(__imp__XAudioRenderDriverInitialize);
REX_EXPORT_STUB(__imp__XAudioRenderDriverLock);
REX_EXPORT_STUB(__imp__XAudioSetVoiceCategoryVolume);
REX_EXPORT_STUB(__imp__XAudioBeginDigitalBypassMode);
REX_EXPORT_STUB(__imp__XAudioEndDigitalBypassMode);
REX_EXPORT_STUB(__imp__XAudioSubmitDigitalPacket);
REX_EXPORT_STUB(__imp__XAudioQueryDriverPerformance);
REX_EXPORT_STUB(__imp__XAudioGetRenderDriverThread);
REX_EXPORT_STUB(__imp__XAudioOverrideSpeakerConfig);
REX_EXPORT_STUB(__imp__XAudioSuspendRenderDriverClients);
REX_EXPORT_STUB(__imp__XAudioRegisterRenderDriverMECClient);
REX_EXPORT_STUB(__imp__XAudioUnregisterRenderDriverMECClient);
REX_EXPORT_STUB(__imp__XAudioCaptureRenderDriverFrame);
REX_EXPORT_STUB(__imp__XAudioGetRenderDriverTic);
REX_EXPORT_STUB(__imp__XAudioGetUnderrunCount);
REX_EXPORT_STUB(__imp__XAudioSetProcessFrameCallback);
