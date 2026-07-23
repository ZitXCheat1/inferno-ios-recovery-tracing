/*
 * Inferno runtime tracing implementation.
 *
 * Copyright (c) 2023-2026 Visual Ehrmanntraut (VisualEhrmanntraut).
 * Copyright (c) 2023-2026 Christian Inci (chris-pcguy).
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "qemu/osdep.h"
#include "hw/arm/apple-silicon/inferno-trace.h"
#include "qemu/error-report.h"
#include "qemu/log.h"

InfernoTraceState g_inferno_trace;

int inferno_trace_add_hook(InfernoTraceState *state, uint64_t address,
                            int pid_filter, int max_hits, bool one_shot,
                            const char *label,
                            InfernoHookCallback callback, void *opaque)
{
    InfernoGuestHook *h;

    if (state == NULL || state->hook_count >= INFERNO_TRACE_MAX_HOOKS) {
        return -1;
    }

    h = &state->hooks[state->hook_count];
    h->active = true;
    h->address = address;
    h->pid_filter = pid_filter;
    h->max_hits = max_hits;
    h->hit_count = 0;
    h->one_shot = one_shot;
    h->callback = callback;
    h->callback_opaque = opaque;
    h->label = label;

    info_report("[INFERNO-TRACE] hook added: addr=0x%016" PRIx64
                " pid_filter=%d max_hits=%d label=%s",
                address, pid_filter, max_hits,
                label ? label : "?");

    return state->hook_count++;
}

bool inferno_trace_check_hook(InfernoTraceState *state, uint64_t pc,
                               int pid, InfernoHookCapture *out)
{
    bool hit = false;

    if (state == NULL || out == NULL) {
        return false;
    }

    for (int i = 0; i < state->hook_count; i++) {
        InfernoGuestHook *h = &state->hooks[i];
        if (!h->active || h->address != pc) {
            continue;
        }
        if (h->pid_filter >= 0 && h->pid_filter != pid) {
            continue;
        }
        if (h->max_hits > 0 && h->hit_count >= h->max_hits) {
            continue;
        }

        h->hit_count++;
        hit = true;

        if (h->one_shot) {
            h->active = false;
        }

        if (h->callback != NULL) {
            h->callback(i, out, h->callback_opaque);
        }

        info_report("[INFERNO-TRACE] hook hit: id=%d addr=0x%016" PRIx64
                    " hit=%d/%d pid=%d label=%s",
                    i, pc, h->hit_count, h->max_hits, pid,
                    h->label ? h->label : "?");

        break;
    }

    return hit;
}

int inferno_trace_add_process(InfernoTraceState *state, int pid, int ppid,
                               const char *name, const char *exec_path,
                               uint64_t text_start, uint64_t text_end,
                               uint64_t aslr_slide, uint64_t entry)
{
    InfernoProcessInfo *p;

    if (state == NULL || state->process_count >= INFERNO_TRACE_MAX_PROCESSES) {
        return -1;
    }

    p = &state->processes[state->process_count];
    p->valid = true;
    p->pid = pid;
    p->ppid = ppid;
    if (name) g_strlcpy(p->name, name, sizeof(p->name));
    if (exec_path) g_strlcpy(p->executable_path, exec_path, sizeof(p->executable_path));
    p->text_start = text_start;
    p->text_end = text_end;
    p->aslr_slide = aslr_slide;
    p->entry_point = entry;

    info_report("[INFERNO-TRACE] process added: pid=%d name=%s exec=%s "
                "text=0x%016" PRIx64 "-0x%016" PRIx64 " slide=0x%016" PRIx64
                " entry=0x%016" PRIx64,
                pid, name ? name : "?", exec_path ? exec_path : "?",
                text_start, text_end, aslr_slide, entry);

    return state->process_count++;
}

const InfernoProcessInfo *inferno_trace_find_process(InfernoTraceState *state,
                                                      int pid)
{
    if (state == NULL) {
        return NULL;
    }
    for (int i = 0; i < state->process_count; i++) {
        if (state->processes[i].valid && state->processes[i].pid == pid) {
            return &state->processes[i];
        }
    }
    return NULL;
}

const char *inferno_trace_resolve_address(InfernoTraceState *state, uint64_t pc,
                                           uint64_t *offset_out)
{
    if (state == NULL) {
        if (offset_out) *offset_out = 0;
        return NULL;
    }

    for (int i = 0; i < state->process_count; i++) {
        InfernoProcessInfo *p = &state->processes[i];
        if (!p->valid) continue;
        if (pc >= p->text_start && pc < p->text_end) {
            if (offset_out) *offset_out = pc - p->text_start;
            return p->name;
        }
    }

    if (offset_out) *offset_out = 0;
    return NULL;
}

void inferno_trace_report(const InfernoTraceState *state)
{
    if (state == NULL) {
        return;
    }

    info_report("[INFERNO-TRACE] === trace report ===");
    info_report("[INFERNO-TRACE] hooks: %d active",
                state->hook_count);
    for (int i = 0; i < state->hook_count; i++) {
        const InfernoGuestHook *h = &state->hooks[i];
        if (!h->active) continue;
        info_report("[INFERNO-TRACE]   hook[%d]: addr=0x%016" PRIx64
                    " hits=%d/%d pid=%d label=%s",
                    i, h->address, h->hit_count, h->max_hits,
                    h->pid_filter, h->label ? h->label : "?");
    }

    info_report("[INFERNO-TRACE] processes: %d tracked",
                state->process_count);
    for (int i = 0; i < state->process_count; i++) {
        const InfernoProcessInfo *p = &state->processes[i];
        if (!p->valid) continue;
        info_report("[INFERNO-TRACE]   pid=%d ppid=%d name=%s exec=%s "
                    "text=0x%016" PRIx64 "-0x%016" PRIx64,
                    p->pid, p->ppid, p->name, p->executable_path,
                    p->text_start, p->text_end);
    }
    info_report("[INFERNO-TRACE] === end trace report ===");
}
