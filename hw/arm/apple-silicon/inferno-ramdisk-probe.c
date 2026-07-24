/*
 * Bounded RAMDisk read-probe -- registration/state and shutdown report.
 *
 * See include/hw/arm/apple-silicon/inferno-ramdisk-probe.h for the design
 * rationale. The runtime-side load/store helpers that fire on instrumented
 * guest accesses live in target/arm/tcg/inferno-ramdisk-probe-helper.c,
 * since they need CPUARMState and guest-memory access.
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "hw/arm/apple-silicon/inferno-ramdisk-probe.h"
#include "hw/arm/apple-silicon/inferno-pc-probe.h"

InfernoRamdiskProbeState inferno_ramdisk_probe;
InfernoHfsxDestProbeState inferno_hfsx_dest_probe;

/*
 * Fixed RAMDisk-relative byte ranges for the HFSX special files, derived
 * once by offline-parsing this exact RestoreRamDisk's HFSPlusVolumeHeader
 * fork-extent descriptors (all five forks fit in their first/only inline
 * extent -- no Extents Overflow B-tree traversal was needed). Not re-parsed
 * at runtime; see build-provenance.json for the parse this was derived from.
 * StartupFile has logicalSize=0 (no extents) in this image and is left
 * unconfigured.
 */
static const struct {
    const char *name;
    uint64_t start;
    uint64_t end;
} INFERNO_HFSX_KNOWN_REGIONS[INFERNO_HFSX_REGION_COUNT] = {
    { "VolumeHeader", 0x400, 0x600 },
    { "AllocationFile", 0x1000, 0x3000 },
    { "ExtentsOverflow", 0x3000, 0x169000 },
    { "CatalogFile", 0x10cb000, 0x1231000 },
    { "AttributesFile", 0x169000, 0x2cf000 },
    { "StartupFile", 0, 0 }, /* logicalSize=0 in this image; left unconfigured */
};

void inferno_ramdisk_probe_set_gate(bool enabled)
{
    inferno_ramdisk_probe.gate_enabled = enabled;
    if (enabled) {
        info_report("[INFERNO-RAMDISK-PROBE] gate: enabled (ramdisk-read-probe=on)");
    }
}

void inferno_ramdisk_probe_register(uint64_t base, uint64_t size, uint32_t max_events)
{
    int i;

    if (!inferno_ramdisk_probe.gate_enabled) {
        return;
    }

    inferno_ramdisk_probe.base = base;
    inferno_ramdisk_probe.size = size;
    inferno_ramdisk_probe.max_events = max_events;
    inferno_ramdisk_probe.event_count = 0;
    inferno_ramdisk_probe.header_overlap_seen = false;
    inferno_ramdisk_probe.header_snapshot_taken = false;
    inferno_ramdisk_probe.unique_pc_count = 0;
    memset(inferno_ramdisk_probe.unique_pcs, 0, sizeof(inferno_ramdisk_probe.unique_pcs));
    memset(inferno_ramdisk_probe.block_bitmap, 0, sizeof(inferno_ramdisk_probe.block_bitmap));
    inferno_ramdisk_probe.total_accesses = 0;
    inferno_ramdisk_probe.total_bytes = 0;
    inferno_ramdisk_probe.unique_blocks = 0;
    inferno_ramdisk_probe.lowest_offset = 0;
    inferno_ramdisk_probe.highest_offset = 0;
    inferno_ramdisk_probe.have_offset_range = false;
    memset(inferno_ramdisk_probe.first_blocks, 0, sizeof(inferno_ramdisk_probe.first_blocks));
    inferno_ramdisk_probe.first_blocks_count = 0;
    memset(inferno_ramdisk_probe.last_blocks, 0, sizeof(inferno_ramdisk_probe.last_blocks));
    inferno_ramdisk_probe.last_blocks_count = 0;
    inferno_ramdisk_probe.last_blocks_next = 0;
    {
        bool dest_probe_gate = inferno_hfsx_dest_probe.gate_enabled;
        memset(&inferno_hfsx_dest_probe, 0, sizeof(inferno_hfsx_dest_probe));
        inferno_hfsx_dest_probe.gate_enabled = dest_probe_gate;
    }

    for (i = 0; i < INFERNO_HFSX_REGION_COUNT; i++) {
        InfernoHfsxRegion *r = &inferno_ramdisk_probe.regions[i];
        memset(r, 0, sizeof(*r));
        r->name = INFERNO_HFSX_KNOWN_REGIONS[i].name;
        r->start_offset = INFERNO_HFSX_KNOWN_REGIONS[i].start;
        r->end_offset = INFERNO_HFSX_KNOWN_REGIONS[i].end;
        r->configured = (r->end_offset > r->start_offset);
    }

    inferno_ramdisk_probe.registered = true;

    info_report("[INFERNO-RAMDISK-PROBE] base: 0x%016" PRIx64, base);
    info_report("[INFERNO-RAMDISK-PROBE] size: 0x%016" PRIx64, size);
    info_report("[INFERNO-RAMDISK-PROBE] end: 0x%016" PRIx64, base + size);
    info_report("[INFERNO-RAMDISK-PROBE] max-events: %u", max_events);
}

