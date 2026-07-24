/*
 * Runtime side of the bounded translation-time PC probe (see
 * include/hw/arm/apple-silicon/inferno-pc-probe.h).
 *
 * This helper is only ever invoked from translated code that
 * aarch64_tr_translate_insn() emitted for an exact, pre-registered target
 * PC -- it is never emitted, and therefore never runs, for any other
 * instruction. It logs and returns; env is read-only here and is never
 * written, so guest register state and control flow are unaffected.
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "cpu.h"
#include "hw/arm/apple-silicon/inferno-pc-probe.h"
#include "hw/misc/apple-silicon/smc.h"

#define HELPER_H "tcg/helper.h"
#include "exec/helper-proto.h.inc"

void helper_inferno_pc_probe_hit(CPUARMState *env, uint32_t idx)
{
    InfernoPcProbeTarget *t;
    int cpu_index;

    if (idx >= INFERNO_PC_PROBE_MAX_TARGETS) {
        return;
    }

    t = &inferno_pc_probe_targets[idx];
    if (!t->enabled || t->hit_count >= t->max_hits) {
        return;
    }

    t->hit_count++;
    if (t->hit_count >= t->max_hits) {
        t->enabled = false;
    }

    cpu_index = env_cpu(env)->cpu_index;
    info_report("[PLUGIN-PC] vcpu=%d runtime_pc=0x%016" PRIx64
               " unslid_pc=0x%016" PRIx64 " hit=%u/%u label=%s ts_us=%" PRIi64,
               cpu_index, t->runtime_pc, t->unslid_pc, t->hit_count, t->max_hits,
               t->label, (int64_t)g_get_monotonic_time());

    if (t->capture_context && apple_smc_capture_cpu_hook != NULL) {
        AppleSMCCpuSnapshot snap;
        int i;

        apple_smc_capture_cpu_hook(cpu_index, &snap);
        t->last_snapshot = snap;
        t->last_snapshot_valid = true;
        info_report("[PLUGIN-PC-CONTEXT] label=%s pc=0x%016" PRIx64 " sp=0x%016" PRIx64
                   " pstate=0x%016" PRIx64 " el=%d",
                   t->label, snap.pc, snap.sp, snap.pstate, snap.el);
        for (i = 0; i < 31; i++) {
            info_report("[PLUGIN-PC-CONTEXT] X%d=0x%016" PRIx64, i, snap.x[i]);
        }
        if (apple_smc_capture_frame_chain_hook != NULL) {
            AppleSMCFrameChain chain;
            apple_smc_capture_frame_chain_hook(cpu_index, &chain);
            info_report("[PLUGIN-PC-CONTEXT] label=%s frame chain (%d frames):",
                       t->label, chain.count);
            for (i = 0; i < chain.count; i++) {
                info_report("[PLUGIN-PC-CONTEXT]   frame[%d] FP=0x%016" PRIx64
                           " LR=0x%016" PRIx64,
                           i, chain.frames[i].fp, chain.frames[i].lr);
            }
        }
    }
}
