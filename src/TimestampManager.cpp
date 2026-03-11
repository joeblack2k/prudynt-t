#include "TimestampManager.hpp"
#include "IMPSystem.hpp"
#include "Logger.hpp"
#include <chrono>
#include <cstdlib>
#include <imp_system.h>
#include <map>
#include <time.h>

#define MODULE "TIMESTAMP_MANAGER"

TimestampManager &TimestampManager::getInstance() {
  static TimestampManager instance;
  return instance;
}

int64_t TimestampManager::unwrapImpTimestampUsLocked(uint64_t timestampUs) {
  // On this T31 camera the IMP timestamp can behave like a 32-bit
  // microsecond counter sign-extended into int64_t. Reconstruct a monotonic
  // 64-bit timeline before anchoring it to wallclock.
  const uint64_t rawLow32 = timestampUs & 0xFFFFFFFFULL;

  if (!haveLastImpTimestamp) {
    haveLastImpTimestamp = true;
    lastImpTimestampUs = rawLow32;
    return static_cast<int64_t>(lastImpTimestampUs);
  }

  uint64_t candidate = (lastImpTimestampUs & ~0xFFFFFFFFULL) | rawLow32;
  constexpr uint64_t kWrapWindowUs = 0x80000000ULL;
  constexpr uint64_t kFullWrapUs = 0x100000000ULL;

  if (candidate + kWrapWindowUs < lastImpTimestampUs) {
    candidate += kFullWrapUs;
  } else if (candidate > lastImpTimestampUs + kWrapWindowUs &&
             candidate >= kFullWrapUs) {
    candidate -= kFullWrapUs;
  }

  lastImpTimestampUs = candidate;
  return static_cast<int64_t>(candidate);
}

int TimestampManager::initialize() {
  std::lock_guard<std::mutex> lock(mutex);

  if (initialized) {
    LOG_WARN("TimestampManager already initialized");
    return 0;
  }

  struct timeval wallclockNow;
  gettimeofday(&wallclockNow, nullptr);
  const int64_t wallclockNowUs =
      static_cast<int64_t>(wallclockNow.tv_sec) * 1000000LL +
      wallclockNow.tv_usec;
  const int64_t impTimestampUs =
      unwrapImpTimestampUsLocked(
          static_cast<uint64_t>(IMP_System_GetTimeStamp()));

  // Anchor IMP's monotonic hardware timestamps onto wallclock once at startup.
  // This keeps A/V timestamps monotonic while making them compatible with RTCP
  // sender reports and downstream software that assumes wallclock presentation
  // times.
  wallclockOffsetUs = wallclockNowUs - impTimestampUs;
  initialized = true;

  LOG_INFO("TimestampManager initialized - wallclockOffsetUs="
           << wallclockOffsetUs << ", impTimestampUs=" << impTimestampUs
           << ", wallclockNowUs=" << wallclockNowUs);
  return 0;
}

bool TimestampManager::isWallclockTimestampUs(uint64_t timestampUs) const {
  // T31 IMP timestamps may arrive sign-extended from a 32-bit microsecond
  // counter. Those values look huge as uint64_t, but they are still raw IMP
  // time and must be unwrapped instead of being treated as wallclock.
  if ((timestampUs & 0xFFFFFFFF00000000ULL) == 0xFFFFFFFF00000000ULL) {
    return false;
  }
  return timestampUs >= 100000000000000ULL;
}

uint64_t TimestampManager::normalizeTimestampUs(uint64_t timestampUs) {
  std::lock_guard<std::mutex> lock(mutex);

  if (!initialized) {
    LOG_ERROR("TimestampManager not initialized!");
    return 0;
  }

  if (isWallclockTimestampUs(timestampUs)) {
    return timestampUs;
  }

  const int64_t unwrappedImpTimestampUs = unwrapImpTimestampUsLocked(timestampUs);
  return static_cast<uint64_t>(unwrappedImpTimestampUs + wallclockOffsetUs);
}

uint64_t TimestampManager::getTimestampNs() {
  std::lock_guard<std::mutex> lock(mutex);

  if (!initialized) {
    LOG_ERROR("TimestampManager not initialized!");
    return 0;
  }

  const int64_t unwrappedImpTimestampUs = unwrapImpTimestampUsLocked(
      static_cast<uint64_t>(IMP_System_GetTimeStamp()));
  return static_cast<uint64_t>(unwrappedImpTimestampUs + wallclockOffsetUs) *
         1000ULL;
}

uint64_t TimestampManager::getTimestampUs() {
  std::lock_guard<std::mutex> lock(mutex);

  if (!initialized) {
    LOG_ERROR("TimestampManager not initialized!");
    return 0;
  }

  const int64_t unwrappedImpTimestampUs = unwrapImpTimestampUsLocked(
      static_cast<uint64_t>(IMP_System_GetTimeStamp()));
  return static_cast<uint64_t>(unwrappedImpTimestampUs + wallclockOffsetUs);
}

void TimestampManager::timestampToTimeval(uint64_t timestampUs,
                                          struct timeval *tv) {
  if (!tv) {
    LOG_ERROR("TimestampManager::timestampToTimeval: null timeval pointer");
    return;
  }

  const uint64_t normalizedTimestampUs = normalizeTimestampUs(timestampUs);
  tv->tv_sec = normalizedTimestampUs / 1000000ULL;
  tv->tv_usec = normalizedTimestampUs % 1000000ULL;
}

void TimestampManager::getTimestamp(struct timeval *tv) {
  if (!tv) {
    LOG_ERROR("TimestampManager::getTimestamp: null timeval pointer");
    return;
  }

  if (!initialized) {
    LOG_ERROR("TimestampManager not initialized!");
    tv->tv_sec = 0;
    tv->tv_usec = 0;
    return;
  }

  const int64_t impTimestamp = IMP_System_GetTimeStamp();
  const uint64_t normalizedTimestampUs = getTimestampUs();
  tv->tv_sec = normalizedTimestampUs / 1000000ULL;
  tv->tv_usec = normalizedTimestampUs % 1000000ULL;

  // TIMESTAMP DEBUG: Log TimestampManager output (improved rate limiting for
  // sync debugging)
  static int log_count = 0;
  static auto last_log_time = std::chrono::steady_clock::now();
  auto now = std::chrono::steady_clock::now();
  auto time_since_last = std::chrono::duration_cast<std::chrono::milliseconds>(
      now - last_log_time);

  // Log first 20 calls, then every 1 second, or if there's a significant
  // timestamp jump
  static int64_t last_timestamp = 0;
  int64_t timestamp_diff = std::abs(impTimestamp - last_timestamp);
  bool significant_jump =
      (last_timestamp > 0 && timestamp_diff > 100000); // >100ms jump

  if (log_count < 20 || time_since_last.count() >= 1000 || significant_jump) {
    LOG_DEBUG("TIMESTAMP_MANAGER_SOURCE: impTimestamp="
              << impTimestamp << " normalizedTimestampUs="
              << normalizedTimestampUs << " tv_sec=" << tv->tv_sec
              << " tv_usec=" << tv->tv_usec
              << " diff_from_last=" << (impTimestamp - last_timestamp));
    last_log_time = now;
    log_count++;
  }
  last_timestamp = impTimestamp;
}