bool inferno_ramdisk_probe_active(void)
{
    return inferno_ramdisk_probe.gate_enabled && inferno_ramdisk_probe.registered;
}

void inferno_hfsx_dest_probe_set_gate(bool enabled)
{
    inferno_hfsx_dest_probe.gate_enabled = enabled;
    if (enabled) {
        info_report("[INFERNO-HFSX-HEADER-READ] gate: enabled (hfsx-destination-load-probe=on) "
                   "-- broad per-load helper, confirmed capable of causing guest ticket-"
                   "spinlock timeouts under load; use only when explicitly needed");
    }
}

void inferno_hfsx_dest_probe_activate(uint64_t dest_va)
{
    if (!inferno_hfsx_dest_probe.gate_enabled) {
        return;
    }
    if (inferno_hfsx_dest_probe.active) {
        return; /* first activation wins for this run */
    }
    inferno_hfsx_dest_probe.active = true;
    inferno_hfsx_dest_probe.dest_va = dest_va;
    info_report("[INFERNO-HFSX-HEADER-READ] destination-buffer probe activated: "
               "dest_va=0x%016" PRIx64 " len=0x%x", dest_va, INFERNO_HFSX_DEST_PROBE_LEN);
}

static void inferno_ramdisk_probe_report_one_context(const char *region_name,
                                                      InfernoRamdiskHeaderContext *hc)
{
    int i;

    if (!hc->captured) {
        info_report("[INFERNO-HFSX-CONTEXT] region=%s not captured this run", region_name);
        return;
    }

    info_report("[INFERNO-HFSX-CONTEXT] region=%s source_va=0x%016" PRIx64
               " source_pa=0x%016" PRIx64 " access_size=%u kernel_slide=0x%016" PRIx64,
               region_name, hc->source_va, hc->source_pa, hc->access_size, hc->kernel_slide);
    info_report("[INFERNO-HFSX-CONTEXT] region=%s cpu=%d el=%d pc=0x%016" PRIx64
               " sp=0x%016" PRIx64 " pstate=0x%016" PRIx64,
               region_name, hc->cpu.cpu_index, hc->cpu.el, hc->cpu.pc, hc->cpu.sp,
               hc->cpu.pstate);
    for (i = 0; i < 31; i++) {
        info_report("[INFERNO-HFSX-CONTEXT] region=%s X%d=0x%016" PRIx64, region_name, i,
                   hc->cpu.x[i]);
    }
    info_report("[INFERNO-HFSX-CONTEXT] region=%s frame chain (%d frames):", region_name,
               hc->frame_chain.count);
    for (i = 0; i < hc->frame_chain.count; i++) {
        info_report("[INFERNO-HFSX-CONTEXT] region=%s   frame[%d] FP=0x%016" PRIx64
                   " LR=0x%016" PRIx64,
                   region_name, i, hc->frame_chain.frames[i].fp, hc->frame_chain.frames[i].lr);
    }
}

