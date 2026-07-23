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

#define INFERNO_PC_PROBE_MAX_TARGETS 4
#define INFERNO_PC_PROBE_LABEL_LEN 32

typedef struct InfernoPcProbeTarget {
    uint64_t runtime_pc;
    uint64_t unslid_pc;
    uint32_t max_hits;
    uint32_t hit_count;
    bool enabled;
    char label[INFERNO_PC_PROBE_LABEL_LEN];
} InfernoPcProbeTarget;

extern InfernoPcProbeTarget inferno_pc_probe_targets[INFERNO_PC_PROBE_MAX_TARGETS];
extern int inferno_pc_probe_count;

/*
 * Registers a bounded probe target. runtime_pc = unslid_pc + slide (the same
 * relationship already validated dynamically for the RTKit vtable
 * resolution: unslid 0xfffffff00830fe34 + slide 0x14600000 ==
 * runtime 0xfffffff01c90fe34, observed run3). Must be called before the vCPU
 * starts executing -- there is no locking around the target table.
 */
void inferno_pc_probe_add(uint64_t unslid_pc, uint64_t slide, uint32_t max_hits,
                          const char *label);

/*
 * Translation-time lookup only. Returns the target index if `pc` exactly
 * matches an enabled target, or -1 otherwise. O(INFERNO_PC_PROBE_MAX_TARGETS).
 * Called once per decoded instruction inside aarch64_tr_translate_insn();
 * never called at guest-execution time.
 */
int inferno_pc_probe_match(uint64_t pc);

#endif
