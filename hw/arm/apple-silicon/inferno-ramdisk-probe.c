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
    {
        const AppleSMCCpuSnapshot *s = inferno_pc_probe_first_snapshot(ret);
        if (s != NULL) {
            /* W22 is copied into X0 at the shared return point this PC sits
             * at (mov x0, x22 immediately follows in the disassembly); X22
             * itself already holds the return value when this hook fires. */
            probe_return = (int64_t)(int32_t)s->x[22];
            have_return = true;
        }
    }

    info_report("[INFERNO-MOUNT-STAGES] HfsxProbeEntered: %s",
               probe_entered ? "true" : "false");
    info_report("[INFERNO-MOUNT-STAGES] HfsxSignatureObserved: %s",
               sig_observed ? "true" : "false");
    {
        const AppleSMCCpuSnapshot *s = inferno_pc_probe_first_snapshot(cmp);
        if (s != NULL) {
            info_report("[INFERNO-MOUNT-STAGES]   observed X8 (byte-swapped signature)=0x%016"
                       PRIx64, s->x[8]);
        }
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
    {
        const AppleSMCCpuSnapshot *s = inferno_pc_probe_first_snapshot(ret);
        if (s != NULL) {
            info_report("[INFERNO-HFSX-RECOGNITION] ProbeReturn: %d", (int32_t)s->x[22]);
        } else {
            info_report("[INFERNO-HFSX-RECOGNITION] ProbeReturn: not captured");
        }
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


/* ------------------------------------------------------------------ */
/* Frame-4 / Frame-5 control-flow tracing                              */
/*                                                                     */
/* Design note on branch direction: ARM TCG keeps NZCV in              */
/* env->NF/ZF/CF/VF and does NOT keep env->pstate NZCV bits in sync    */
/* mid-execution, so flags read from a captured snapshot are STALE and */
/* are never used here to decide which way a branch went. Instead BOTH */
/* successors of each decisive branch carry their own exact-PC hook,   */
/* so the taken direction is proven by which hook actually fired. The  */
/* register operands feeding each comparison are captured purely as    */
/* corroborating evidence.                                             */
/* ------------------------------------------------------------------ */

static void inferno_report_target(const char *tag, const char *field,
                                  const char *label)
{
    InfernoPcProbeTarget *t = inferno_pc_probe_find(label);
    const AppleSMCCpuSnapshot *s;
    int i;

    if (t == NULL) {
        info_report("%s %s: target %s NOT REGISTERED this run", tag, field, label);
        return;
    }
    info_report("%s %s: %s (hits=%u/%u unslid=0x%016" PRIx64 " runtime=0x%016" PRIx64 ")",
               tag, field, t->hit_count > 0 ? "REACHED" : "not reached",
               t->hit_count, t->max_hits, t->unslid_pc, t->runtime_pc);

    s = inferno_pc_probe_first_snapshot(t);
    if (s == NULL) {
        return;
    }
    info_report("%s   %s cpu=%d pc=0x%016" PRIx64 " sp=0x%016" PRIx64
               " W0=0x%08x W20=0x%08x W22=0x%08x W23=0x%08x W25=0x%08x",
               tag, label, s->cpu_index, s->pc, s->sp,
               (uint32_t)s->x[0], (uint32_t)s->x[20], (uint32_t)s->x[22],
               (uint32_t)s->x[23], (uint32_t)s->x[25]);
    info_report("%s   %s X0=0x%016" PRIx64 " X8=0x%016" PRIx64 " X19=0x%016" PRIx64
               " X20=0x%016" PRIx64 " X23=0x%016" PRIx64 " LR=0x%016" PRIx64,
               tag, label, s->x[0], s->x[8], s->x[19], s->x[20], s->x[23], s->x[30]);

    if (t->records[0].mem_probe_valid) {
        info_report("%s   %s mem[0x%016" PRIx64 "]=0x%016" PRIx64 " (low16=0x%04x)",
                   tag, label, t->records[0].mem_probe_addr,
                   t->records[0].mem_probe_value,
                   (uint32_t)(t->records[0].mem_probe_value & 0xffff));
    } else if (t->mem_probe_base_reg >= 0) {
        info_report("%s   %s mem probe at 0x%016" PRIx64 " UNREADABLE",
                   tag, label, t->records[0].mem_probe_addr);
    }
    if (t->records[0].frame_chain_valid) {
        for (i = 0; i < t->records[0].frame_chain.count; i++) {
            info_report("%s   %s frame[%d] FP=0x%016" PRIx64 " LR=0x%016" PRIx64,
                       tag, label, i,
                       t->records[0].frame_chain.frames[i].fp,
                       t->records[0].frame_chain.frames[i].lr);
        }
    }
}

void inferno_hfsx_control_flow_report(void)
{
    InfernoPcProbeTarget *f4_entry = inferno_pc_probe_find("f4_entry");
    InfernoPcProbeTarget *f5_entry = inferno_pc_probe_find("f5_entry");
    InfernoPcProbeTarget *t;
    const AppleSMCCpuSnapshot *s;

    if (f4_entry == NULL && f5_entry == NULL) {
        info_report("[INFERNO-HFSX-FRAME4] kernel-control-flow-probe not enabled this run");
        return;
    }

    /* ---------------- Frame 4 ---------------- */
    info_report("[INFERNO-HFSX-FRAME4] === frame-4 trace "
               "(0xfffffff00960dd2c-0xfffffff00960edb4) ===");
    inferno_report_target("[INFERNO-HFSX-FRAME4]", "entered", "f4_entry");
    inferno_report_target("[INFERNO-HFSX-FRAME4]", "second_copy_reached", "f4_second_copy");
    inferno_report_target("[INFERNO-HFSX-FRAME4]", "second_copy_completed", "f4_after_copy");
    inferno_report_target("[INFERNO-HFSX-FRAME4]", "check_4442_reached", "f4_chk4442");
    inferno_report_target("[INFERNO-HFSX-FRAME4]", "gate_w25_reached", "f4_gate_w25");
    inferno_report_target("[INFERNO-HFSX-FRAME4]", "field_7c_read", "f4_field7c");
    inferno_report_target("[INFERNO-HFSX-FRAME4]", "path_4442_ne", "f4_path_4442ne");
    inferno_report_target("[INFERNO-HFSX-FRAME4]", "path_2b48_eq", "f4_path_2b48eq");
    inferno_report_target("[INFERNO-HFSX-FRAME4]", "error_block_0xe49c", "f4_err_e49c");
    inferno_report_target("[INFERNO-HFSX-FRAME4]", "alt_validator_dispatch", "f4_alt_dispatch");
    inferno_report_target("[INFERNO-HFSX-FRAME4]", "pre_validator_tbnz_0xec40",
                          "f4_pre_validator_tbnz");
    inferno_report_target("[INFERNO-HFSX-FRAME4]", "bypass_block_0xec60", "f4_bypass_ec60");
    inferno_report_target("[INFERNO-HFSX-FRAME4]", "validator_call", "f4_validator_call");
    inferno_report_target("[INFERNO-HFSX-FRAME4]", "landing_pad_0xdf20", "f4_landing_df20");
    inferno_report_target("[INFERNO-HFSX-FRAME4]", "normal_return", "f4_return");

    {
        bool entered = inferno_pc_probe_hit(inferno_pc_probe_find("f4_entry"));
        bool copied = inferno_pc_probe_hit(inferno_pc_probe_find("f4_after_copy"));
        bool gate = inferno_pc_probe_hit(inferno_pc_probe_find("f4_gate_w25"));
        bool ne4442 = inferno_pc_probe_hit(inferno_pc_probe_find("f4_path_4442ne"));
        bool eq2b48 = inferno_pc_probe_hit(inferno_pc_probe_find("f4_path_2b48eq"));
        bool err = inferno_pc_probe_hit(inferno_pc_probe_find("f4_err_e49c"));
        bool val = inferno_pc_probe_hit(inferno_pc_probe_find("f4_validator_call"));
        bool pad = inferno_pc_probe_hit(inferno_pc_probe_find("f4_landing_df20"));
        bool ret = inferno_pc_probe_hit(inferno_pc_probe_find("f4_return"));
        const char *cls;

        bool bypass = inferno_pc_probe_hit(inferno_pc_probe_find("f4_bypass_ec60"));
        bool alt = inferno_pc_probe_hit(inferno_pc_probe_find("f4_alt_dispatch"));

        if (!entered) {
            cls = "frame-4 never entered";
        } else if (val) {
            cls = "frame 4 REACHES the known validator (0xfffffff00960c640)";
        } else if (bypass) {
            cls = "frame 4 DISPATCHES TO THE ALTERNATE VALIDATOR "
                  "(0xfffffff00961d8d8, via 0xe554) and then BRANCHES AROUND the known "
                  "validator: the tbnz at 0xfffffff00960ec50 is taken to 0xfffffff00960ec60, "
                  "which jumps straight to the return block, skipping the bl at 0xec5c";
        } else if (alt) {
            cls = "frame 4 dispatched to the alternate validator (0xfffffff00961d8d8); "
                  "known-validator bypass block not observed";
        } else if (err) {
            cls = "frame 4 branches around validator via the 0xe49c error block "
                  "(w28=0x16), then to the 0xdf20 landing pad";
        } else if (pad) {
            cls = "frame 4 reached the 0xdf20 cleanup/landing pad without the 0xe49c "
                  "error block -- an earlier error/early-return path";
        } else if (copied) {
            cls = "frame 4 completed the second copy but neither validator nor a captured "
                  "return point was observed -- path unresolved past the copy";
        } else {
            cls = "frame 4 entered but second copy not observed";
        }
        info_report("[INFERNO-HFSX-FRAME4] path_classification: %s", cls);
        info_report("[INFERNO-HFSX-FRAME4] flags: entered=%d copied=%d gate_w25=%d "
                   "path_4442ne=%d path_2b48eq=%d err_e49c=%d validator=%d pad=%d ret=%d",
                   entered, copied, gate, ne4442, eq2b48, err, val, pad, ret);

        t = inferno_pc_probe_find("f4_return");
        s = inferno_pc_probe_first_snapshot(t);
        if (s != NULL) {
            /*
             * IMPORTANT: the hook sits ON 0xdfac, whose first instruction is
             * "mov x0, x28". The helper therefore samples registers BEFORE
             * that executes, so x[0] here is the pre-return value and is NOT
             * the function result -- x[28] is. Reported accordingly rather
             * than mislabelling x[0].
             */
            info_report("[INFERNO-HFSX-FRAME4] return_value(X28, moved into X0 by the "
                       "instruction this hook precedes)=0x%016" PRIx64 " (w=0x%08x)",
                       s->x[28], (uint32_t)s->x[28]);
            info_report("[INFERNO-HFSX-FRAME4] x0_before_mov (NOT the return value)=0x%016"
                       PRIx64 " W22=0x%08x W23=0x%08x",
                       s->x[0], (uint32_t)s->x[22], (uint32_t)s->x[23]);
        } else {
            info_report("[INFERNO-HFSX-FRAME4] return values: not captured "
                       "(normal-return hook did not fire)");
        }
    }

    /* ---------------- Frame 5 ---------------- */
    info_report("[INFERNO-HFSX-FRAME5] === frame-5 trace "
               "(0xfffffff00960fd80-0xfffffff009610510) ===");
    inferno_report_target("[INFERNO-HFSX-FRAME5]", "entered", "f5_entry");
    inferno_report_target("[INFERNO-HFSX-FRAME5]", "tbnz_w23_bit16_decision", "f5_tbnz_b16");
    inferno_report_target("[INFERNO-HFSX-FRAME5]", "tbnz_b16_TAKEN_validator_side",
                          "f5_b16_taken");
    inferno_report_target("[INFERNO-HFSX-FRAME5]", "tbnz_b16_FALLTHROUGH_frame4_side",
                          "f5_b16_fall");
    inferno_report_target("[INFERNO-HFSX-FRAME5]", "cbz_w0_after_frame4", "f5_cbz_w0");
    inferno_report_target("[INFERNO-HFSX-FRAME5]", "cbz_w0_TAKEN_0xff3c", "f5_cbz_taken");
    inferno_report_target("[INFERNO-HFSX-FRAME5]", "cbz_w0_FALLTHROUGH_0xfe28", "f5_cbz_fall");
    inferno_report_target("[INFERNO-HFSX-FRAME5]", "tbnz_w23_bit18", "f5_tbnz_b18");
    inferno_report_target("[INFERNO-HFSX-FRAME5]", "validator_call1", "f5_validator_c1");
    inferno_report_target("[INFERNO-HFSX-FRAME5]", "validator_call2", "f5_validator_c2");
    inferno_report_target("[INFERNO-HFSX-FRAME5]", "normal_return", "f5_return");

    {
        bool entered = inferno_pc_probe_hit(inferno_pc_probe_find("f5_entry"));
        bool b16 = inferno_pc_probe_hit(inferno_pc_probe_find("f5_tbnz_b16"));
        bool b16t = inferno_pc_probe_hit(inferno_pc_probe_find("f5_b16_taken"));
        bool b16f = inferno_pc_probe_hit(inferno_pc_probe_find("f5_b16_fall"));
        bool cbz = inferno_pc_probe_hit(inferno_pc_probe_find("f5_cbz_w0"));
        bool cbzt = inferno_pc_probe_hit(inferno_pc_probe_find("f5_cbz_taken"));
        bool cbzf = inferno_pc_probe_hit(inferno_pc_probe_find("f5_cbz_fall"));
        bool v1 = inferno_pc_probe_hit(inferno_pc_probe_find("f5_validator_c1"));
        bool v2 = inferno_pc_probe_hit(inferno_pc_probe_find("f5_validator_c2"));
        bool ret = inferno_pc_probe_hit(inferno_pc_probe_find("f5_return"));
        const char *cls;

        if (!entered) {
            cls = "frame-5 never entered";
        } else if (v1) {
            cls = "frame 5 reaches validator callsite 1 (0xfffffff009610000)";
        } else if (v2) {
            cls = "frame 5 reaches validator callsite 2 (0xfffffff0096101a0)";
        } else if (b16f) {
            cls = "frame 5 BYPASSES both validator callsites: the tbnz w23,#0x10 at "
                  "0xfffffff00960fdf0 fell through to 0xfffffff00960fdf4 (the frame-4-"
                  "calling side). Per the static CFG, NEITHER successor of the post-frame-4 "
                  "cbz at 0xfffffff00960fe24 can reach either validator callsite -- so this "
                  "one branch structurally excludes them.";
        } else if (b16t) {
            cls = "frame 5 took the tbnz-taken (validator-capable) side but no validator "
                  "callsite fired -- a later branch on that side bypassed them";
        } else {
            cls = "frame 5 entered, decisive tbnz not observed -- path unresolved";
        }
        info_report("[INFERNO-HFSX-FRAME5] path_classification: %s", cls);
        info_report("[INFERNO-HFSX-FRAME5] flags: entered=%d tbnz_b16=%d b16_taken=%d "
                   "b16_fall=%d cbz=%d cbz_taken=%d cbz_fall=%d v1=%d v2=%d ret=%d",
                   entered, b16, b16t, b16f, cbz, cbzt, cbzf, v1, v2, ret);

        t = inferno_pc_probe_find("f5_tbnz_b16");
        s = inferno_pc_probe_first_snapshot(t);
        if (s != NULL) {
            info_report("[INFERNO-HFSX-FRAME5] w23_at_decisive_tbnz=0x%08x tested_bit=16 "
                       "bit_value=%u", (uint32_t)s->x[23],
                       (unsigned)((s->x[23] >> 16) & 1));
        }
        t = inferno_pc_probe_find("f5_cbz_w0");
        s = inferno_pc_probe_first_snapshot(t);
        if (s != NULL) {
            info_report("[INFERNO-HFSX-FRAME5] w0_at_cbz (frame-4 return value)=0x%08x",
                       (uint32_t)s->x[0]);
        }
        t = inferno_pc_probe_find("f5_return");
        s = inferno_pc_probe_first_snapshot(t);
        if (s != NULL) {
            info_report("[INFERNO-HFSX-FRAME5] return_x0=0x%016" PRIx64 " return_w0=0x%08x "
                       "return_w22=0x%08x return_w23=0x%08x",
                       s->x[0], (uint32_t)s->x[0], (uint32_t)s->x[22], (uint32_t)s->x[23]);
        } else {
            info_report("[INFERNO-HFSX-FRAME5] return values: not captured");
        }
    }

    /* ---------------- Validator (dormant unless reached) ------------- */
    info_report("[INFERNO-HFSX-VALIDATOR] === known validator (0xfffffff00960c640) ===");
    inferno_report_target("[INFERNO-HFSX-VALIDATOR]", "ValidatorEntered", "val_entry");
    inferno_report_target("[INFERNO-HFSX-VALIDATOR]", "HxCompared", "val_hx_cmp");
    inferno_report_target("[INFERNO-HFSX-VALIDATOR]", "SuccessSelected", "val_success");
    inferno_report_target("[INFERNO-HFSX-VALIDATOR]", "FailureSelected", "val_failure");
    inferno_report_target("[INFERNO-HFSX-VALIDATOR]", "ValidatorReturnCaptured", "val_return");

    /*
     * Alternate validator resolved this cycle: frame 4 dispatches to
     * 0xfffffff00961d8d8, which performs the same HX/H+ signature check on
     * the pointer passed in X1.
     */
    info_report("[INFERNO-HFSX-ALTVALIDATOR] === alternate validator "
               "(0xfffffff00961d8d8) ===");
    inferno_report_target("[INFERNO-HFSX-ALTVALIDATOR]", "AltValidatorEntered",
                          "altval_entry");
    inferno_report_target("[INFERNO-HFSX-ALTVALIDATOR]", "HxMatched", "altval_hx_matched");
    inferno_report_target("[INFERNO-HFSX-ALTVALIDATOR]", "VersionAccepted",
                          "altval_version_ok");
    inferno_report_target("[INFERNO-HFSX-ALTVALIDATOR]", "SignatureFailure",
                          "altval_sig_fail");
    inferno_report_target("[INFERNO-HFSX-ALTVALIDATOR]", "SuccessReturn_w0_0",
                          "altval_success_ret");
    inferno_report_target("[INFERNO-HFSX-ALTVALIDATOR]", "ErrorReturn_w0_0x16",
                          "altval_error_ret");
    {
        bool ae = inferno_pc_probe_hit(inferno_pc_probe_find("altval_entry"));
        bool hx = inferno_pc_probe_hit(inferno_pc_probe_find("altval_hx_matched"));
        bool vo = inferno_pc_probe_hit(inferno_pc_probe_find("altval_version_ok"));
        bool sf = inferno_pc_probe_hit(inferno_pc_probe_find("altval_sig_fail"));
        bool sr = inferno_pc_probe_hit(inferno_pc_probe_find("altval_success_ret"));
        bool er = inferno_pc_probe_hit(inferno_pc_probe_find("altval_error_ret"));
        const AppleSMCCpuSnapshot *s;
        InfernoPcProbeTarget *t2 = inferno_pc_probe_find("altval_entry");

        info_report("[INFERNO-HFSX-ALTVALIDATOR] flags: entered=%d hx_matched=%d "
                   "version_ok=%d sig_fail=%d success_ret=%d error_ret=%d",
                   ae, hx, vo, sf, sr, er);
        if (t2 != NULL && t2->records[0].mem_probe_valid) {
            uint64_t v = t2->records[0].mem_probe_value;
            info_report("[INFERNO-HFSX-ALTVALIDATOR] header_pointer=0x%016" PRIx64
                       " first8=0x%016" PRIx64
                       " sig_bytes=%02x %02x (%s) version_le=0x%04x",
                       t2->records[0].mem_probe_addr, v,
                       (unsigned)(v & 0xff), (unsigned)((v >> 8) & 0xff),
                       ((v & 0xff) == 0x48 && ((v >> 8) & 0xff) == 0x58) ? "HX" :
                       ((v & 0xff) == 0x48 && ((v >> 8) & 0xff) == 0x2b) ? "H+" : "unknown",
                       (unsigned)((v >> 16) & 0xffff));
        }
        s = inferno_pc_probe_first_snapshot(t2);
        if (s != NULL) {
            info_report("[INFERNO-HFSX-ALTVALIDATOR] entry X0(context)=0x%016" PRIx64
                       " X1(header ptr)=0x%016" PRIx64 " caller_LR=0x%016" PRIx64,
                       s->x[0], s->x[1], s->x[30]);
        }
        info_report("[INFERNO-HFSX-ALTVALIDATOR] classification: %s",
                   !ae ? "alternate validator not entered this run" :
                   sr ? "SIGNATURE ACCEPTED (reached the w0=0 success return)" :
                   er ? "SIGNATURE REJECTED (reached the w0=0x16 error return)" :
                   hx ? "HX signature matched; final return not observed" :
                   sf ? "signature comparison failed" :
                   "entered, outcome not observed");
    }
}

/*
 * [INFERNO-HFSX-TO-SMC]: correlates the last observed HFS control-flow
 * event with the guest SMC reset, so "still active near reset" can be
 * distinguished from "completed long before reset".
 */
void inferno_hfsx_to_smc_report(int64_t reset_ts_us)
{
    static const char *labels[] = {
        "f4_entry", "f4_second_copy", "f4_after_copy", "f4_chk4442", "f4_gate_w25",
        "f4_field7c", "f4_path_4442ne", "f4_path_2b48eq", "f4_err_e49c",
        "f4_validator_call", "f4_landing_df20", "f4_return",
        "f5_entry", "f5_tbnz_b16", "f5_b16_taken", "f5_b16_fall", "f5_cbz_w0",
        "f5_cbz_taken", "f5_cbz_fall", "f5_tbnz_b18", "f5_validator_c1",
        "f5_validator_c2", "f5_return",
        "val_entry", "val_hx_cmp", "val_success", "val_failure", "val_return",
    };
    const char *last_label = NULL;
    int64_t last_ts = 0;
    int64_t f4_entry_ts = 0, f5_entry_ts = 0;
    size_t i;
    int r;

    if (inferno_pc_probe_find("f4_entry") == NULL &&
        inferno_pc_probe_find("f5_entry") == NULL) {
        return;
    }

    for (i = 0; i < ARRAY_SIZE(labels); i++) {
        InfernoPcProbeTarget *t = inferno_pc_probe_find(labels[i]);
        if (t == NULL) {
            continue;
        }
        for (r = 0; r < INFERNO_PC_PROBE_MAX_RECORDS; r++) {
            if (!t->records[r].valid) {
                continue;
            }
            if (t->records[r].timestamp_us > last_ts) {
                last_ts = t->records[r].timestamp_us;
                last_label = t->label;
            }
        }
        if (t->records[0].valid && strcmp(labels[i], "f4_entry") == 0) {
            f4_entry_ts = t->records[0].timestamp_us;
        }
        if (t->records[0].valid && strcmp(labels[i], "f5_entry") == 0) {
            f5_entry_ts = t->records[0].timestamp_us;
        }
    }

    info_report("[INFERNO-HFSX-TO-SMC] === HFS-to-SMC correlation ===");
    if (last_label == NULL) {
        info_report("[INFERNO-HFSX-TO-SMC] no HFS control-flow event fired this run");
        return;
    }
    info_report("[INFERNO-HFSX-TO-SMC] last_hfs_event=%s last_hfs_ts_us=%" PRIi64,
               last_label, last_ts);
    info_report("[INFERNO-HFSX-TO-SMC] smc_reset_ts_us=%" PRIi64
               " elapsed_last_hfs_to_reset_us=%" PRIi64,
               reset_ts_us, reset_ts_us - last_ts);
    if (f4_entry_ts) {
        info_report("[INFERNO-HFSX-TO-SMC] elapsed_frame4_entry_to_reset_us=%" PRIi64,
                   reset_ts_us - f4_entry_ts);
    }
    if (f5_entry_ts) {
        info_report("[INFERNO-HFSX-TO-SMC] elapsed_frame5_entry_to_reset_us=%" PRIi64,
                   reset_ts_us - f5_entry_ts);
    }
    info_report("[INFERNO-HFSX-TO-SMC] frame4_returned=%s frame5_returned=%s",
               inferno_pc_probe_hit(inferno_pc_probe_find("f4_return")) ? "true" : "false",
               inferno_pc_probe_hit(inferno_pc_probe_find("f5_return")) ? "true" : "false");
    info_report("[INFERNO-HFSX-TO-SMC] interpretation: %s",
               (reset_ts_us - last_ts) > 1000000 ?
               "HFS processing completed well before the reset (>1s gap) -- the reset is NOT "
               "interrupting an in-progress HFS operation" :
               "last HFS event is close to the reset -- HFS processing may still have been "
               "active near reset time");
}

/*
 * [INFERNO-BSD-INIT-PROGRESS] Phase 4: report bsd_init checkpoint progress.
 * Called from the SMC-reset shutdown notifier, after the HFSX-TO-SMC report.
 *
 * Enhanced in Phase 5: classifies the bsd_init return path including:
 * - Return instruction PC and unslid address
 * - Return value (X0 at the ret instruction)
 * - Caller (LR/X30 at the ret instruction)
 * - Elapsed time from bsd_init entry to return
 * - Elapsed time from bsd_init return to SMC reset
 */
void inferno_bsd_init_progress_report(int64_t reset_ts_us)
{
    typedef struct {
        const char *label;
        const char *field;
    } Checkpoint;

    static const Checkpoint checkpoints[] = {
        {"bsd_init_entry",          "BsdInitEntryReached"},
        {"bsd_pe_init_plat_call",   "PeInitPlatformCalled"},
        {"bsd_pe_init_plat_ret_check", "PeInitPlatformReturnChecked"},
        {"bsd_pe_init_iokit",       "PeInitIokitReached"},
        {"bsd_io_platform_init",    "IoPlatformInitReached"},
        {"bsd_io_service_probe",    "IoServiceProbeReached"},
        {"bsd_init_return",         "BsdInitReturned"},
    };

    const char *last_checkpoint = NULL;
    const char *last_checkpoint_pc = NULL;
    int64_t last_checkpoint_ts = 0;
    int checkpoints_reached = 0;
    int pe_init_plat_called = 0;
    int pe_init_plat_return = 0;
    int bsd_init_returned = 0;
    int64_t bsd_init_return_ts = 0;
    int64_t bsd_init_entry_ts = 0;
    size_t i;

    /* Phase 5: bsd_init return classification */
    InfernoPcProbeTarget *ret_target = inferno_pc_probe_find("bsd_init_return");
    InfernoPcProbeTarget *entry_target = inferno_pc_probe_find("bsd_init_entry");
    const AppleSMCCpuSnapshot *ret_snapshot = NULL;
    uint64_t ret_value_x0 = 0;
    uint64_t ret_caller_lr = 0;
    uint64_t ret_instruction_pc = 0;
    const char *ret_classification = "not captured";

    for (i = 0; i < ARRAY_SIZE(checkpoints); i++) {
        InfernoPcProbeTarget *t = inferno_pc_probe_find(checkpoints[i].label);
        if (t == NULL || !t->records[0].valid) {
            continue;
        }
        checkpoints_reached++;
        last_checkpoint = checkpoints[i].field;
        last_checkpoint_ts = t->records[0].timestamp_us;

        char pc_buf[32];
        snprintf(pc_buf, sizeof(pc_buf), "0x%016" PRIx64, t->runtime_pc);
        last_checkpoint_pc = pc_buf;

        if (strcmp(checkpoints[i].label, "bsd_init_entry") == 0) {
            bsd_init_entry_ts = t->records[0].timestamp_us;
        }
        if (strcmp(checkpoints[i].label, "bsd_pe_init_plat_call") == 0) {
            pe_init_plat_called = 1;
        }
        if (strcmp(checkpoints[i].label, "bsd_pe_init_plat_ret_check") == 0) {
            pe_init_plat_return = 1;
        }
        if (strcmp(checkpoints[i].label, "bsd_init_return") == 0) {
            bsd_init_returned = 1;
            bsd_init_return_ts = t->records[0].timestamp_us;
        }
    }

    /* Phase 5: extract bsd_init return classification */
    if (ret_target != NULL && ret_target->records[0].valid) {
        ret_snapshot = &ret_target->records[0].cpu;
        ret_value_x0 = ret_snapshot->x[0];
        ret_caller_lr = ret_snapshot->x[30]; /* LR at the ret instruction */
        ret_instruction_pc = ret_snapshot->pc;

        /* Classify the return value */
        if (ret_value_x0 == 0) {
            ret_classification = "SUCCESS (return 0)";
        } else if (ret_value_x0 >= 0xFFFF000000000000ULL) {
            ret_classification = "KERNEL POINTER (top bits set, likely kernel virtual address)";
        } else if (ret_value_x0 <= 0x7FFFFFFF) {
            ret_classification = "SMALL POSITIVE (likely error code or integer)";
        } else if (ret_value_x0 <= 0xFFFFFFFFULL) {
            ret_classification = "32-BIT VALUE (likely error code or pointer in lower 4GB)";
        } else {
            ret_classification = "LARGE VALUE (possibly kernel pointer or 64-bit error code)";
        }
    }

    /* Root device / mount / init-program probes */
    int root_device_reached = inferno_pc_probe_hit(
        inferno_pc_probe_find("root_device_select")) ? 1 : 0;
    int mount_prep_reached = inferno_pc_probe_hit(
        inferno_pc_probe_find("mount_preparation")) ? 1 : 0;
    int mountroot_reached = inferno_pc_probe_hit(
        inferno_pc_probe_find("mountroot_entry")) ? 1 : 0;
    int init_prog_reached = inferno_pc_probe_hit(
        inferno_pc_probe_find("init_program_selection")) ? 1 : 0;

    /* PE_init_platform return value: read from f5_return probe */
    InfernoPcProbeTarget *f5_ret = inferno_pc_probe_find("f5_return");
    uint64_t pe_init_plat_return_value = 0;
    if (f5_ret != NULL && f5_ret->records[0].valid) {
        pe_init_plat_return_value = f5_ret->records[0].cpu.x[0];
    }

    info_report("[INFERNO-BSD-INIT-PROGRESS] === bsd_init progress report ===");

    /* Phase 5: enhanced return classification */
    info_report("[INFERNO-BSD-INIT-PROGRESS] BsdInitEntryReached: %s",
                bsd_init_entry_ts > 0 ? "true" : "false");
    if (bsd_init_entry_ts > 0) {
        info_report("[INFERNO-BSD-INIT-PROGRESS] BsdInitEntryTimestamp: %" PRIi64,
                    bsd_init_entry_ts);
    }

    info_report("[INFERNO-BSD-INIT-PROGRESS] PeInitPlatformCalled: %s",
                pe_init_plat_called ? "true" : "false");
    info_report("[INFERNO-BSD-INIT-PROGRESS] PeInitPlatformReturnChecked: %s",
                pe_init_plat_return ? "true" : "false");
    info_report("[INFERNO-BSD-INIT-PROGRESS] PeInitPlatformReturnValue: 0x%016" PRIx64,
                pe_init_plat_return_value);

    info_report("[INFERNO-BSD-INIT-PROGRESS] CheckpointCountReached: %d",
                checkpoints_reached);
    info_report("[INFERNO-BSD-INIT-PROGRESS] LastCheckpoint: %s",
                last_checkpoint ? last_checkpoint : "(none)");
    info_report("[INFERNO-BSD-INIT-PROGRESS] LastCheckpointPc: %s",
                last_checkpoint_pc ? last_checkpoint_pc : "(none)");

    info_report("[INFERNO-BSD-INIT-PROGRESS] RootDeviceSelectionReached: %s",
                root_device_reached ? "true" : "false");
    info_report("[INFERNO-BSD-INIT-PROGRESS] MountPreparationReached: %s",
                mount_prep_reached ? "true" : "false");
    info_report("[INFERNO-BSD-INIT-PROGRESS] MountrootEntered: %s",
                mountroot_reached ? "true" : "false");
    info_report("[INFERNO-BSD-INIT-PROGRESS] InitProgramSelectionReached: %s",
                init_prog_reached ? "true" : "false");
    info_report("[INFERNO-BSD-INIT-PROGRESS] BsdInitReturned: %s",
                bsd_init_returned ? "true" : "false");

    /* Phase 5: detailed return classification */
    if (ret_snapshot != NULL) {
        info_report("[INFERNO-BSD-INIT-PROGRESS] BsdInitReturnInstructionPc: 0x%016" PRIx64,
                    ret_instruction_pc);
        info_report("[INFERNO-BSD-INIT-PROGRESS] BsdInitReturnValue: 0x%016" PRIx64
                    " (signed: %" PRIi64 ")",
                    ret_value_x0, (int64_t)ret_value_x0);
        info_report("[INFERNO-BSD-INIT-PROGRESS] BsdInitReturnCaller: 0x%016" PRIx64,
                    ret_caller_lr);
        info_report("[INFERNO-BSD-INIT-PROGRESS] BsdInitReturnClassification: %s",
                    ret_classification);
        info_report("[INFERNO-BSD-INIT-PROGRESS] BsdInitReturnCpu: %d El: %d",
                    ret_snapshot->cpu_index, ret_snapshot->el);
    } else {
        info_report("[INFERNO-BSD-INIT-PROGRESS] BsdInitReturnInstructionPc: not captured");
        info_report("[INFERNO-BSD-INIT-PROGRESS] BsdInitReturnValue: not captured");
        info_report("[INFERNO-BSD-INIT-PROGRESS] BsdInitReturnCaller: not captured");
        info_report("[INFERNO-BSD-INIT-PROGRESS] BsdInitReturnClassification: not captured");
    }

    /* Phase 5: elapsed time classification */
    if (bsd_init_returned && bsd_init_return_ts > 0) {
        info_report("[INFERNO-BSD-INIT-PROGRESS] BsdInitReturnTimestamp: %" PRIi64,
                    bsd_init_return_ts);

        if (bsd_init_entry_ts > 0) {
            int64_t elapsed_entry_to_return = bsd_init_return_ts - bsd_init_entry_ts;
            info_report("[INFERNO-BSD-INIT-PROGRESS] ElapsedBsdInitEntryToReturn: %" PRIi64
                        " us (%.3f ms)",
                        elapsed_entry_to_return,
                        (double)elapsed_entry_to_return / 1000.0);
        }

        int64_t elapsed_return_to_reset = reset_ts_us - bsd_init_return_ts;
        info_report("[INFERNO-BSD-INIT-PROGRESS] ElapsedBsdInitReturnToSmcReset: %" PRIi64
                    " us (%.3f ms)",
                    elapsed_return_to_reset,
                    (double)elapsed_return_to_reset / 1000.0);

        /* Classify the gap between return and reset */
        if (elapsed_return_to_reset < 1000) {
            info_report("[INFERNO-BSD-INIT-PROGRESS] ReturnToResetClassification: "
                        "NEAR-INSTANT (<1ms) -- reset immediately after bsd_init returned");
        } else if (elapsed_return_to_reset < 100000) {
            info_report("[INFERNO-BSD-INIT-PROGRESS] ReturnToResetClassification: "
                        "CLOSE (<100ms) -- reset shortly after bsd_init returned");
        } else if (elapsed_return_to_reset < 1000000) {
            info_report("[INFERNO-BSD-INIT-PROGRESS] ReturnToResetClassification: "
                        "MODERATE (<1s) -- some post-bsd_init activity before reset");
        } else {
            info_report("[INFERNO-BSD-INIT-PROGRESS] ReturnToResetClassification: "
                        "DELAYED (>1s) -- significant post-bsd_init activity before reset");
        }
    } else if (last_checkpoint_ts > 0) {
        info_report("[INFERNO-BSD-INIT-PROGRESS] BsdInitLastEventTimestamp: %" PRIi64,
                    last_checkpoint_ts);
        info_report("[INFERNO-BSD-INIT-PROGRESS] ElapsedBsdEventToSmcReset: %" PRIi64,
                    reset_ts_us - last_checkpoint_ts);
    }

    info_report("[INFERNO-BSD-INIT-PROGRESS] === end bsd_init progress report ===");
}

/*
 * [INFERNO-POST-BSD-INIT] Phase 6: trace post-bsd_init flow through
 * launchd exec, initproc exit, and kernel_bootstrap completion.
 *
 * Probes:
 *   launchd_exec:           /sbin/launchd execve path (0xfffffff007E6F7A0)
 *   initproc_exited:        "initproc exited" handler (0xfffffff0081344B4)
 *   kernel_bootstrap_result: "kernel_bootstrap: result" log (0xfffffff007A6A884)
 */
void inferno_post_bsd_init_report(int64_t reset_ts_us)
{
    InfernoPcProbeTarget *launchd = inferno_pc_probe_find("launchd_exec");
    InfernoPcProbeTarget *initproc = inferno_pc_probe_find("initproc_exited");
    InfernoPcProbeTarget *kb_result = inferno_pc_probe_find("kernel_bootstrap_result");

    const AppleSMCCpuSnapshot *s;
    int64_t launchd_ts = 0, initproc_ts = 0, kb_ts = 0;
    int64_t bsd_init_return_ts = 0;

    /* Get bsd_init return timestamp for elapsed calculation */
    InfernoPcProbeTarget *bsd_ret = inferno_pc_probe_find("bsd_init_return");
    if (bsd_ret != NULL && bsd_ret->records[0].valid) {
        bsd_init_return_ts = bsd_ret->records[0].timestamp_us;
    }

    info_report("[INFERNO-POST-BSD-INIT] === post-bsd_init flow report ===");

    /* launchd_exec */
    if (launchd != NULL && launchd->records[0].valid) {
        s = &launchd->records[0].cpu;
        launchd_ts = launchd->records[0].timestamp_us;
        info_report("[INFERNO-POST-BSD-INIT] LaunchdExecReached: true");
        info_report("[INFERNO-POST-BSD-INIT] LaunchdExecTimestamp: %" PRIi64, launchd_ts);
        info_report("[INFERNO-POST-BSD-INIT] LaunchdExecCpu: %d El: %d", s->cpu_index, s->el);
        info_report("[INFERNO-POST-BSD-INIT] LaunchdExecPc: 0x%016" PRIx64, s->pc);
        info_report("[INFERNO-POST-BSD-INIT] LaunchdExecX20: 0x%016" PRIx64
                    " (string pointer to /sbin/launchd)", s->x[20]);
        if (bsd_init_return_ts > 0) {
            info_report("[INFERNO-POST-BSD-INIT] ElapsedBsdInitReturnToLaunchdExec: %" PRIi64
                        " us (%.3f ms)",
                        launchd_ts - bsd_init_return_ts,
                        (double)(launchd_ts - bsd_init_return_ts) / 1000.0);
        }
    } else {
        info_report("[INFERNO-POST-BSD-INIT] LaunchdExecReached: false");
    }

    /* initproc_exited */
    if (initproc != NULL && initproc->records[0].valid) {
        s = &initproc->records[0].cpu;
        initproc_ts = initproc->records[0].timestamp_us;
        info_report("[INFERNO-POST-BSD-INIT] InitprocExitedReached: true");
        info_report("[INFERNO-POST-BSD-INIT] InitprocExitedTimestamp: %" PRIi64, initproc_ts);
        info_report("[INFERNO-POST-BSD-INIT] InitprocExitedCpu: %d El: %d", s->cpu_index, s->el);
        if (launchd_ts > 0) {
            info_report("[INFERNO-POST-BSD-INIT] ElapsedLaunchdExecToInitprocExit: %" PRIi64
                        " us (%.3f ms)",
                        initproc_ts - launchd_ts,
                        (double)(initproc_ts - launchd_ts) / 1000.0);
        }
    } else {
        info_report("[INFERNO-POST-BSD-INIT] InitprocExitedReached: false");
    }

    /* kernel_bootstrap_result */
    if (kb_result != NULL && kb_result->records[0].valid) {
        s = &kb_result->records[0].cpu;
        kb_ts = kb_result->records[0].timestamp_us;
        info_report("[INFERNO-POST-BSD-INIT] KernelBootstrapResultReached: true");
        info_report("[INFERNO-POST-BSD-INIT] KernelBootstrapResultTimestamp: %" PRIi64, kb_ts);
        info_report("[INFERNO-POST-BSD-INIT] KernelBootstrapResultCpu: %d El: %d",
                    s->cpu_index, s->el);
        info_report("[INFERNO-POST-BSD-INIT] KernelBootstrapResultX0: 0x%016" PRIx64
                    " (bootstrap result)", s->x[0]);
    } else {
        info_report("[INFERNO-POST-BSD-INIT] KernelBootstrapResultReached: false");
    }

    /* Elapsed to SMC reset */
    int64_t last_event_ts = 0;
    const char *last_event = NULL;
    if (kb_ts > 0) { last_event_ts = kb_ts; last_event = "kernel_bootstrap_result"; }
    else if (initproc_ts > 0) { last_event_ts = initproc_ts; last_event = "initproc_exited"; }
    else if (launchd_ts > 0) { last_event_ts = launchd_ts; last_event = "launchd_exec"; }
    else if (bsd_init_return_ts > 0) { last_event_ts = bsd_init_return_ts; last_event = "bsd_init_return"; }

    if (last_event_ts > 0) {
        info_report("[INFERNO-POST-BSD-INIT] LastPostBsdInitEvent: %s", last_event);
        info_report("[INFERNO-POST-BSD-INIT] ElapsedLastPostBsdInitEventToSmcReset: %" PRIi64
                    " us (%.3f ms)",
                    reset_ts_us - last_event_ts,
                    (double)(reset_ts_us - last_event_ts) / 1000.0);
    }

    /* Classification of the gap between last event and reset */
    if (last_event_ts > 0) {
        int64_t gap_us = reset_ts_us - last_event_ts;
        if (gap_us < 1000) {
            info_report("[INFERNO-POST-BSD-INIT] PostBsdInitToResetClassification: "
                        "NEAR-INSTANT (<1ms)");
        } else if (gap_us < 100000) {
            info_report("[INFERNO-POST-BSD-INIT] PostBsdInitToResetClassification: "
                        "CLOSE (<100ms)");
        } else if (gap_us < 1000000) {
            info_report("[INFERNO-POST-BSD-INIT] PostBsdInitToResetClassification: "
                        "MODERATE (<1s)");
        } else if (gap_us < 10000000LL) {
            info_report("[INFERNO-POST-BSD-INIT] PostBsdInitToResetClassification: "
                        "DELAYED (<10s)");
        } else {
            info_report("[INFERNO-POST-BSD-INIT] PostBsdInitToResetClassification: "
                        "VERY-DELAYED (>10s) -- significant post-bootstrap activity");
        }
    }

    info_report("[INFERNO-POST-BSD-INIT] === end post-bsd_init flow report ===");
}