static void inferno_ramdisk_probe_report_header_context(void)
{
    int i;

    for (i = 0; i < INFERNO_HFSX_REGION_COUNT; i++) {
        InfernoHfsxRegion *r = &inferno_ramdisk_probe.regions[i];
        if (!r->configured) {
            continue;
        }
        inferno_ramdisk_probe_report_one_context(r->name, &r->context);
    }
}

static void inferno_ramdisk_probe_report_regions(void)
{
    int i;

    info_report("[INFERNO-HFSX-REGIONS] === region report ===");
    for (i = 0; i < INFERNO_HFSX_REGION_COUNT; i++) {
        InfernoHfsxRegion *r = &inferno_ramdisk_probe.regions[i];
        if (!r->configured) {
            info_report("[INFERNO-HFSX-REGIONS] %s: not configured (empty in this image)",
                       r->name);
            continue;
        }
        info_report("[INFERNO-HFSX-REGIONS] %s: range=[0x%" PRIx64 ",0x%" PRIx64 ")"
                   " read=%s first_pc=0x%016" PRIx64 " first_offset=0x%" PRIx64
                   " count=%u bytes=%" PRIu64 " unique_blocks=%u",
                   r->name, r->start_offset, r->end_offset,
                   r->read_observed ? "true" : "false", r->first_pc, r->first_offset,
                   r->read_count, r->total_bytes, r->unique_blocks);
    }
    info_report("[INFERNO-HFSX-REGIONS] HfsxVolumeHeaderRead=%s "
               "HfsxAllocationFileRead=%s HfsxExtentsFileRead=%s "
               "HfsxCatalogFileRead=%s HfsxAttributesFileRead=%s",
               inferno_ramdisk_probe.regions[0].read_observed ? "true" : "false",
               inferno_ramdisk_probe.regions[1].read_observed ? "true" : "false",
               inferno_ramdisk_probe.regions[2].read_observed ? "true" : "false",
               inferno_ramdisk_probe.regions[3].read_observed ? "true" : "false",
               inferno_ramdisk_probe.regions[4].read_observed ? "true" : "false");
}

static void inferno_hfsx_dest_probe_report(void)
{
    int i;

    if (!inferno_hfsx_dest_probe.active) {
        info_report("[INFERNO-HFSX-HEADER-READ] destination-buffer probe never activated "
                   "this run (VolumeHeader copy destination was not captured)");
        return;
    }

    info_report("[INFERNO-HFSX-HEADER-READ] === destination-buffer read report ===");
    info_report("[INFERNO-HFSX-HEADER-READ] dest_va=0x%016" PRIx64 " len=0x%x "
               "detailed_events=%u/%u total_accesses=%" PRIu64,
               inferno_hfsx_dest_probe.dest_va, INFERNO_HFSX_DEST_PROBE_LEN,
               inferno_hfsx_dest_probe.event_count, INFERNO_HFSX_DEST_PROBE_MAX_EVENTS,
               inferno_hfsx_dest_probe.total_accesses);
    info_report("[INFERNO-HFSX-HEADER-READ] unique reader PCs: %d/%d",
               inferno_hfsx_dest_probe.unique_pc_count, INFERNO_HFSX_DEST_PROBE_MAX_UNIQUE_PCS);
    for (i = 0; i < inferno_hfsx_dest_probe.unique_pc_count; i++) {
        InfernoRamdiskProbePc *p = &inferno_hfsx_dest_probe.unique_pcs[i];
        info_report("[INFERNO-HFSX-HEADER-READ]   runtime_pc=0x%016" PRIx64
                   " hit_count=%u first_offset=0x%" PRIx64 " access_sizes_seen_mask=0x%x",
                   p->runtime_pc, p->hit_count, p->first_offset, p->access_sizes_seen);
    }
    info_report("[INFERNO-HFSX-HEADER-READ] first_read_ts_us=%" PRIi64
               " last_read_ts_us=%" PRIi64,
               inferno_hfsx_dest_probe.first_read_ts_us, inferno_hfsx_dest_probe.last_read_ts_us);

    if (!inferno_hfsx_dest_probe.signature_byte_seen) {
        info_report("[INFERNO-HFSX-SIGNATURE-CONSUMER] no read observed overlapping "
                   "destination offset 0x00-0x01 this run");
        return;
    }
    info_report("[INFERNO-HFSX-SIGNATURE-CONSUMER] raw_bytes[0..7]=%02x %02x %02x %02x "
               "%02x %02x %02x %02x access_size=%u",
               inferno_hfsx_dest_probe.signature_consumer_raw_bytes[0],
               inferno_hfsx_dest_probe.signature_consumer_raw_bytes[1],
               inferno_hfsx_dest_probe.signature_consumer_raw_bytes[2],
               inferno_hfsx_dest_probe.signature_consumer_raw_bytes[3],
               inferno_hfsx_dest_probe.signature_consumer_raw_bytes[4],
               inferno_hfsx_dest_probe.signature_consumer_raw_bytes[5],
               inferno_hfsx_dest_probe.signature_consumer_raw_bytes[6],
               inferno_hfsx_dest_probe.signature_consumer_raw_bytes[7],
               inferno_hfsx_dest_probe.signature_consumer_access_size);
    inferno_ramdisk_probe_report_one_context("SignatureConsumer",
                                             &inferno_hfsx_dest_probe.signature_consumer_context);
}

