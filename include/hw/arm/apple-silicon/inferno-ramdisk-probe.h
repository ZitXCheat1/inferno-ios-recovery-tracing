/*
 * Bounded, diagnostic-only RAMDisk physical-range read observer.
 *
 * Off by default (-machine t8030,ramdisk-read-probe=on to enable). When
 * disabled, translation never emits the runtime helper call at all -- zero
 * bytes of extra generated code, zero runtime cost. When enabled, only loads
 * whose translated guest-physical address overlaps the registered RAMDisk
 * range are logged; everything else is a cheap range check with no logging.
 *
 * This does not use QEMU breakpoints, watchpoints, or EXCP_DEBUG. It never
 * writes guest registers and never alters guest control flow -- the real
 * load (already being generated at every instrumented call site) proceeds
 * completely unmodified; this only observes.
 */
#ifndef HW_ARM_APPLE_SILICON_INFERNO_RAMDISK_PROBE_H
#define HW_ARM_APPLE_SILICON_INFERNO_RAMDISK_PROBE_H

#include "qemu/osdep.h"

#define INFERNO_RAMDISK_PROBE_MAX_EVENTS 64
#define INFERNO_RAMDISK_PROBE_MAX_UNIQUE_PCS 16

typedef struct InfernoRamdiskProbePc {
    uint64_t runtime_pc;
    uint32_t hit_count;
    uint64_t first_offset;
    /* bit N set means an access of (N+1) bytes was observed at this PC */
    uint32_t access_sizes_seen;
} InfernoRamdiskProbePc;

typedef struct InfernoRamdiskProbeState {
    bool gate_enabled;   /* from -machine t8030,ramdisk-read-probe=on; fixed for process lifetime */
    bool registered;     /* base/size known for the current boot attempt */
    uint64_t base;
    uint64_t size;
    uint32_t max_events;
    uint32_t event_count;
    bool header_overlap_seen;
    bool header_snapshot_taken;
    int unique_pc_count;
    InfernoRamdiskProbePc unique_pcs[INFERNO_RAMDISK_PROBE_MAX_UNIQUE_PCS];
} InfernoRamdiskProbeState;

extern InfernoRamdiskProbeState inferno_ramdisk_probe;

/* Set once from the -machine property. Cannot be toggled after boot. */
void inferno_ramdisk_probe_set_gate(bool enabled);

/*
 * Idempotent: safe to call on every machine reset (t8030_memory_setup runs
 * on every reset, including guest-triggered ones). Updates base/size -- in
 * principle these could shift between boot attempts -- and resets the event
 * counter and unique-PC table for a fresh attempt. Does not touch
 * gate_enabled.
 */
void inferno_ramdisk_probe_register(uint64_t base, uint64_t size, uint32_t max_events);

/*
 * Translation-time query only -- true iff the gate is enabled and a range is
 * registered. Used to decide whether to emit the helper call at all; never
 * called at guest-execution time.
 */
bool inferno_ramdisk_probe_active(void);

/* Prints the unique-PC summary table. Called from the machine shutdown path. */
void inferno_ramdisk_probe_report(void);

#endif
