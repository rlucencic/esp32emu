/*
 * The console's h, in a measurement build only: which callers hold the
 * internal DMA-capable RAM at its lowest (TODO 1: the web transfers took it
 * to 12 bytes on the MaTouch). The build needs CONFIG_HEAP_TRACING_STANDALONE,
 * CONFIG_HEAP_TRACE_HASH_MAP with CONFIG_HEAP_TRACE_HASH_MAP_IN_EXT_RAM (a
 * free otherwise walks every record) and CONFIG_HEAP_TRACING_STACK_DEPTH;
 * on the Tab5 (RISC-V) the depth needs CONFIG_ESP_SYSTEM_USE_FRAME_POINTER.
 *
 *   h 1   trace from now: every allocation recorded, a free drops its
 *         record (HEAP_TRACE_LEAKS); a task looks at the internal DMA
 *         heap's free size every tick and at each new low keeps a copy of
 *         the internal allocations outstanding then
 *   h 2   print what is outstanding now (tracing goes on)
 *   h 0   stop; print the copy from the lowest point
 *
 * Printed grouped by call stack, most bytes first: "HEAPGRP bytes count
 * size addresses...", the addresses for addr2line. Only what was allocated
 * since h 1 shows. The records are in PSRAM: allocations from interrupts
 * while the cache is off would fault (none were seen).
 */
#include "sdkconfig.h"

#if CONFIG_HEAP_TRACING_STANDALONE

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_heap_trace.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "emu/console.h"
#include "emu_internal.h"

#define RECORDS 2500
#define KEPT    800
#define DEPTH   CONFIG_HEAP_TRACING_STACK_DEPTH

typedef struct {
    void *address;
    size_t size;
    void *by[DEPTH];
} kept_t;

typedef struct {
    kept_t *k;
    int n;
    size_t free_then;           /* the internal DMA heap's free size at the copy */
    size_t records;             /* the tracer's records then */
    int64_t when;               /* µs since boot */
} copy_t;

static heap_trace_record_t *s_records;
static copy_t s_low, s_now;
static volatile bool s_watching;
static TaskHandle_t s_task;

static size_t dma_free(void)
{
    return heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
}

/* The tracer stopped while its list is walked: a free would change it */
static void take(copy_t *c)
{
    heap_trace_stop();
    c->free_then = dma_free();
    c->records = heap_trace_get_count();
    c->when = esp_timer_get_time();
    int n = 0;
    heap_trace_record_t r;
    for (size_t i = 0; i < c->records && n < KEPT; i++) {
        if (heap_trace_get(i, &r) != ESP_OK) {
            break;
        }
        if (r.address != NULL && !r.freed && esp_ptr_internal(r.address) && esp_ptr_dma_capable(r.address)) {
            c->k[n].address = r.address;
            c->k[n].size = r.size;
            memcpy(c->k[n].by, r.alloced_by, sizeof(c->k[n].by));
            n++;
        }
    }
    c->n = n;
    heap_trace_resume();
}

static void watch_task(void *arg)
{
    size_t low = SIZE_MAX;
    for (;;) {
        if (!s_watching) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            low = SIZE_MAX;
            continue;
        }
        size_t f = dma_free();
        if (low == SIZE_MAX || f + 128 <= low) {
            take(&s_low);
            low = s_low.free_then;
        }
        vTaskDelay(1);
    }
}

static int by_stack(const void *a, const void *b)
{
    return memcmp(((const kept_t *)a)->by, ((const kept_t *)b)->by, sizeof(((kept_t *)0)->by));
}

typedef struct {
    int first, count;
    size_t bytes;
} group_t;

static int by_bytes(const void *a, const void *b)
{
    size_t x = ((const group_t *)a)->bytes, y = ((const group_t *)b)->bytes;
    return x < y ? 1 : x > y ? -1 : 0;
}

static void print_copy(const char *what, copy_t *c)
{
    qsort(c->k, c->n, sizeof(kept_t), by_stack);
    group_t *g = heap_caps_malloc(sizeof(group_t) * (c->n + 1), MALLOC_CAP_SPIRAM);
    int groups = 0;
    size_t total = 0;
    for (int i = 0; i < c->n; i++) {
        total += c->k[i].size;
        if (g == NULL) {
            continue;
        }
        if (groups == 0 || by_stack(&c->k[i], &c->k[g[groups - 1].first]) != 0) {
            g[groups++] = (group_t){ i, 0, 0 };
        }
        g[groups - 1].count++;
        g[groups - 1].bytes += c->k[i].size;
    }
    heap_trace_summary_t sum;
    heap_trace_summary(&sum);
    emu_console_printf("HEAPCOPY %s at %.1f s: DMA free %u (lowest since boot %u), %d internal allocations, "
                       "%u bytes; %u records, %s\n", what, c->when / 1e6, (unsigned)c->free_then,
                       (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA),
                       c->n, (unsigned)total, (unsigned)c->records,
                       sum.has_overflowed ? "overflowed: incomplete" : "complete");
    if (g == NULL) {
        return;
    }
    qsort(g, groups, sizeof(group_t), by_bytes);
    for (int i = 0; i < groups; i++) {
        const kept_t *k = &c->k[g[i].first];
        char line[16 * DEPTH + 64];
        int at = snprintf(line, sizeof(line), "HEAPGRP %u %d %u", (unsigned)g[i].bytes, g[i].count,
                          (unsigned)k->size);
        for (int d = 0; d < DEPTH && k->by[d] != NULL; d++) {
            at += snprintf(line + at, sizeof(line) - at, " %p", k->by[d]);
        }
        emu_console_printf("%s\n", line);
    }
    emu_console_printf("HEAPEND\n");
    heap_caps_free(g);
}

void heap_watch_command(const char *arg)
{
    int what = atoi(arg);
    if (s_records == NULL) {
        s_records = heap_caps_calloc(RECORDS, sizeof(heap_trace_record_t), MALLOC_CAP_SPIRAM);
        s_low.k = heap_caps_calloc(KEPT, sizeof(kept_t), MALLOC_CAP_SPIRAM);
        s_now.k = heap_caps_calloc(KEPT, sizeof(kept_t), MALLOC_CAP_SPIRAM);
        if (s_records == NULL || s_low.k == NULL || s_now.k == NULL ||
            heap_trace_init_standalone(s_records, RECORDS) != ESP_OK ||
            xTaskCreatePinnedToCoreWithCaps(watch_task, "heapwatch", 3072, NULL, 6, &s_task, 0,
                                            MALLOC_CAP_SPIRAM) != pdPASS) {
            emu_console_printf("HEAPERR no room for the records\n");
            return;
        }
    }
    if (what == 1) {
        s_watching = false;
        heap_trace_stop();
        s_low.n = 0;
        heap_trace_start(HEAP_TRACE_LEAKS);
        s_watching = true;
        xTaskNotifyGive(s_task);
        emu_console_printf("HEAPOK tracing, DMA free %u\n", (unsigned)dma_free());
    } else if (what == 2) {
        take(&s_now);
        print_copy("now", &s_now);
    } else {
        s_watching = false;
        vTaskDelay(pdMS_TO_TICKS(20));
        heap_trace_stop();
        print_copy("lowest", &s_low);
    }
}

#endif