void inferno_ramdisk_probe_report(void)
{
    int i;

    if (!inferno_ramdisk_probe.gate_enabled) {
        return;
    }

    info_report("[INFERNO-RAMDISK-PROBE] === unique guest-PC report ===");
    info_report("[INFERNO-RAMDISK-PROBE] detailed events: %u/%u",
               inferno_ramdisk_probe.event_count, inferno_ramdisk_probe.max_events);
    info_report("[INFERNO-RAMDISK-PROBE] unique PCs tracked: %d/%d",
               inferno_ramdisk_probe.unique_pc_count, INFERNO_RAMDISK_PROBE_MAX_UNIQUE_PCS);
    for (i = 0; i < inferno_ramdisk_probe.unique_pc_count; i++) {
        InfernoRamdiskProbePc *p = &inferno_ramdisk_probe.unique_pcs[i];
        info_report("[INFERNO-RAMDISK-PROBE]   runtime_pc=0x%016" PRIx64
                   " hit_count=%u first_offset=0x%" PRIx64 " access_sizes_seen_mask=0x%x",
                   p->runtime_pc, p->hit_count, p->first_offset, p->access_sizes_seen);
    }

    info_report("[INFERNO-RAMDISK-PROBE] === block-aware accounting ===");
    info_report("[INFERNO-RAMDISK-PROBE] block_size=%d total_accesses=%" PRIu64
               " total_bytes=%" PRIu64 " unique_blocks=%u lowest_offset=0x%" PRIx64
               " highest_offset=0x%" PRIx64,
               INFERNO_RAMDISK_BLOCK_SIZE, inferno_ramdisk_probe.total_accesses,
               inferno_ramdisk_probe.total_bytes, inferno_ramdisk_probe.unique_blocks,
               inferno_ramdisk_probe.lowest_offset, inferno_ramdisk_probe.highest_offset);
    {
        GString *s1 = g_string_new("[INFERNO-RAMDISK-PROBE] first unique blocks:");
        GString *s2 = g_string_new("[INFERNO-RAMDISK-PROBE] last unique blocks:");
        for (i = 0; i < inferno_ramdisk_probe.first_blocks_count; i++) {
            g_string_append_printf(s1, " %u", inferno_ramdisk_probe.first_blocks[i]);
        }
        for (i = 0; i < inferno_ramdisk_probe.last_blocks_count; i++) {
            int idx = (inferno_ramdisk_probe.last_blocks_next - inferno_ramdisk_probe.last_blocks_count + i
                      + (int)ARRAY_SIZE(inferno_ramdisk_probe.last_blocks)) %
                     (int)ARRAY_SIZE(inferno_ramdisk_probe.last_blocks);
            g_string_append_printf(s2, " %u", inferno_ramdisk_probe.last_blocks[idx]);
        }
        info_report("%s", s1->str);
        info_report("%s", s2->str);
        g_string_free(s1, true);
        g_string_free(s2, true);
    }

    inferno_ramdisk_probe_report_header_context();
    inferno_ramdisk_probe_report_regions();
    inferno_hfsx_dest_probe_report();
}

