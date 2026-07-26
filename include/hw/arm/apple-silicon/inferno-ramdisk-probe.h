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
#include "hw/misc/apple-silicon/smc.h"

#define INFERNO_RAMDISK_PROBE_MAX_EVENTS 64
#define INFERNO_RAMDISK_PROBE_MAX_UNIQUE_PCS 16
#define INFERNO_RAMDISK_BLOCK_SIZE 4096
/* 32768 blocks * 4096 bytes/block = 128MiB -- comfortably covers the
 * ~103MiB (26375-block) RestoreRamDisk with headroom, fixed-size, no heap. */
#define INFERNO_RAMDISK_MAX_BLOCKS 32768
#define INFERNO_RAMDISK_BITMAP_BYTES (INFERNO_RAMDISK_MAX_BLOCKS / 8)
#define INFERNO_HFSX_REGION_COUNT 6

typedef struct InfernoRamdiskProbePc {
    uint64_t runtime_pc;
    uint32_t hit_count;
    uint64_t first_offset;
    /* bit N set means an access of (N+1) bytes was observed at this PC */
    uint32_t access_sizes_seen;
} InfernoRamdiskProbePc;

/*
 * Captured exactly once, on the first read overlapping the HFSX
 * volume-header range. Reuses the already-proven synchronous RTKit capture
 * hooks (apple_smc_capture_cpu_hook / apple_smc_capture_frame_chain_hook) --
 * no new register/frame-walk code was written for this.
 */
typedef struct InfernoRamdiskHeaderContext {
    bool captured;
    uint64_t source_va;
    uint64_t source_pa;
    /* Destination of the copy (X0/X1/X2 at the captured PC still hold the
     * copy routine's raw dest/src/len arguments unclobbered -- see
     * inferno-ramdisk-probe-helper.c). dest_pa is only valid when
     * dest_pa_valid is true (translation can fail if the destination page
     * isn't mapped at the exact capture instant). */
    uint64_t dest_va;
    uint64_t dest_pa;
    bool dest_pa_valid;
    uint32_t copy_len;
    uint64_t copy_pc;
    uint32_t access_size;
    uint64_t kernel_slide;
    AppleSMCCpuSnapshot cpu;
    AppleSMCFrameChain frame_chain;
} InfernoRamdiskHeaderContext;

#define INFERNO_HFSX_DEST_PROBE_MAX_EVENTS 64
#define INFERNO_HFSX_DEST_PROBE_MAX_UNIQUE_PCS 16
#define INFERNO_HFSX_DEST_PROBE_LEN 0x200

/*
 * Second, independent dynamic range probe: once the VolumeHeader copy's
 * destination VA is known (from InfernoRamdiskHeaderContext above),
 * registers [dest_va, dest_va+0x200) and instruments guest reads from that
 * range using the same load-instrumentation funnels already used for the
 * RAMDisk range -- this proves who actually *reads* the copied buffer,
 * separately from who wrote it.
 */
typedef struct InfernoHfsxDestProbeState {
    /* gate_enabled: from -machine t8030,hfsx-destination-load-probe=on.
     * Off by default and, since this cycle, no longer implied by
     * ramdisk-read-probe=on -- this is the broad per-load helper confirmed
     * (via A/B testing) to cause guest ticket-spinlock timeouts under load,
     * so it must be opted into explicitly and separately. */
    bool gate_enabled;
    bool active;
    uint64_t dest_va;
    uint32_t event_count;
    uint64_t total_accesses;
    int unique_pc_count;
    InfernoRamdiskProbePc unique_pcs[INFERNO_HFSX_DEST_PROBE_MAX_UNIQUE_PCS];
    bool signature_byte_seen;
    /* One-time full capture on the first read overlapping destination
     * offsets 0x00-0x01 (the signature field itself). */
    InfernoRamdiskHeaderContext signature_consumer_context;
    uint8_t signature_consumer_raw_bytes[8];
    uint32_t signature_consumer_access_size;
    int64_t first_read_ts_us;
    int64_t last_read_ts_us;
} InfernoHfsxDestProbeState;

extern InfernoHfsxDestProbeState inferno_hfsx_dest_probe;

/* Set once from the -machine hfsx-destination-load-probe property. */
void inferno_hfsx_dest_probe_set_gate(bool enabled);

/* Called once the VolumeHeader copy's destination VA is known (from inside
 * the RAMDisk-read helper, at the point the header-region context is
 * captured). No-op unless gate_enabled. Idempotent: only the first call in
 * a run has any effect. */
void inferno_hfsx_dest_probe_activate(uint64_t dest_va);

