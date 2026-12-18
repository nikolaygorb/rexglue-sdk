/**
 * @file        core/system_posix.cpp
 * @brief       POSIX implementations of rex/system.h platform helpers.
 *
 * @copyright   Copyright (c) 2026 Tom Clay
 * @license     BSD 3-Clause License
 */

#include <cstdio>
#include <string>

#include <SDL3/SDL_messagebox.h>

#if defined(__APPLE__)
#include <pthread.h>
#endif

#include <rex/system.h>

namespace rex {

// The line on stderr is always written: it is all a headless run or a terminal sees. The dialog
// follows, as MessageBoxW does on Windows: startup errors (a missing default.xex, a broken
// config, not enough memory) otherwise ended the game with nothing on the screen. SDL shows a
// message box before SDL_Init and blocks until it is closed; without a display it fails, and the
// stderr line stands. On macOS AppKit only shows windows from the main thread, so another thread
// keeps the stderr line alone.
void ShowSimpleMessageBox(SimpleMessageBoxType type, std::string_view message) {
  const char* level = "INFO";
  SDL_MessageBoxFlags flags = SDL_MESSAGEBOX_INFORMATION;
  switch (type) {
    case SimpleMessageBoxType::Help:
      level = "INFO";
      flags = SDL_MESSAGEBOX_INFORMATION;
      break;
    case SimpleMessageBoxType::Warning:
      level = "WARNING";
      flags = SDL_MESSAGEBOX_WARNING;
      break;
    case SimpleMessageBoxType::Error:
      level = "ERROR";
      flags = SDL_MESSAGEBOX_ERROR;
      break;
  }
  std::fprintf(stderr, "[%s] %.*s\n", level, static_cast<int>(message.size()), message.data());
  std::fflush(stderr);

#if defined(__APPLE__)
  if (!pthread_main_np()) {
    return;
  }
#endif
  const std::string text(message);
  SDL_ShowSimpleMessageBox(flags, "ReXGlue", text.c_str(), nullptr);
}

}  // namespace rex