void inferno_mount_stage_report(void)
{
    InfernoPcProbeTarget *entry, *cmp, *matched, *ret;
    bool probe_entered, sig_observed, sig_accepted;
    int64_t probe_return = -1;
    bool have_return = false;

    if (!inferno_ramdisk_probe.gate_enabled) {
        return;
    }

    entry = inferno_pc_probe_find("hfsx_probe_entry");
    cmp = inferno_pc_probe_find("hfsx_signature_cmp");
    matched = inferno_pc_probe_find("hfsx_signature_matched");
    ret = inferno_pc_probe_find("hfsx_probe_return");

    probe_entered = entry != NULL && entry->hit_count > 0;
    sig_observed = cmp != NULL && cmp->hit_count > 0;
    sig_accepted = matched != NULL && matched->hit_count > 0;
    if (ret != NULL && ret->hit_count > 0 && ret->last_snapshot_valid) {
        /* W22 is copied into X0 at the shared return point this PC sits at
         * (mov x0, x22 immediately follows in the disassembly); X22 itself
         * already holds the return value at the moment this hook fires. */
        probe_return = (int64_t)(int32_t)ret->last_snapshot.x[22];
        have_return = true;
    }

    info_report("[INFERNO-MOUNT-STAGES] HfsxProbeEntered: %s",
               probe_entered ? "true" : "false");
    info_report("[INFERNO-MOUNT-STAGES] HfsxSignatureObserved: %s",
               sig_observed ? "true" : "false");
    if (sig_observed && cmp->last_snapshot_valid) {
        info_report("[INFERNO-MOUNT-STAGES]   observed X8 (byte-swapped signature)=0x%016"
                   PRIx64, cmp->last_snapshot.x[8]);
    }
    info_report("[INFERNO-MOUNT-STAGES] HfsxSignatureAccepted: %s",
               sig_accepted ? "true" : "false");
    if (have_return) {
        info_report("[INFERNO-MOUNT-STAGES] HfsxProbeReturn: %" PRIi64, probe_return);
    } else {
        info_report("[INFERNO-MOUNT-STAGES] HfsxProbeReturn: not captured");
    }

    info_report("[INFERNO-MOUNT-STAGES] MountrootEntered: not attempted this cycle");
    info_report("[INFERNO-MOUNT-STAGES] HfsMountEntered: not attempted this cycle");
    info_report("[INFERNO-MOUNT-STAGES] MountReturnCaptured: false");
    info_report("[INFERNO-MOUNT-STAGES] MountReturnCode: not captured");

    info_report("[INFERNO-MOUNT-STAGES] RootVnodeSelected: unknown (not attempted this cycle)");
    info_report("[INFERNO-MOUNT-STAGES] RootMountSucceeded: unknown (not attempted this cycle)");

    info_report("[INFERNO-MOUNT-STAGES] LastMountFunction: hfsx_probe_return "
               "(unslid 0xfffffff00960c754) -- highest traced this cycle");
    if (ret != NULL) {
        info_report("[INFERNO-MOUNT-STAGES] LastMountPC: runtime 0x%016" PRIx64
                   " unslid 0x%016" PRIx64, ret->runtime_pc, ret->unslid_pc);
    }
    info_report("[INFERNO-MOUNT-STAGES] LastMountError: %s",
               have_return ? (probe_return == 0 ? "none (return 0)" : "nonzero return") :
               "not captured");
    info_report("[INFERNO-MOUNT-STAGES] ElapsedFromMountToReset: not measured this cycle");
}

