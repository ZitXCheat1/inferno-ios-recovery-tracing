/*
 * Bounded, translation-time guest-PC probe.
 *
 * Unlike QEMU's native breakpoint/watchpoint mechanism (cpu_breakpoint_insert,
 * which raises EXCP_DEBUG and unwinds the TCG execution loop to hand control
 * to a debugger), this mechanism only ever emits a helper call into the
 * translated code stream for instructions whose PC exactly matches a
 * pre-registered target. The helper logs and returns; it never raises an
 * exception, never stops the VM, and never modifies guest registers.
 */
#ifndef HW_ARM_APPLE_SILICON_INFERNO_PC_PROBE_H
#define HW_ARM_APPLE_SILICON_INFERNO_PC_PROBE_H

#include "qemu/osdep.h"
#include "hw/misc/apple-silicon/smc.h"

/* 38 targets registered by the kernel-control-flow-probe profile alone
 * (1 mailbox + 21 frame-4/frame-5/altval + 11 frame-5 + 5 validator).
 * With ramdisk-read-probe enabled, 3 more are added (41 total). Sized at
 * 48 to accommodate the full stable profile plus headroom. Exceeding the
 * cap is a fatal error -- it previously cost a wasted boot through silent
 * target drops. */
#define INFERNO_PC_PROBE_MAX_TARGETS 48
#define INFERNO_PC_PROBE_LABEL_LEN 40
#define INFERNO_PC_PROBE_MAX_RECORDS 2

/*
 * One bounded per-hit record. Deliberately stores raw values only -- the
 * TCG helper performs NO formatted printing; everything is rendered from
 * these records during the shutdown report.
 *
 * NZCV caveat: ARM TCG keeps the condition flags in env->NF/ZF/CF/VF and
 * does NOT keep env->pstate's NZCV bits in sync at arbitrary mid-execution
 * points, so the pstate captured here has STALE NZCV. Branch direction is
 * therefore never inferred from flags -- instead both successors of each
 * decisive branch are hooked, so the direction is proven by which target
 * actually fires. The register operands that feed each comparison (which
 * ARE reliable, being ordinary xregs) are captured for corroboration.
 */
typedef struct InfernoPcProbeRecord {
    bool valid;
    int cpu_index;
    int64_t timestamp_us;
    AppleSMCCpuSnapshot cpu;
    bool frame_chain_valid;
    AppleSMCFrameChain frame_chain;
    /* Optional single guest-memory probe, resolved in the helper via
     * cpu_memory_rw_debug (read-only, same API already used for the
     * frame-chain walk). Used for e.g. [X20+0x7c]. */
    bool mem_probe_valid;
    uint64_t mem_probe_addr;
    uint64_t mem_probe_value;
} InfernoPcProbeRecord;

typedef struct InfernoPcProbeTarget {
    uint64_t runtime_pc;
    uint64_t unslid_pc;
    uint32_t max_hits;
    uint32_t hit_count;
    bool enabled;
    /* When true, the helper additionally captures a full X0-X30 snapshot
     * via apple_smc_capture_cpu_hook. */
    bool capture_context;
    /* When true, also walk a bounded frame chain (only set for entry /
     * validator-call / selected-return targets, never for plain branch
     * observation points -- per the requirement not to capture a frame
     * chain at every branch). */
    bool capture_frame_chain;
    /* When non-zero, the helper reads 8 bytes from
     * (x[mem_probe_base_reg] + mem_probe_offset) into the record. */
    int mem_probe_base_reg; /* -1 = disabled */
    int64_t mem_probe_offset;
    /* Bounded per-hit records; printed at shutdown, never from the helper. */
    InfernoPcProbeRecord records[INFERNO_PC_PROBE_MAX_RECORDS];
    char label[INFERNO_PC_PROBE_LABEL_LEN];
} InfernoPcProbeTarget;

extern InfernoPcProbeTarget inferno_pc_probe_targets[INFERNO_PC_PROBE_MAX_TARGETS];
extern int inferno_pc_probe_count;
extern int inferno_pc_probe_dropped_count;

/*
 * Registers a bounded probe target. runtime_pc = unslid_pc + slide (the same
 * relationship already validated dynamically for the RTKit vtable
 * resolution: unslid 0xfffffff00830fe34 + slide 0x14600000 ==
 * runtime 0xfffffff01c90fe34, observed run3). Must be called before the vCPU
 * starts executing -- there is no locking around the target table.
 */
void inferno_pc_probe_add(uint64_t unslid_pc, uint64_t slide, uint32_t max_hits,
                          const char *label, bool capture_context);

/* Extended registration: adds bounded frame-chain capture and/or a single
 * guest-memory read at (x[base_reg] + offset). base_reg < 0 disables the
 * memory probe. */
void inferno_pc_probe_add_ex(uint64_t unslid_pc, uint64_t slide, uint32_t max_hits,
                             const char *label, bool capture_context,
                             bool capture_frame_chain,
                             int mem_probe_base_reg, int64_t mem_probe_offset);

/*
 * Translation-time lookup only. Returns the target index if `pc` exactly
 * matches an enabled target, or -1 otherwise. O(INFERNO_PC_PROBE_MAX_TARGETS).
 * Called once per decoded instruction inside aarch64_tr_translate_insn();
 * never called at guest-execution time.
 */
int inferno_pc_probe_match(uint64_t pc);

/* Looks up a registered target by label. Returns NULL if not found or not
 * yet registered. Safe to call from a shutdown/report path. */
InfernoPcProbeTarget *inferno_pc_probe_find(const char *label);

/* Prints [INFERNO-PC-PROBE-TABLE] with registered/maximum/dropped/complete.
 * Returns true when the table is complete (zero drops), false when any
 * target was silently dropped. Call this once after all registration is
 * done. */
bool inferno_pc_probe_table_summary(void);

/* Convenience accessor for the first stored hit's register snapshot.
 * Returns NULL when the target never fired or captured no context. */
static inline const AppleSMCCpuSnapshot *
inferno_pc_probe_first_snapshot(const InfernoPcProbeTarget *t)
{
    if (t == NULL || !t->records[0].valid || !t->records[0].cpu.valid) {
        return NULL;
    }
    return &t->records[0].cpu;
}

/* True iff the target fired at least once this run. */
static inline bool inferno_pc_probe_hit(const InfernoPcProbeTarget *t)
{
    return t != NULL && t->hit_count > 0;
}

#endif
