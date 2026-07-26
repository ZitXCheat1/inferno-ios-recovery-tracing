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
InfernoPcProbeDiagnostics inferno_pc_probe_diag;

/* Per-CPU counters — each vCPU thread writes only to its own slot. */
InfernoPcProbePerCpuCounters inferno_pc_probe_per_cpu[INFERNO_PC_PROBE_MAX_VCPUS];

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

bool inferno_pc_probe_profile_report(const char *profile_name,
                                     int requested_count)
{
    bool complete = (inferno_pc_probe_dropped_count == 0);

    info_report("[INFERNO-PC-PROBE-PROFILE] Profile:%s Capacity:%d "
                "Requested:%d Registered:%d Dropped:%d Complete:%s",
                profile_name, INFERNO_PC_PROBE_MAX_TARGETS, requested_count,
                inferno_pc_probe_count, inferno_pc_probe_dropped_count,
                complete ? "yes" : "NO");

    return complete;
}

void inferno_pc_probe_aggregate_counters(void)
{
    /*
     * Aggregate all per-CPU counters into the global diagnostics struct.
     * Called once at shutdown, after all vCPUs have stopped.  Each per-CPU
     * slot was written only by its owning vCPU thread during execution.
     */
    int i;
    for (i = 0; i < INFERNO_PC_PROBE_MAX_VCPUS; i++) {
        InfernoPcProbePerCpuCounters *cc = &inferno_pc_probe_per_cpu[i];
        if (!cc->populated) {
            continue;
        }
        inferno_pc_probe_diag.translator_callsite_invocations +=
            cc->translator_callsite_invocations;
        inferno_pc_probe_diag.matcher_invocations +=
            cc->matcher_invocations;
        inferno_pc_probe_diag.exact_match_count +=
            cc->exact_match_count;
        inferno_pc_probe_diag.helper_emit_count +=
            cc->helper_emit_count;
        inferno_pc_probe_diag.runtime_helper_hit_count +=
            cc->runtime_helper_hit_count;
        inferno_pc_probe_diag.per_cpu_counter_count++;
    }
}

void inferno_pc_probe_pipeline_report(void)
{
    int i;

    info_report("[INFERNO-PC-PROBE-PIPELINE] "
                "RegistrationGeneration:1 "
                "RegistrationComplete:%s "
                "RegisteredTargets:%d",
                inferno_pc_probe_diag.registration_complete ? "true" : "false",
                inferno_pc_probe_count);

    info_report("[INFERNO-PC-PROBE-PIPELINE] "
                "MatcherInvocations:%" PRIu64 " "
                "ExactMatches:%" PRIu64 " "
                "HelpersEmitted:%" PRIu64 " "
                "RuntimeHelperHits:%" PRIu64,
                inferno_pc_probe_diag.matcher_invocations,
                inferno_pc_probe_diag.exact_match_count,
                inferno_pc_probe_diag.helper_emit_count,
                inferno_pc_probe_diag.runtime_helper_hit_count);

    info_report("[INFERNO-PC-PROBE-PIPELINE] "
                "PcSamplingEnabled:false "
                "FirstTranslatedPc:unavailable "
                "LastTranslatedPc:unavailable");

    info_report("[INFERNO-PC-PROBE-PIPELINE] "
                "PageTrackingEnabled:false "
                "MailboxTargetPage:not-collected "
                "CopyTargetPage:not-collected "
                "Frame4TargetPage:not-collected "
                "Frame5TargetPage:not-collected");

    info_report("[INFERNO-PC-PROBE-PIPELINE] "
                "CounterImplementation:per-cpu-array "
                "CounterDataRaceFree:true "
                "PerCpuCounterSlots:%d",
                inferno_pc_probe_diag.per_cpu_counter_count);

    /* Print per-target status */
    for (i = 0; i < inferno_pc_probe_count; i++) {
        InfernoPcProbeTarget *t = &inferno_pc_probe_targets[i];
        info_report("[INFERNO-PC-PROBE-TARGET] idx:%d label:%s "
                    "unslid:0x%016" PRIx64 " runtime:0x%016" PRIx64
                    " enabled:%s hit_count:%u max_hits:%u",
                    i, t->label, t->unslid_pc, t->runtime_pc,
                    t->enabled ? "true" : "false",
                    t->hit_count, t->max_hits);
    }
}
