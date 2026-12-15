/*
 * Zumungo: every task of the AirPlay core gets its stack in PSRAM, so the chip's small internal
 * memory stays free for Wi-Fi. Force-included into every file of this component (see CMakeLists).
 * None of these tasks writes flash (the core's own volume save is switched off; the box saves volume
 * itself), which is the one thing a PSRAM stack must not do.
 */
#pragma once
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"

/* the core's own buffers prefer PSRAM too (falls back to internal memory if PSRAM is full) */
#define malloc(n)      heap_caps_malloc_prefer((n), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT)
#define calloc(n, s)   heap_caps_calloc_prefer((n), (s), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT)
#define realloc(p, n)  heap_caps_realloc_prefer((p), (n), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT)

BaseType_t ap_task_create(TaskFunction_t fn, const char *name, uint32_t depth, void *param,
                          UBaseType_t prio, TaskHandle_t *handle, BaseType_t core);

#define xTaskCreate(fn, name, depth, param, prio, handle) \
    ap_task_create((fn), (name), (depth), (param), (prio), (handle), tskNO_AFFINITY)
#define xTaskCreatePinnedToCore(fn, name, depth, param, prio, handle, core) \
    ap_task_create((fn), (name), (depth), (param), (prio), (handle), (core))