void inferno_pc_probe_coverage_report(void)
{
    int i;

    if (!inferno_ramdisk_probe.gate_enabled) {
        return;
    }

    info_report("[INFERNO-PC-PROBE-COVERAGE] === coverage report ===");
    info_report("[INFERNO-PC-PROBE-COVERAGE] all targets below are registered by "
               "t8030_memory_setup(), synchronously, before t8030_cpu_reset() releases any "
               "vCPU in the same call -- i.e. before the first guest instruction of this boot "
               "attempt executes. This is identical registration timing for every target; "
               "there is no target-specific 'registered after translation' failure mode "
               "possible within this mechanism as implemented.");
    for (i = 0; i < inferno_pc_probe_count; i++) {
        InfernoPcProbeTarget *t = &inferno_pc_probe_targets[i];
        info_report("[INFERNO-PC-PROBE-COVERAGE] label=%s unslid=0x%016" PRIx64
                   " runtime=0x%016" PRIx64 " registered_before_cpu_release=true "
                   "execution_hits=%u/%u",
                   t->label, t->unslid_pc, t->runtime_pc, t->hit_count, t->max_hits);
    }
    info_report("[INFERNO-PC-PROBE-COVERAGE] 'TB translated' / 'helper injected' are not "
               "independently instrumented booleans in this build -- they are logically "
               "implied by execution_hits>0 (a hit can only occur if translation already "
               "emitted the helper call for that exact PC). A hit count of 0 after a full "
               "boot to SMC reset means either the PC was never translated (never executed) "
               "or -- in this bounded window -- both are functionally indistinguishable from "
               "outside the TCG translator without adding a separate, unconditional "
               "per-TB-start log (rejected: that would mean instrumenting every translated "
               "block, which item 2's own spirit and the prior cycles' performance findings "
               "argue against). The corroborating evidence used instead is comparative: "
               "targets in the exact same registration call and code block (ramdisk_store_1/2, "
               "ramdisk_copyloop_entry, mailbox_helper) DID fire reliably in the same runs, "
               "which rules out a registration-timing bug specific to the HFSX targets.");
}

