/*
 * Inferno runtime tracing: bounded guest execution hooks and process tracking.
 *
 * Copyright (c) 2023-2026 Visual Ehrmanntraut (VisualEhrmanntraut).
 * Copyright (c) 2023-2026 Christian Inci (chris-pcguy).
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#ifndef HW_ARM_APPLE_SILICON_INFERNO_TRACE_H
#define HW_ARM_APPLE_SILICON_INFERNO_TRACE_H

#include "qemu/osdep.h"
#include "hw/misc/apple-silicon/smc.h"

#define INFERNO_TRACE_MAX_HOOKS 128
#define INFERNO_TRACE_MAX_PROCESSES 64
#define INFERNO_TRACE_MAX_SYMBOLS 128

typedef struct InfernoHookCapture {
    uint64_t x[31];
    uint64_t pc;
    uint64_t sp;
    uint64_t fp;
    uint64_t lr;
    uint64_t pstate;
    int cpu;
    int pid;
    int64_t timestamp_ns;
} InfernoHookCapture;

typedef void (*InfernoHookCallback)(int hook_id, const InfernoHookCapture *cap,
                                     void *opaque);

typedef struct InfernoGuestHook {
    bool active;
    uint64_t address;
    int pid_filter;         // -1 = any PID
    int max_hits;
    int hit_count;
    bool one_shot;
    InfernoHookCallback callback;
    void *callback_opaque;
    const char *label;
} InfernoGuestHook;

typedef struct InfernoProcessInfo {
    bool valid;
    int pid;
    int ppid;
    char name[64];
    char executable_path[256];
    uint64_t text_start;
    uint64_t text_end;
    uint64_t aslr_slide;
    uint64_t entry_point;
} InfernoProcessInfo;

typedef struct InfernoTraceState {
    InfernoGuestHook hooks[INFERNO_TRACE_MAX_HOOKS];
    int hook_count;
    InfernoProcessInfo processes[INFERNO_TRACE_MAX_PROCESSES];
    int process_count;
} InfernoTraceState;

int inferno_trace_add_hook(InfernoTraceState *state, uint64_t address,
                            int pid_filter, int max_hits, bool one_shot,
                            const char *label,
                            InfernoHookCallback callback, void *opaque);

bool inferno_trace_check_hook(InfernoTraceState *state, uint64_t pc,
                               int pid, InfernoHookCapture *out);

int inferno_trace_add_process(InfernoTraceState *state, int pid, int ppid,
                               const char *name, const char *exec_path,
                               uint64_t text_start, uint64_t text_end,
                               uint64_t aslr_slide, uint64_t entry);

const InfernoProcessInfo *inferno_trace_find_process(InfernoTraceState *state,
                                                      int pid);

const char *inferno_trace_resolve_address(InfernoTraceState *state, uint64_t pc,
                                           uint64_t *offset_out);

void inferno_trace_report(const InfernoTraceState *state);

extern InfernoTraceState g_inferno_trace;

#endif /* HW_ARM_APPLE_SILICON_INFERNO_TRACE_H */
