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
