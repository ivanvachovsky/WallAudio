/*
 * Writes what a crash looked like (reason, where, and the call chain) into the box's log memory,
 * which survives the restart, so it can be read later from /api/log?prev=1 over Wi-Fi.
 * Wraps ESP-IDF's panic handler (linked with --wrap=esp_panic_handler).
 */
#include <stdint.h>
#include "esp_private/panic_internal.h"
#include "esp_debug_helpers.h"
#include "esp_cpu_utils.h"
#include "freertos/xtensa_context.h"
#include "zcore.h"
#include "esp32s3/rom/cache.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

void __real_esp_panic_handler(panic_info_t *info);

static void hex(char *o, uint32_t v)
{
    static const char d[] = "0123456789abcdef";
    o[0] = '0'; o[1] = 'x';
    for (int i = 0; i < 8; i++) o[2 + i] = d[(v >> (28 - 4 * i)) & 15];
    o[10] = ' '; o[11] = 0;
}

void __wrap_esp_panic_handler(panic_info_t *info)
{
    char h[12];
    zc_log_raw("\n*** CRASH: ");
    Cache_WriteBack_All();
    if (info && info->reason) zc_log_raw(info->reason);
    zc_log_raw(" (task ");
    const char *tn = pcTaskGetName(NULL);
    zc_log_raw(tn ? tn : "?");
    zc_log_raw(")\n");
    const XtExcFrame *f = info ? (const XtExcFrame *)info->frame : NULL;
    if (f) {
        zc_log_raw("PC "); hex(h, f->pc); zc_log_raw(h);
        zc_log_raw("EXCVADDR "); hex(h, f->excvaddr); zc_log_raw(h);
        zc_log_raw("\nBacktrace: ");
        esp_backtrace_frame_t fr = { .pc = f->pc, .sp = f->a1, .next_pc = f->a0, .exc_frame = (void *)f };
        hex(h, esp_cpu_process_stack_pc(fr.pc)); zc_log_raw(h);
        for (int i = 0; i < 24 && fr.next_pc; i++) {
            if (!esp_backtrace_get_next_frame(&fr)) break;
            hex(h, esp_cpu_process_stack_pc(fr.pc)); zc_log_raw(h);
        }
        zc_log_raw("\n");
    }
    Cache_WriteBack_All();          /* PSRAM sits behind a write-back cache: push the report out before the reset */
    __real_esp_panic_handler(info);
}
