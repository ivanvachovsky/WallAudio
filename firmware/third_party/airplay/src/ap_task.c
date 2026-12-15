/* PSRAM task stacks for the AirPlay core, with clean-up for tasks that end themselves. */
#include <stdlib.h>
#include "ap_task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/semphr.h"

#undef xTaskCreate
#undef xTaskCreatePinnedToCore

#define SLOTS 24
typedef struct { TaskHandle_t h; StackType_t *stack; StaticTask_t *tcb; uint8_t gone; } slot_t;
static slot_t s_slot[SLOTS];
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

/* A task's memory is freed once it has been seen deleted on two calls in a row, so the idle task
   has certainly finished with it. */
static void reap(void)
{
    for (int i = 0; i < SLOTS; i++) {
        slot_t s;
        taskENTER_CRITICAL(&s_mux);
        s = s_slot[i];
        taskEXIT_CRITICAL(&s_mux);
        if (!s.h) continue;
        if (eTaskGetState(s.h) != eDeleted) { s_slot[i].gone = 0; continue; }
        if (!s.gone) { s_slot[i].gone = 1; continue; }
        taskENTER_CRITICAL(&s_mux);
        s_slot[i] = (slot_t){ 0 };
        taskEXIT_CRITICAL(&s_mux);
        heap_caps_free(s.stack);
        heap_caps_free(s.tcb);
    }
}

BaseType_t ap_task_create(TaskFunction_t fn, const char *name, uint32_t depth, void *param,
                          UBaseType_t prio, TaskHandle_t *handle, BaseType_t core)
{
    reap();
    StackType_t *stack = heap_caps_malloc(depth, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    StaticTask_t *tcb = heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    int free_slot = -1;
    taskENTER_CRITICAL(&s_mux);
    for (int i = 0; i < SLOTS; i++) if (!s_slot[i].h && !s_slot[i].stack) { free_slot = i; s_slot[i].stack = (StackType_t *)1; break; }
    taskEXIT_CRITICAL(&s_mux);
    if (!stack || !tcb || free_slot < 0) {
        heap_caps_free(stack); heap_caps_free(tcb);
        if (free_slot >= 0) s_slot[free_slot].stack = NULL;
        ESP_LOGW("ap_task", "%s: no PSRAM slot, using internal memory", name);
        return xTaskCreatePinnedToCore(fn, name, depth, param, prio, handle, core);
    }
    TaskHandle_t h = xTaskCreateStaticPinnedToCore(fn, name, depth, param, prio, stack, tcb, core);
    taskENTER_CRITICAL(&s_mux);
    s_slot[free_slot] = (slot_t){ .h = h, .stack = stack, .tcb = tcb };
    taskEXIT_CRITICAL(&s_mux);
    if (handle) *handle = h;
    return h ? pdPASS : errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY;
}
