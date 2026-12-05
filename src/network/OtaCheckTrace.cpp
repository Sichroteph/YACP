#include "OtaCheckTrace.h"

#ifdef YACP_OTA_DIAGNOSTIC
#include <Arduino.h>
#include <HalGPIO.h>
#include <HalStorage.h>
#include <Logging.h>
#include <esp_random.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <cstdio>

namespace {
struct Entry {
  const char* stage;
  unsigned long ms;
  int a;
  int b;
  int c;
};

constexpr char reportPath[] = "/ota-check-report-" CROSSPOINT_VERSION ".txt";
Entry entries[24];
unsigned count;
unsigned long started;
unsigned attemptId;
bool active;
std::atomic<TaskHandle_t> transportTask{nullptr};
bool overflow;

bool writeLine(HalFile& file, const char* line, const int length, const size_t capacity) {
  return length > 0 && static_cast<size_t>(length) < capacity &&
         file.write(reinterpret_cast<const uint8_t*>(line), static_cast<size_t>(length)) == static_cast<size_t>(length);
}
}  // namespace

namespace ota_check_trace {
void begin() {
  active = gpio.deviceIsX3();
  if (!active) return;
  count = 0;
  started = millis();
  attemptId = esp_random();
  transport(false);
  overflow = false;
}

void event(const char* stage, const int a, const int b, const int c) {
  if (!active) return;
  if (count < sizeof(entries) / sizeof(entries[0])) {
    entries[count++] = Entry{stage, millis() - started, a, b, c};
  } else {
    overflow = true;
  }
}

void transport(const bool enabled) {
  transportTask.store(enabled && active ? xTaskGetCurrentTaskHandle() : nullptr, std::memory_order_relaxed);
}

void save() {
  if (!active) return;
  active = false;
  transport(false);
  HalFile file;
  if (!Storage.openFileForWrite("OTADIAG", reportPath, file)) {
    LOG_ERR("OTADIAG", "Cannot open the check report on SD");
    return;
  }
  char line[128];
  bool ok = writeLine(file, line, snprintf(line, sizeof(line), "YACP OTA check v1\nbuild=%s\nattempt=%08x\nstart_ms=%lu\n"
                                                              "elapsed_ms stage a b c\n",
                                         CROSSPOINT_VERSION, attemptId, started),
                      sizeof(line));
  for (unsigned i = 0; i < count && ok; ++i) {
    const auto& row = entries[i];
    ok = writeLine(file, line, snprintf(line, sizeof(line), "%lu %s %d %d %d\n", row.ms, row.stage, row.a, row.b, row.c),
                   sizeof(line));
  }
  if (ok) {
    ok = writeLine(file, line, snprintf(line, sizeof(line), "overflow=%d\nreport_complete=1\n", overflow), sizeof(line));
  }
  const bool closed = file.close();
  if (!ok) LOG_ERR("OTADIAG", "Cannot write the complete check report on SD");
  if (!closed) LOG_ERR("OTADIAG", "Cannot close the check report on SD");
}
}  // namespace ota_check_trace

extern "C" void yacpOtaTlsTrace(const char* stage, int code) {
  const TaskHandle_t task = transportTask.load(std::memory_order_relaxed);
  if (task && task == xTaskGetCurrentTaskHandle()) {
    ota_check_trace::event(stage, code, ESP.getFreeHeap(), ESP.getMaxAllocHeap());
  }
}
#endif
