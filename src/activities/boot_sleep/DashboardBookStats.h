#pragma once

#include <algorithm>
#include <cstdint>

#include "activities/reader/BookReadingStats.h"

namespace dashboard {
// Cold sleep-screen calculation only. No SD access or persistent changes.
struct BookMetrics {
  bool hasDaySpan = false;
  uint16_t elapsedDays = 0;
  uint32_t dailySeconds = 0;
  uint32_t remainingSeconds = 0;
  float pagesPerMinute = 0;
  ReadingStatsDate finishDate;
};

inline BookMetrics bookMetrics(const BookReadingStats& stats, const int progress, const ReadingStatsDateTime* today) {
  BookMetrics result;
  const bool hasToday = today && today->isValid();
  const auto end = stats.isCompleted && stats.finishedDate.isValid() ? stats.finishedDate
                                                                     : (hasToday ? today->date : ReadingStatsDate{});
  result.hasDaySpan = stats.startDate.isValid() && end.isValid();
  if (result.hasDaySpan) {
    result.elapsedDays = readingSpanDaysElapsed(stats.startDate, end);
    result.dailySeconds = stats.totalReadingSeconds / std::max<uint16_t>(1, result.elapsedDays);
  }
  if (stats.totalReadingSeconds > 60) {
    result.pagesPerMinute = static_cast<float>(stats.totalPagesTurned) * 60.0f / stats.totalReadingSeconds;
  }
  result.remainingSeconds = stats.estimatedTimeLeftSeconds;
  if (result.remainingSeconds == 0 && progress > 0 && progress < 100 && stats.totalReadingSeconds >= 120) {
    const float fraction = progress / 100.0f;
    const float seconds = stats.totalReadingSeconds * (1.0f - fraction) / fraction;
    result.remainingSeconds = static_cast<uint32_t>(std::min<double>(seconds + 0.5f, UINT32_MAX));
  }
  if (stats.isCompleted) {
    result.finishDate = stats.finishedDate;
  } else if (hasToday && result.remainingSeconds > 0) {
    auto finish = *today;
    uint32_t seconds = result.remainingSeconds;
    if (stats.startDate.isValid() && stats.totalReadingSeconds > 0) {
      const uint16_t days = std::max<uint16_t>(1, readingSpanDaysElapsed(stats.startDate, today->date));
      const uint64_t calendarSeconds =
          (uint64_t(seconds) * days * 86400ULL + stats.totalReadingSeconds / 2ULL) / stats.totalReadingSeconds;
      if (calendarSeconds > 0) seconds = static_cast<uint32_t>(std::min<uint64_t>(calendarSeconds, UINT32_MAX));
    }
    addSecondsToReadingStatsDateTime(finish, seconds);
    result.finishDate = finish.date;
  }
  return result;
}
}  // namespace dashboard
