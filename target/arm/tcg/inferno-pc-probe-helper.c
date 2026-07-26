/*
 * Runtime side of the bounded translation-time PC probe (see
 * include/hw/arm/apple-silicon/inferno-pc-probe.h).
 *
 * This helper is only ever invoked from translated code that
 * aarch64_tr_translate_insn() emitted for an exact, pre-registered target
 * PC -- it is never emitted, and therefore never runs, for any other
 * instruction. env is read-only here and is never written, so guest
 * register state and control flow are unaffected.
 *
 * This helper performs NO formatted printing. It stores bounded raw
 * records; all rendering happens in the shutdown report. That keeps the
 * hot path to: a bounds check, a counter increment, one register-snapshot
 * memcpy, and (only for the few targets that ask for it) one bounded
 * frame walk plus one 8-byte guest-memory read.
 */
#include "qemu/osdep.h"
#include "cpu.h"
#include "hw/arm/apple-silicon/inferno-pc-probe.h"
#include "hw/misc/apple-silicon/smc.h"

#define HELPER_H "tcg/helper.h"
#include "exec/helper-proto.h.inc"

void helper_inferno_pc_probe_hit(CPUARMState *env, uint32_t idx)
{
    InfernoPcProbeTarget *t;
    InfernoPcProbeRecord *rec;
    CPUState *cs;
    uint32_t slot;

    cs = env_cpu(env);
    inferno_pc_probe_per_cpu[cs->cpu_index].runtime_helper_hit_count++;

    if (idx >= INFERNO_PC_PROBE_MAX_TARGETS) {
        return;
    }

    t = &inferno_pc_probe_targets[idx];
    if (!t->enabled || t->hit_count >= t->max_hits) {
        return;
    }

    slot = t->hit_count;
    t->hit_count++;
    if (t->hit_count >= t->max_hits) {
        t->enabled = false;
    }
    if (slot >= INFERNO_PC_PROBE_MAX_RECORDS) {
        return; /* counted, but no room to store detail */
    }

    rec = &t->records[slot];
    rec->valid = true;
    rec->cpu_index = cs->cpu_index;
    rec->timestamp_us = (int64_t)g_get_monotonic_time();

    if (t->capture_context && apple_smc_capture_cpu_hook != NULL) {
        apple_smc_capture_cpu_hook(cs->cpu_index, &rec->cpu);
    }
    if (t->capture_frame_chain && apple_smc_capture_frame_chain_hook != NULL) {
        apple_smc_capture_frame_chain_hook(cs->cpu_index, &rec->frame_chain);
        rec->frame_chain_valid = true;
    }
    if (t->mem_probe_base_reg >= 0 && t->mem_probe_base_reg < 31 && rec->cpu.valid) {
        uint64_t addr = rec->cpu.x[t->mem_probe_base_reg] + (uint64_t)t->mem_probe_offset;
        uint64_t val = 0;

        if (cpu_memory_rw_debug(cs, addr, &val, sizeof(val), 0) == 0) {
            rec->mem_probe_valid = true;
            rec->mem_probe_addr = addr;
            rec->mem_probe_value = val;
        } else {
            rec->mem_probe_addr = addr;
        }
    }
}
