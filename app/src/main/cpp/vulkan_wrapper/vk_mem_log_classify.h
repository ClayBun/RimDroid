/*
 * vk_mem_log_classify.h — severity classification for VK_MEM (MLOG) lines.
 *
 * The unified diagnostics sink keeps E lines in normal mode and drops D lines
 * unless verbose logging is on, so this classification decides what floods
 * rimdroid_diag.log. The descriptor-pool summary
 *   "descriptor pool #N destroyed: peak P sets of M, F failed allocations"
 * is emitted for every pool, almost always with F == 0; a plain
 * strstr(line, "failed") therefore classified thousands of healthy pool
 * summaries as errors (3,044 of 3,091 lines in a real 8-minute session,
 * verbose off). Only a non-zero failed-allocation count is an error there.
 *
 * Header-only and dependency-free so the host test (diag_log_test.c) can
 * cover it without linking the Vulkan wrapper.
 */
#ifndef RIMDROID_VK_MEM_LOG_CLASSIFY_H
#define RIMDROID_VK_MEM_LOG_CLASSIFY_H

#include <string.h>

/* True when the line reports "<n> failed allocations" with n > 0. */
static int rd_vk_mem_failed_allocations(const char* line) {
    const char* p = line;
    while ((p = strstr(p, " failed allocations")) != NULL) {
        /* Walk back over the number immediately before " failed". */
        const char* d = p;
        long value = 0;
        long place = 1;
        int digits = 0;
        while (d > line && d[-1] >= '0' && d[-1] <= '9') {
            value += (long)(d[-1] - '0') * place;
            place *= 10;
            digits++;
            d--;
        }
        if (digits > 0 && value > 0) return 1;
        if (digits == 0) return 1;   /* unparseable count: keep the line */
        p += 8;                      /* this one was "0 failed allocations" */
    }
    return 0;
}

/* 'E' for real failures (kept in normal mode), 'D' for detail (verbose only). */
static char rd_vk_mem_log_level(const char* line) {
    if (!line) return 'D';
    if (strstr(line, "OUT OF SETS") != NULL) return 'E';
    if (strstr(line, "NOT valid") != NULL) return 'E';
    if (strstr(line, "FAILED") != NULL) return 'E';
    if (strstr(line, "result -") != NULL) return 'E';   /* negative VkResult */
    if (rd_vk_mem_failed_allocations(line)) return 'E';
    /* Other failure wording, e.g. "vkAllocateMemory 64 MB (type 1) failed: -2".
     * The pool summary above is the only MLOG line with "failed" in a healthy
     * state, and it is handled by the count check before this point. */
    for (const char* f = line; (f = strstr(f, "failed")) != NULL; f += 6) {
        if (strncmp(f, "failed allocations", 18) != 0) return 'E';
    }
    return 'D';
}

#endif /* RIMDROID_VK_MEM_LOG_CLASSIFY_H */