void inferno_hfsx_recognition_report(void)
{
    InfernoHfsxRegion *vh = &inferno_ramdisk_probe.regions[0];
    InfernoPcProbeTarget *entry, *cmp, *matched, *ret;
    bool static_translated_and_executed;

    if (!inferno_ramdisk_probe.gate_enabled) {
        return;
    }

    entry = inferno_pc_probe_find("hfsx_probe_entry");
    cmp = inferno_pc_probe_find("hfsx_signature_cmp");
    matched = inferno_pc_probe_find("hfsx_signature_matched");
    ret = inferno_pc_probe_find("hfsx_probe_return");
    static_translated_and_executed = entry != NULL && entry->hit_count > 0;

    info_report("[INFERNO-HFSX-RECOGNITION] HeaderCopied: %s",
               vh->context.captured ? "true" : "false");
    if (vh->context.captured) {
        info_report("[INFERNO-HFSX-RECOGNITION] HeaderDestination: va=0x%016" PRIx64
                   " pa=%s0x%016" PRIx64,
                   vh->context.dest_va, vh->context.dest_pa_valid ? "" : "(invalid) ",
                   vh->context.dest_pa);
    } else {
        info_report("[INFERNO-HFSX-RECOGNITION] HeaderDestination: not captured");
    }
    info_report("[INFERNO-HFSX-RECOGNITION] HeaderBytesValid: %s",
               inferno_hfsx_dest_probe.active ? "see [INFERNO-HFSX-HEADER-READ] snapshot" :
               "not verified this run (destination probe never activated)");

    info_report("[INFERNO-HFSX-RECOGNITION] DestinationReadsObserved: %s",
               inferno_hfsx_dest_probe.total_accesses > 0 ? "true" : "false");
    info_report("[INFERNO-HFSX-RECOGNITION] DestinationReadCount: %" PRIu64,
               inferno_hfsx_dest_probe.total_accesses);
    info_report("[INFERNO-HFSX-RECOGNITION] UniqueReaderFunctions: %d (unique PCs; not "
               "grouped into functions at runtime -- see build-provenance.json for the "
               "offline symbolication)",
               inferno_hfsx_dest_probe.unique_pc_count);

    if (inferno_hfsx_dest_probe.signature_byte_seen) {
        info_report("[INFERNO-HFSX-RECOGNITION] SignatureConsumerPC: runtime=0x%016" PRIx64,
                   inferno_hfsx_dest_probe.signature_consumer_context.cpu.pc);
    } else {
        info_report("[INFERNO-HFSX-RECOGNITION] SignatureConsumerPC: none observed this run");
    }
    info_report("[INFERNO-HFSX-RECOGNITION] SignatureConsumerFunction: not resolved at "
               "runtime -- see build-provenance.json offline symbolication");
    info_report("[INFERNO-HFSX-RECOGNITION] ActualSignatureValue: %s",
               inferno_hfsx_dest_probe.signature_byte_seen ?
               "see [INFERNO-HFSX-SIGNATURE-CONSUMER] raw_bytes" : "not observed");
    info_report("[INFERNO-HFSX-RECOGNITION] ExpectedHfsxValue: 0x4858 (\"HX\")");
    info_report("[INFERNO-HFSX-RECOGNITION] ExpectedHfsPlusValue: 0x482b (\"H+\")");

    info_report("[INFERNO-HFSX-RECOGNITION] SuccessBranchTaken: %s",
               matched != NULL && matched->hit_count > 0 ? "true" : "false (not observed)");
    info_report("[INFERNO-HFSX-RECOGNITION] FailureBranchTaken: unknown (no failure-branch "
               "hook was registered this cycle -- only entry/cmp/success/return)");
    if (ret != NULL && ret->hit_count > 0 && ret->last_snapshot_valid) {
        info_report("[INFERNO-HFSX-RECOGNITION] ProbeReturn: %d",
                   (int32_t)ret->last_snapshot.x[22]);
    } else {
        info_report("[INFERNO-HFSX-RECOGNITION] ProbeReturn: not captured");
    }
    info_report("[INFERNO-HFSX-RECOGNITION] HfsxAccepted: unknown (not inferred from "
               "Catalog/Attributes reads per explicit instruction)");
    info_report("[INFERNO-HFSX-RECOGNITION] HfsxRejected: unknown");

    info_report("[INFERNO-HFSX-RECOGNITION] StaticCandidateTranslated: %s",
               static_translated_and_executed ? "true (hit>0 implies translated)" :
               "unproven (see [INFERNO-PC-PROBE-COVERAGE])");
    info_report("[INFERNO-HFSX-RECOGNITION] StaticCandidateHelperInjected: %s",
               static_translated_and_executed ? "true (hit>0 implies injected)" :
               "unproven (see [INFERNO-PC-PROBE-COVERAGE])");
    info_report("[INFERNO-HFSX-RECOGNITION] StaticCandidateExecuted: %s",
               static_translated_and_executed ? "true" : "false");

    info_report("[INFERNO-HFSX-RECOGNITION] HookCoverageComplete: false (registration timing "
               "is proven identical to targets that DID fire, but TB-translation and helper-"
               "injection are not independently verifiable booleans in this build for a "
               "target with zero hits -- see [INFERNO-PC-PROBE-COVERAGE] for the full "
               "reasoning)");
}

/*
 * [INFERNO-HFSX-CONTROL-FLOW]: bounded report of the frame[4]/frame[5]
 * decision points this cycle's kernel-control-flow-probe targets. Static
 * candidate wording corrected per this cycle's explicit instruction: the
 * validator (0xfffffff00960c640) is "reachable later in the same caller
 * function, but not observed executing on the current runtime path" --
 * never "active" or "caller of active validator".
 */
