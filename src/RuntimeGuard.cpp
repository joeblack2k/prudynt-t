#include "RuntimeGuard.hpp"

#include "Logger.hpp"
#include "globals.hpp"

#include <csignal>
#include <cstdlib>
#include <exception>
#include <unistd.h>

namespace {

constexpr const char *kModule = "RuntimeGuard";
constexpr int kFatalSignals[] = {SIGSEGV, SIGABRT, SIGBUS, SIGILL, SIGFPE};

size_t safe_strlen(const char *value) noexcept {
  size_t len = 0;
  if (!value) {
    return 0;
  }
  while (value[len] != '\0') {
    ++len;
  }
  return len;
}

void safe_append(char *buffer, size_t &pos, size_t capacity,
                 const char *value) noexcept {
  if (!buffer || !value || pos >= capacity) {
    return;
  }

  for (size_t i = 0; value[i] != '\0' && pos < capacity; ++i) {
    buffer[pos++] = value[i];
  }
}

void safe_append_unsigned(char *buffer, size_t &pos, size_t capacity,
                          unsigned value) noexcept {
  char digits[16];
  size_t digit_count = 0;

  do {
    digits[digit_count++] = static_cast<char>('0' + (value % 10));
    value /= 10;
  } while (value != 0 && digit_count < sizeof(digits));

  while (digit_count > 0 && pos < capacity) {
    buffer[pos++] = digits[--digit_count];
  }
}

void safe_write_stderr(const char *value) noexcept {
  const size_t len = safe_strlen(value);
  if (len > 0) {
    (void)write(STDERR_FILENO, value, len);
  }
}

void fatal_signal_handler(int signo) noexcept {
  char message[96];
  size_t pos = 0;

  safe_append(message, pos, sizeof(message), "prudynt fatal signal ");
  safe_append_unsigned(message, pos, sizeof(message),
                       static_cast<unsigned>(signo));
  safe_append(message, pos, sizeof(message), ", exiting\n");

  if (pos > 0) {
    (void)write(STDERR_FILENO, message, pos);
  }

  _exit(128 + signo);
}

[[noreturn]] void terminate_handler() noexcept {
  try {
    const auto current = std::current_exception();
    if (current) {
      std::rethrow_exception(current);
    }
    try {
      Logger::log(Logger::CRIT, kModule,
                  LogMsg()
                      << "std::terminate called without active exception");
    } catch (...) {
    }
  } catch (const std::exception &e) {
    try {
      Logger::log(Logger::CRIT, kModule,
                  LogMsg() << "std::terminate called: " << e.what());
    } catch (...) {
    }
  } catch (...) {
    try {
      Logger::log(Logger::CRIT, kModule,
                  LogMsg() << "std::terminate called: unknown exception");
    } catch (...) {
    }
  }

  safe_write_stderr("prudynt std::terminate called, exiting\n");
  std::_Exit(EXIT_FAILURE);
}

} // namespace

namespace RuntimeGuard {

void installProcessGuards() {
  std::signal(SIGPIPE, SIG_IGN);

  const char *disableFatalSignalHandler =
      std::getenv("PRUDYNT_DISABLE_FATAL_SIGNAL_HANDLER");
  const bool installFatalSignalHandler =
      disableFatalSignalHandler == nullptr ||
      disableFatalSignalHandler[0] == '\0' ||
      disableFatalSignalHandler[0] == '0';

  if (installFatalSignalHandler) {
    struct sigaction action {};
    action.sa_handler = fatal_signal_handler;
    sigemptyset(&action.sa_mask);
    action.sa_flags = 0;

    for (const int signo : kFatalSignals) {
      if (sigaction(signo, &action, nullptr) != 0) {
        LOG_WARN("Unable to install fatal signal handler for signal " << signo);
      }
    }
  }

  std::set_terminate(terminate_handler);
  LOG_INFO("Runtime guards active: SIGPIPE ignored, fatal signal handlers "
           << (installFatalSignalHandler ? "installed" : "disabled by env"));
}

void logCaughtException(const char *context) noexcept {
  try {
    throw;
  } catch (const std::exception &e) {
    try {
      Logger::log(Logger::ERROR, kModule,
                  LogMsg() << context << " threw exception: " << e.what());
    } catch (...) {
    }
  } catch (...) {
    try {
      Logger::log(Logger::ERROR, kModule,
                  LogMsg() << context << " threw unknown exception");
    } catch (...) {
    }
  }
}

void requestRestart(unsigned domains, const char *reason) noexcept {
  bool notify = false;

  {
    std::unique_lock<std::mutex> lock(mutex_main);
    if ((domains & RESTART_RTSP) != 0U) {
      global_restart_rtsp = true;
      notify = true;
    }
    if ((domains & RESTART_VIDEO) != 0U) {
      global_restart_video = true;
      notify = true;
    }
    if ((domains & RESTART_AUDIO) != 0U) {
      global_restart_audio = true;
      notify = true;
    }
  }

  try {
    Logger::log(Logger::ERROR, kModule,
                LogMsg() << "Restart requested by " << reason << " rtsp="
                         << static_cast<int>((domains & RESTART_RTSP) != 0U)
                         << " video="
                         << static_cast<int>((domains & RESTART_VIDEO) != 0U)
                         << " audio="
                         << static_cast<int>((domains & RESTART_AUDIO) != 0U));
  } catch (...) {
  }

  if (notify) {
    global_cv_worker_restart.notify_one();
  }
}

} // namespace RuntimeGuard
