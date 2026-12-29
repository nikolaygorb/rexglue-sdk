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

#include <array>
#include <cstring>
#include <ctime>
#include <random>

#include <rex/cvar.h>
#include <rex/kernel/xboxkrnl/private.h>
#include <rex/kernel/xboxkrnl/host_time_zone.h>
#include <rex/logging.h>
#include <rex/hook.h>
#include <rex/types.h>
#include <rex/system/flags.h>
#include <rex/system/kernel_state.h>
#include <rex/system/user_module.h>
#include <rex/system/xtypes.h>

namespace rex::kernel::xboxkrnl {

namespace {

const GuestTimeZone& HostTimeZone() {
  static const auto zone = GuestTimeZoneFromLookup([](std::chrono::sys_seconds now) {
    const auto time = std::chrono::system_clock::to_time_t(now);
    std::tm local{};
    char name[32]{};
#if REX_PLATFORM_WIN32
    if (localtime_s(&local, &time)) return LocalTimeInfo{};
    auto calendar = local;
    const auto interpreted = _mkgmtime64(&calendar);
    const auto offset = std::chrono::seconds(interpreted - time);
#else
    if (!localtime_r(&time, &local)) return LocalTimeInfo{};
    const auto offset = std::chrono::seconds(local.tm_gmtoff);
#endif
    std::strftime(name, sizeof(name), "%Z", &local);
    std::string abbreviation = name;
#if REX_PLATFORM_WIN32
    if (abbreviation.find(' ') != std::string::npos) {
      abbreviation.clear();
      bool first = true;
      for (const char c : std::string_view(name)) {
        if (first && c != ' ') abbreviation.push_back(c);
        first = c == ' ';
      }
    }
#endif
    return LocalTimeInfo{std::chrono::duration_cast<std::chrono::minutes>(offset), std::move(abbreviation)};
  }, std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
  return zone;
}

// The console's network adapter. A Microsoft block from while the 360 was
// made, as XLink Kai only forwards frames from console vendors; the rest is
// new for every process so instances on one machine never share it.
const std::array<uint8_t, 6>& ConsoleMacAddress() {
  static const std::array<uint8_t, 6> mac = [] {
    std::array<uint8_t, 6> mac = {0x00, 0x1D, 0xD8};
    std::random_device random;
    for (size_t i = 3; i < mac.size(); ++i) {
      mac[i] = static_cast<uint8_t>(random());
    }
    return mac;
  }();
  return mac;
}

}  // namespace

X_STATUS xeExGetXConfigSetting(uint16_t category, uint16_t setting, void* buffer,
                               uint16_t buffer_size, uint16_t* required_size) {
  uint16_t setting_size = 0;
  alignas(uint32_t) uint8_t value[8];

  // TODO(benvanik): have real structs here that just get copied from.
  // https://free60project.github.io/wiki/XConfig.html
  // https://github.com/oukiar/freestyledash/blob/master/Freestyle/Tools/Generic/ExConfig.h
  switch (category) {
    case 0x0002:
      // XCONFIG_SECURED_CATEGORY
      switch (setting) {
        case 0x0001:  // XCONFIG_SECURED_MAC_ADDRESS
          setting_size = uint16_t(ConsoleMacAddress().size());
          std::memcpy(value, ConsoleMacAddress().data(), setting_size);
          break;
        case 0x0002:  // XCONFIG_SECURED_AV_REGION
          setting_size = 4;
          memory::store_and_swap<uint32_t>(value, 0x00001000);  // USA/Canada
          break;
        default:
          REXKRNL_WARN("Unimplemented XConfig SECURED setting 0x{:04X}", setting);
          return X_STATUS_INVALID_PARAMETER_2;
      }
      break;
    case 0x0003:
      // XCONFIG_USER_CATEGORY
      switch (setting) {
        case 0x0001:  // XCONFIG_USER_TIME_ZONE_BIAS
          setting_size = 4;
          memory::store_and_swap<uint32_t>(value, uint32_t(HostTimeZone().bias));
          break;
        case 0x0002:  // XCONFIG_USER_TIME_ZONE_STD_NAME
          setting_size = 4;
          std::memcpy(value, HostTimeZone().standard_name.data(), 4);
          break;
        case 0x0003:  // XCONFIG_USER_TIME_ZONE_DLT_NAME
          setting_size = 4;
          std::memcpy(value, HostTimeZone().daylight_name.data(), 4);
          break;
        case 0x0004:  // XCONFIG_USER_TIME_ZONE_STD_DATE
          setting_size = 4;
          std::memcpy(value, HostTimeZone().standard_date.data(), 4);
          break;
        case 0x0005:  // XCONFIG_USER_TIME_ZONE_DLT_DATE
          setting_size = 4;
          std::memcpy(value, HostTimeZone().daylight_date.data(), 4);
          break;
        case 0x0006:  // XCONFIG_USER_TIME_ZONE_STD_BIAS
          setting_size = 4;
          memory::store_and_swap<uint32_t>(value, 0);
          break;
        case 0x0007:  // XCONFIG_USER_TIME_ZONE_DLT_BIAS
          setting_size = 4;
          memory::store_and_swap<uint32_t>(value, uint32_t(HostTimeZone().daylight_bias));
          break;
        case 0x0009:  // XCONFIG_USER_LANGUAGE
          setting_size = 4;
          memory::store_and_swap<uint32_t>(value, REXCVAR_GET(user_language));
          break;
        case 0x000A:  // XCONFIG_USER_VIDEO_FLAGS
          setting_size = 4;
          memory::store_and_swap<uint32_t>(value, 0x00040000);
          break;
        case 0x000B:  // XCONFIG_USER_AUDIO_FLAGS
          setting_size = 4;
          memory::store_and_swap<uint32_t>(value, 0x00010001);
          break;
        case 0x000C:  // XCONFIG_USER_RETAIL_FLAGS
          setting_size = 4;
          memory::store_and_swap<uint32_t>(value, 0x40);
          break;
        case 0x000E:  // XCONFIG_USER_COUNTRY
          setting_size = 1;
          value[0] = static_cast<uint8_t>(REXCVAR_GET(user_country));
          break;
        case 0x0019:  // XCONFIG_USER_PC_FLAGS
          setting_size = 1;
          // XBLAllowed | XBLMembershipCreationAllowed
          value[0] = 0x03;
          break;
        default:
          REXKRNL_WARN("Unimplemented XConfig USER setting 0x{:04X}", setting);
          return X_STATUS_INVALID_PARAMETER_2;
      }
      break;
    default:
      REXKRNL_WARN("Unimplemented XConfig category 0x{:04X}", category);
      return X_STATUS_INVALID_PARAMETER_1;
  }

  if (buffer) {
    if (buffer_size < setting_size) {
      return X_STATUS_BUFFER_TOO_SMALL;
    }
    std::memcpy(buffer, value, setting_size);
  } else {
    if (buffer_size) {
      return X_STATUS_INVALID_PARAMETER_3;
    }
  }

  if (required_size) {
    *required_size = setting_size;
  }

  return X_STATUS_SUCCESS;
}

u32 ExGetXConfigSetting_entry(u16 category, u16 setting, mapped_void buffer_ptr, u16 buffer_size,
                              mapped_u16 required_size_ptr) {
  uint16_t required_size = 0;
  X_STATUS result =
      xeExGetXConfigSetting(category, setting, buffer_ptr, buffer_size, &required_size);

  if (required_size_ptr) {
    *required_size_ptr = required_size;
  }

  return result;
}

u32 ExSetXConfigSetting_entry(u32 category, u32 setting, mapped_void buffer_ptr, u32 buffer_size) {
  // XConfig is read-only here (ExGetXConfigSetting serves fixed values), so the
  // change is accepted and not stored.
  REXKRNL_DEBUG("ExSetXConfigSetting: category {:04X} setting {:04X} not stored",
                uint32_t(category) & 0xFFFF, uint32_t(setting) & 0xFFFF);
  return X_STATUS_SUCCESS;
}

}  // namespace rex::kernel::xboxkrnl

REX_EXPORT(__imp__ExGetXConfigSetting, rex::kernel::xboxkrnl::ExGetXConfigSetting_entry)
REX_EXPORT(__imp__ExSetXConfigSetting, rex::kernel::xboxkrnl::ExSetXConfigSetting_entry)