typedef struct InfernoHfsxRegion {
    const char *name;
    uint64_t start_offset; /* offset within the RAMDisk, inclusive */
    uint64_t end_offset;   /* exclusive */
    bool configured;
    bool read_observed;
    uint64_t first_offset;
    uint64_t first_pc;
    uint32_t read_count;
    uint64_t total_bytes;
    uint32_t unique_blocks;
    /* One-time full-context capture (register+frame-chain) for this
     * region's first observed read -- separate per region, each captured
     * exactly once, not per access. */
    InfernoRamdiskHeaderContext context;
} InfernoHfsxRegion;

typedef struct InfernoRamdiskProbeState {
    bool gate_enabled;   /* from -machine t8030,ramdisk-read-probe=on; fixed for process lifetime */
    bool registered;     /* base/size known for the current boot attempt */
    uint64_t base;
    uint64_t size;
    uint32_t max_events;
    uint32_t event_count;        /* detailed (formatted-log) events, capped at max_events */
    bool header_overlap_seen;
    bool header_snapshot_taken;
    int unique_pc_count;
    InfernoRamdiskProbePc unique_pcs[INFERNO_RAMDISK_PROBE_MAX_UNIQUE_PCS];

    /* Block-aware accounting -- continues after event_count hits max_events. */
    uint8_t block_bitmap[INFERNO_RAMDISK_BITMAP_BYTES];
    uint64_t total_accesses;     /* unbounded counter, all matching reads ever */
    uint64_t total_bytes;
    uint32_t unique_blocks;
    uint64_t lowest_offset;
    uint64_t highest_offset;
    bool have_offset_range;
    uint32_t first_blocks[32];
    int first_blocks_count;
    uint32_t last_blocks[32]; /* ring buffer, oldest overwritten first */
    int last_blocks_count;
    int last_blocks_next;

    InfernoHfsxRegion regions[INFERNO_HFSX_REGION_COUNT];
} InfernoRamdiskProbeState;

extern InfernoRamdiskProbeState inferno_ramdisk_probe;

/* Set once from the -machine property. Cannot be toggled after boot. */
void inferno_ramdisk_probe_set_gate(bool enabled);

/*
 * Idempotent: safe to call on every machine reset (t8030_memory_setup runs
 * on every reset, including guest-triggered ones). Updates base/size -- in
 * principle these could shift between boot attempts -- and resets the event
 * counter, unique-PC table, block bitmap, and region stats for a fresh
 * attempt. Does not touch gate_enabled. Also (re-)registers the HFSX
 * special-file regions using offsets established by offline volume-header
 * analysis (see build-provenance.json) -- these are fixed offsets within the
 * RAMDisk, not re-parsed at runtime.
 */
void inferno_ramdisk_probe_register(uint64_t base, uint64_t size, uint32_t max_events);

/*
 * Translation-time query only -- true iff the gate is enabled and a range is
 * registered. Used to decide whether to emit the helper call at all; never
 * called at guest-execution time.
 */
bool inferno_ramdisk_probe_active(void);

/* Prints the unique-PC summary, header-context, and HFSX-region reports.
 * Called from the machine shutdown path. */
void inferno_ramdisk_probe_report(void);

/*
 * Narrow mount-stage summary ([INFERNO-MOUNT-STAGES]), built from the
 * hfsx_probe_entry/hfsx_signature_cmp/hfsx_signature_matched/
 * hfsx_probe_return PC-probe targets registered in t8030.c. HFSX-signature
 * fields are proven this cycle; mountroot/HFS-mount/root-vnode fields are
 * explicitly reported as not attempted this cycle rather than guessed.
 */
void inferno_mount_stage_report(void);

/* [INFERNO-PC-PROBE-COVERAGE]: dumps every registered PC-probe target's
 * label/unslid/runtime address, registration point, and hit count, so
 * "zero hits" can be distinguished from "never registered". Called from
 * the machine shutdown path. */
void inferno_pc_probe_coverage_report(void);

/* [INFERNO-HFSX-RECOGNITION]: the bounded end-of-run summary tying
 * together the header copy, destination-buffer reads, and PC-probe
 * coverage into the fields the task requires. Called from the machine
 * shutdown path. */
void inferno_hfsx_recognition_report(void);

/* [INFERNO-HFSX-CONTROL-FLOW]: frame[4]/frame[5] decision-point report
 * built from this cycle's kernel-control-flow-probe targets. Called from
 * the machine shutdown path. */
void inferno_hfsx_control_flow_report(void);
void inferno_bsd_init_progress_report(int64_t reset_ts_us);

/* [INFERNO-POST-BSD-INIT]: traces post-bsd_init flow through launchd exec,
 * initproc exit, and kernel_bootstrap completion. Called from the shutdown
 * notifier after the bsd_init progress report. */
void inferno_post_bsd_init_report(int64_t reset_ts_us);

/* [INFERNO-HFSX-TO-SMC]: correlates the last observed HFS control-flow
 * event with the guest SMC reset timestamp. */
void inferno_hfsx_to_smc_report(int64_t reset_ts_us);

#endif