void inferno_hfsx_control_flow_report(void)
{
    InfernoPcProbeTarget *f4_entry, *f4_check, *f4_validator;
    InfernoPcProbeTarget *f5_entry, *f5_v1, *f5_adj;

    f4_entry = inferno_pc_probe_find("frame4_entry");
    f4_check = inferno_pc_probe_find("frame4_post_second_copy_check");
    f4_validator = inferno_pc_probe_find("frame4_validator_call");
    f5_entry = inferno_pc_probe_find("frame5_entry");
    f5_v1 = inferno_pc_probe_find("frame5_validator_call1");
    f5_adj = inferno_pc_probe_find("frame5_adjacent_fn_call");

    if (f4_entry == NULL && f5_entry == NULL) {
        info_report("[INFERNO-HFSX-CONTROL-FLOW] kernel-control-flow-probe was not enabled "
                   "this run (no frame4_entry/frame5_entry targets registered)");
        return;
    }

    info_report("[INFERNO-HFSX-CONTROL-FLOW] Frame4Entered: %s",
               (f4_entry != NULL && f4_entry->hit_count > 0) ? "true" : "false");
    info_report("[INFERNO-HFSX-CONTROL-FLOW] Frame4SecondCopyCompleted: %s",
               (f4_check != NULL && f4_check->hit_count > 0) ? "true" : "false");
    if (f4_check != NULL && f4_check->hit_count > 0 && f4_check->last_snapshot_valid) {
        info_report("[INFERNO-HFSX-CONTROL-FLOW]   X20 (checked against 0x4442/0x2b48)=0x%016"
                   PRIx64, f4_check->last_snapshot.x[20]);
    }
    info_report("[INFERNO-HFSX-CONTROL-FLOW] Frame4ValidatorCallReached: %s",
               (f4_validator != NULL && f4_validator->hit_count > 0) ? "true" : "false");
    if (f4_validator != NULL && f4_validator->hit_count > 0 && f4_validator->last_snapshot_valid) {
        info_report("[INFERNO-HFSX-CONTROL-FLOW]   X0(header ptr candidate)=0x%016" PRIx64
                   " first bytes not independently re-read at this hook",
                   f4_validator->last_snapshot.x[0]);
    }
    info_report("[INFERNO-HFSX-CONTROL-FLOW] Frame4ValidatorPathSelected: %s",
               (f4_validator != NULL && f4_validator->hit_count > 0) ?
               "true (validator call site reached)" :
               (f4_check != NULL && f4_check->hit_count > 0) ?
               "unknown (post-second-copy check reached, validator call not observed -- "
               "guest either took the 0x4442/0x2b48 mismatch path or the run ended first)" :
               "unknown (second-copy check not observed)");
    info_report("[INFERNO-HFSX-CONTROL-FLOW] Frame4EarlyReturnSelected: unknown (no dedicated "
               "hook on the 0xfffffff00960df20 shared cleanup/return landing pad this cycle)");

    info_report("[INFERNO-HFSX-CONTROL-FLOW] Frame5Entered: %s",
               (f5_entry != NULL && f5_entry->hit_count > 0) ? "true" : "false");
    info_report("[INFERNO-HFSX-CONTROL-FLOW] Frame5ValidatorCall1Reached: %s",
               (f5_v1 != NULL && f5_v1->hit_count > 0) ? "true" : "false");
    info_report("[INFERNO-HFSX-CONTROL-FLOW] Frame5AdjacentFnCallReached: %s",
               (f5_adj != NULL && f5_adj->hit_count > 0) ? "true" : "false");

    info_report("[INFERNO-HFSX-CONTROL-FLOW] StaticCandidateClassification: validator "
               "reachable later in the same caller function, but not observed executing on "
               "the current runtime path");
    info_report("[INFERNO-HFSX-CONTROL-FLOW] ValidatorExecution: not observed");
    info_report("[INFERNO-HFSX-CONTROL-FLOW] ValidatorTBTranslation: unproven");
    info_report("[INFERNO-HFSX-CONTROL-FLOW] ValidatorHelperInjection: unproven");
    info_report("[INFERNO-HFSX-CONTROL-FLOW] ValidatorCallSiteReachability: statically "
               "reachable after the second-copy call, dependent on intervening control flow");
}
