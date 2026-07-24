/*
 * Bounded, translation-time guest-PC probe -- registration/lookup table.
 *
 * See include/hw/arm/apple-silicon/inferno-pc-probe.h for the design
 * rationale. This file only owns the target table and its registration API;
 * the runtime-side helper that fires when a probed PC executes lives in
 * target/arm/tcg/inferno-pc-probe-helper.c, since it needs CPUARMState.
 */

#include "qemu/osdep.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "hw/arm/apple-silicon/inferno-pc-probe.h"

InfernoPcProbeTarget inferno_pc_probe_targets[INFERNO_PC_PROBE_MAX_TARGETS];
int inferno_pc_probe_count;
int inferno_pc_probe_dropped_count;

void inferno_pc_probe_add(uint64_t unslid_pc, uint64_t slide, uint32_t max_hits,
                          const char *label, bool capture_context)
{
    inferno_pc_probe_add_ex(unslid_pc, slide, max_hits, label, capture_context,
                            capture_context, -1, 0);
}

void inferno_pc_probe_add_ex(uint64_t unslid_pc, uint64_t slide, uint32_t max_hits,
                             const char *label, bool capture_context,
                             bool capture_frame_chain,
                             int mem_probe_base_reg, int64_t mem_probe_offset)
{
    InfernoPcProbeTarget *t;
    int i;

    /*
     * t8030_memory_setup() (the only caller today) runs on every machine
     * reset, not just at initial boot -- including resets the guest itself
     * triggers (the SMC reset this whole tracing effort revolves around).
     * Re-registering the same label must update the existing slot in place
     * (new slide, fresh hit_count) rather than appending a duplicate, or
     * the intended "at most max_hits hits" bound would be defeated across
     * a multi-reset process lifetime.
     */
    for (i = 0; i < inferno_pc_probe_count; i++) {
        if (strncmp(inferno_pc_probe_targets[i].label, label,
                    INFERNO_PC_PROBE_LABEL_LEN) == 0) {
            t = &inferno_pc_probe_targets[i];
            t->unslid_pc = unslid_pc;
            t->runtime_pc = unslid_pc + slide;
            t->max_hits = max_hits;
            t->hit_count = 0;
            t->enabled = true;
            t->capture_context = capture_context;
            t->capture_frame_chain = capture_frame_chain;
            t->mem_probe_base_reg = mem_probe_base_reg;
            t->mem_probe_offset = mem_probe_offset;
            memset(t->records, 0, sizeof(t->records));
            info_report("[PLUGIN-PC] re-registered target (reset) unslid_pc=0x%016"
                       PRIx64 " runtime_pc=0x%016" PRIx64 " slide=0x%016" PRIx64
                       " max_hits=%u label=%s",
                       t->unslid_pc, t->runtime_pc, slide, max_hits, t->label);
            return;
        }
    }

    if (inferno_pc_probe_count >= INFERNO_PC_PROBE_MAX_TARGETS) {
        inferno_pc_probe_dropped_count++;
        error_report("[INFERNO-PC-PROBE-TABLE] FATAL: probe table overflow "
                     "(max %d, dropped=%d), target '%s' cannot be registered",
                     INFERNO_PC_PROBE_MAX_TARGETS, inferno_pc_probe_dropped_count,
                     label);
        return;
    }

    t = &inferno_pc_probe_targets[inferno_pc_probe_count++];
    t->unslid_pc = unslid_pc;
    t->runtime_pc = unslid_pc + slide;
    t->max_hits = max_hits;
    t->hit_count = 0;
    t->enabled = true;
    t->capture_context = capture_context;
    t->capture_frame_chain = capture_frame_chain;
    t->mem_probe_base_reg = mem_probe_base_reg;
    t->mem_probe_offset = mem_probe_offset;
    memset(t->records, 0, sizeof(t->records));
    pstrcpy(t->label, sizeof(t->label), label);

    info_report("[PLUGIN-PC] registered target unslid_pc=0x%016" PRIx64
               " runtime_pc=0x%016" PRIx64 " slide=0x%016" PRIx64
               " max_hits=%u label=%s",
               t->unslid_pc, t->runtime_pc, slide, max_hits, t->label);
}

int inferno_pc_probe_match(uint64_t pc)
{
    int i;

    for (i = 0; i < inferno_pc_probe_count; i++) {
        if (inferno_pc_probe_targets[i].enabled &&
            inferno_pc_probe_targets[i].runtime_pc == pc) {
            return i;
        }
    }
    return -1;
}

InfernoPcProbeTarget *inferno_pc_probe_find(const char *label)
{
    int i;

    for (i = 0; i < inferno_pc_probe_count; i++) {
        if (strncmp(inferno_pc_probe_targets[i].label, label,
                    INFERNO_PC_PROBE_LABEL_LEN) == 0) {
            return &inferno_pc_probe_targets[i];
        }
    }
    return NULL;
}

bool inferno_pc_probe_table_summary(void)
{
    bool complete = (inferno_pc_probe_dropped_count == 0);

    info_report("[INFERNO-PC-PROBE-TABLE] registered=%d maximum=%d "
                "dropped=%d complete=%s",
                inferno_pc_probe_count, INFERNO_PC_PROBE_MAX_TARGETS,
                inferno_pc_probe_dropped_count,
                complete ? "yes" : "NO");

    if (!complete) {
        error_report("[INFERNO-PC-PROBE-TABLE] FATAL: %d target(s) were "
                     "dropped due to table overflow -- diagnostic boot "
                     "cannot continue",
                     inferno_pc_probe_dropped_count);
    }

    return complete;
}
