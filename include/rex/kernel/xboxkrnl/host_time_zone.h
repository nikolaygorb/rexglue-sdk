#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace rex::kernel::xboxkrnl {

struct LocalTimeInfo {
  std::chrono::minutes offset{};
  std::string name;
};

struct GuestTimeZone {
  int32_t bias = 0;
  int32_t daylight_bias = 0;
  std::array<uint8_t, 4> standard_name{}, daylight_name{}, standard_date{}, daylight_date{};
};

inline std::array<uint8_t, 4> GuestTimeZoneName(const std::string& value) {
  std::array<uint8_t, 4> name{};
  for (size_t i = 0; i < name.size() - 1 && i < value.size(); ++i) {
    name[i] = uint8_t(value[i]);
  }
  return name;
}

// Derive the console's month/week/weekday/hour DST rule from the actual host
// offsets this year. Zones with rules the console cannot represent use the
// current fixed offset. The lookup is injectable for deterministic tests.
template <typename Lookup>
GuestTimeZone GuestTimeZoneFromLookup(Lookup lookup, std::chrono::sys_seconds now) {
  using namespace std::chrono;
  struct Transition { sys_seconds at; LocalTimeInfo before, after; };
  const auto year = year_month_day(floor<days>(now)).year();
  const auto begin = sys_days(year / January / 1);
  const auto end = sys_days((year + years(1)) / January / 1);
  std::vector<Transition> transitions;
  auto before = lookup(sys_seconds(begin));
  for (auto day = begin; day < end; day += days(1)) {
    auto after = lookup(sys_seconds(day + days(1)));
    if (after.offset != before.offset) {
      sys_seconds low = day, high = day + days(1);
      while (high - low > seconds(1)) {
        const auto middle = low + (high - low) / 2;
        if (lookup(middle).offset == before.offset) low = middle;
        else high = middle;
      }
      transitions.push_back({high, before, lookup(high)});
    }
    before = std::move(after);
  }
  const auto info = lookup(now);
  GuestTimeZone zone;
  zone.bias = -int32_t(info.offset.count());
  zone.standard_name = GuestTimeZoneName(info.name);
  if (transitions.size() != 2 || transitions[0].before.offset != transitions[1].after.offset) {
    return zone;
  }
  const auto& daylight = transitions[transitions[0].after.offset > transitions[0].before.offset ? 0 : 1];
  const auto& standard = transitions[&daylight == &transitions[0] ? 1 : 0];
  auto date = [](const Transition& transition) {
    const auto local = transition.at + transition.before.offset;
    const auto day = floor<days>(local);
    const year_month_day ymd(day);
    const bool last = year_month_day(day + days(7)).month() != ymd.month();
    return std::array<uint8_t, 4>{uint8_t(unsigned(ymd.month())),
        uint8_t(last ? 5 : (unsigned(ymd.day()) - 1) / 7 + 1),
        uint8_t(weekday(day).c_encoding()), uint8_t(duration_cast<hours>(local - day).count())};
  };
  if (floor<hours>(daylight.at + daylight.before.offset) != daylight.at + daylight.before.offset ||
      floor<hours>(standard.at + standard.before.offset) != standard.at + standard.before.offset) {
    return zone;
  }
  zone.bias = -int32_t(standard.after.offset.count());
  zone.daylight_bias = int32_t((standard.after.offset - daylight.after.offset).count());
  zone.standard_name = GuestTimeZoneName(standard.after.name);
  zone.daylight_name = GuestTimeZoneName(daylight.after.name);
  zone.standard_date = date(standard);
  zone.daylight_date = date(daylight);
  return zone;
}

}  // namespace rex::kernel::xboxkrnl
