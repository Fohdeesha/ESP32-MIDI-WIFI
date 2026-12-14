#include "log_queue.h"

#include <Arduino.h>
#include <atomic>
#include <cstdarg>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

namespace {
constexpr int LINES = 16;
constexpr size_t LINE_LEN = 96;

QueueHandle_t s_queue = nullptr;
std::atomic<uint32_t> s_drops{0};
}  // namespace

void LogQueue::begin() {
    if (!s_queue) s_queue = xQueueCreate(LINES, LINE_LEN);
}

void LogQueue::printf(const char* fmt, ...) {
    char line[LINE_LEN];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (!s_queue || xQueueSend(s_queue, line, 0) != pdTRUE) {
        s_drops.fetch_add(1, std::memory_order_relaxed);
    }
}

void LogQueue::drain() {
    if (!s_queue) return;
    char line[LINE_LEN];
    // Cap per pass so a steady log flood from higher-priority tasks cannot
    // monopolize loop() and starve the web server or loop watchdog.
    for (int n = 0; n < LINES && xQueueReceive(s_queue, line, 0) == pdTRUE; n++) {
        Serial.println(line);
    }
}

uint32_t LogQueue::drops() {
    return s_drops.load(std::memory_order_relaxed);
}
