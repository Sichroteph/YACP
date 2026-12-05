#include <cassert>
#include <cmath>
#include <cstdio>

#include "activities/boot_sleep/DashboardBookStats.h"
int main() {
  ReadingStatsDateTime today{{2026, 12, 5}, 12, 0, 0};
  BookReadingStats s;
  s.startDate = {2026, 12, 1};
  s.totalReadingSeconds = 3600;
  s.totalPagesTurned = 120;
  s.estimatedTimeLeftSeconds = 1800;
  auto m = dashboard::bookMetrics(s, 50, &today);
  assert(m.hasDaySpan && m.elapsedDays == 4 && m.dailySeconds == 900 && m.pagesPerMinute == 2.0f);
  assert(m.finishDate.year == 2026 && m.finishDate.month == 12 && m.finishDate.day == 7);
  s.isCompleted = true;
  s.finishedDate = {2026, 12, 3};
  m = dashboard::bookMetrics(s, 50, nullptr);
  assert(m.elapsedDays == 2 && m.dailySeconds == 1800 && m.finishDate.day == 3);
  s.isCompleted = false;
  s.estimatedTimeLeftSeconds = 0;
  m = dashboard::bookMetrics(s, 50, &today);
  assert(m.remainingSeconds == 3600 && m.finishDate.day == 9);
  m = dashboard::bookMetrics(s, 50, nullptr);
  assert(!m.hasDaySpan && !m.finishDate.isValid());
  s.totalReadingSeconds = 60;
  m = dashboard::bookMetrics(s, 50, &today);
  assert(m.pagesPerMinute == 0 && m.remainingSeconds == 0 && !m.finishDate.isValid());
  s.totalReadingSeconds = 61;
  m = dashboard::bookMetrics(s, 50, &today);
  assert(m.pagesPerMinute > 0 && m.remainingSeconds == 0);
  s.totalReadingSeconds = 119;
  m = dashboard::bookMetrics(s, 50, &today);
  assert(m.remainingSeconds == 0);
  s.totalReadingSeconds = 120;
  m = dashboard::bookMetrics(s, 50, &today);
  assert(m.remainingSeconds == 120);
  for (int progress : {-1, 0, 100}) {
    m = dashboard::bookMetrics(s, progress, &today);
    assert(m.remainingSeconds == 0);
  }
  s.totalReadingSeconds = 3600;
  s.estimatedTimeLeftSeconds = 1800;
  s.startDate = today.date;
  m = dashboard::bookMetrics(s, 50, &today);
  assert(m.elapsedDays == 0 && m.dailySeconds == 3600 && m.finishDate.day == 6);
  s.startDate = {};
  m = dashboard::bookMetrics(s, 50, &today);
  assert(!m.hasDaySpan && m.finishDate.day == 5);
  s.isCompleted = true;
  s.finishedDate = {};
  m = dashboard::bookMetrics(s, 50, &today);
  assert(!m.finishDate.isValid());
  s = {};
  m = dashboard::bookMetrics(s, 0, &today);
  assert(!m.hasDaySpan && !m.finishDate.isValid() && m.pagesPerMinute == 0);
  printf("PASS: historical averages, pace thresholds, dates, RTC absence, fallback and missing data\n");
}
