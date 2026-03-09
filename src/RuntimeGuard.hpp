#ifndef RUNTIME_GUARD_HPP
#define RUNTIME_GUARD_HPP

namespace RuntimeGuard {

enum RestartDomain {
  RESTART_NONE = 0,
  RESTART_RTSP = 1 << 0,
  RESTART_VIDEO = 1 << 1,
  RESTART_AUDIO = 1 << 2,
};

void installProcessGuards();
void logCaughtException(const char *context) noexcept;
void requestRestart(unsigned domains, const char *reason) noexcept;

} // namespace RuntimeGuard

#endif // RUNTIME_GUARD_HPP
