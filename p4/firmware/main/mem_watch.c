// Internal RAM watch (2026-12-11, REALTIME.md rule 7: the lowest free internal RAM stays at 48 KB or more).
// The console's REPORT shows only the lowest value, not when it came or who took it. This task (core 1, low priority,
// its stack in PSRAM) looks every 20 ms and writes a "memory low" line when the lowest free internal RAM has dropped
// by 1 KB or more since its last line - with what is free at that moment, so a short peak (free back up) is told
// apart from memory that stays taken. Builds with CONFIG_FREERTOS_USE_TRACE_FACILITY add every task's stack reserve
// and where its stack lies; builds with CONFIG_HEAP_TASK_TRACKING add what each task holds in each memory (only for
// measuring: it costs memory on every block).
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#if CONFIG_HEAP_TASK_TRACKING
#include "esp_heap_task_info.h"
#endif

#include "mem_watch.h"

static const char *TAG = "mem";

static void line(const char *why)
{
    ESP_LOGW(TAG, "%s: internal %u free (lowest %u, largest %u, DMA largest %u), PSRAM %u KB free (lowest %u KB)", why,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
             (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM) / 1024));
}

static void details(void)
{
#if CONFIG_FREERTOS_USE_TRACE_FACILITY
    UBaseType_t n = uxTaskGetNumberOfTasks() + 4;
    TaskStatus_t *st = heap_caps_malloc(sizeof(TaskStatus_t) * n, MALLOC_CAP_SPIRAM);
    if (st) {
        n = uxTaskGetSystemState(st, n, NULL);
        char text[160];
        int k = 0;
        for (UBaseType_t i = 0; i < n; i++) {   // name, stack reserve in bytes, I = internal / P = PSRAM stack
            int w = snprintf(text + k, sizeof(text) - (size_t)k, " %s %u%c", st[i].pcTaskName,
                             (unsigned)st[i].usStackHighWaterMark, esp_ptr_internal(st[i].pxStackBase) ? 'I' : 'P');
            if (w < 0 || k + w >= (int)sizeof(text)) {
                ESP_LOGI(TAG, "stacks (reserve bytes):%s", text);
                k = 0;
                i--;
                continue;
            }
            k += w;
        }
        if (k) ESP_LOGI(TAG, "stacks (reserve bytes):%s", text);
        free(st);
    }
#endif
#if CONFIG_HEAP_TASK_TRACKING
    heap_caps_print_all_task_stat_overview(stdout);
#endif
}

static void watch_task(void *arg)
{
    size_t logged = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    line("memory at the watch's start");
    int64_t start = esp_timer_get_time(), last = 0;
    bool told_30 = false, told_120 = false;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(20));
        int64_t now = esp_timer_get_time();
        size_t low = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
        if (low + 1024 <= logged && now - last > 2000000) {
            logged = low;
            last = now;
            line("memory low");
            details();
        } else if (!told_30 && now - start > 30000000) {
            told_30 = true;
            line("memory 30 s after the watch's start");
            details();
        } else if (!told_120 && now - start > 120000000) {
            told_120 = true;
            line("memory 2 min after the watch's start");
            details();
        }
    }
}

void mem_watch_start(void)
{
    // (stack in PSRAM: this task never writes or reads the flash, so it never runs with the caches off)
    if (xTaskCreatePinnedToCoreWithCaps(watch_task, "mem_watch", 4096, NULL, 1, NULL, 1, MALLOC_CAP_SPIRAM) != pdPASS)
        ESP_LOGE(TAG, "no memory watch");
}

void mem_watch_report(void)
{
    line("memory");
    details();
}
