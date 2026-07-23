/*
 * Bounded RAMDisk read-probe -- registration/state and shutdown report.
 *
 * See include/hw/arm/apple-silicon/inferno-ramdisk-probe.h for the design
 * rationale. The runtime-side load helper that fires on each instrumented
 * guest load lives in target/arm/tcg/inferno-ramdisk-probe-helper.c, since
 * it needs CPUARMState and guest-memory access.
 */

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "hw/arm/apple-silicon/inferno-ramdisk-probe.h"

InfernoRamdiskProbeState inferno_ramdisk_probe;

void inferno_ramdisk_probe_set_gate(bool enabled)
{
    inferno_ramdisk_probe.gate_enabled = enabled;
    if (enabled) {
        info_report("[INFERNO-RAMDISK-PROBE] gate: enabled (ramdisk-read-probe=on)");
    }
}

void inferno_ramdisk_probe_register(uint64_t base, uint64_t size, uint32_t max_events)
{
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

void inferno_ramdisk_probe_report(void)
{
    int i;

    if (!inferno_ramdisk_probe.gate_enabled) {
        return;
    }

    info_report("[INFERNO-RAMDISK-PROBE] === unique guest-PC report ===");
    info_report("[INFERNO-RAMDISK-PROBE] matching events: %u/%u",
               inferno_ramdisk_probe.event_count, inferno_ramdisk_probe.max_events);
    info_report("[INFERNO-RAMDISK-PROBE] unique PCs tracked: %d/%d",
               inferno_ramdisk_probe.unique_pc_count, INFERNO_RAMDISK_PROBE_MAX_UNIQUE_PCS);

    for (i = 0; i < inferno_ramdisk_probe.unique_pc_count; i++) {
        InfernoRamdiskProbePc *p = &inferno_ramdisk_probe.unique_pcs[i];
        info_report("[INFERNO-RAMDISK-PROBE]   runtime_pc=0x%016" PRIx64
                   " hit_count=%u first_offset=0x%" PRIx64 " access_sizes_seen_mask=0x%x",
                   p->runtime_pc, p->hit_count, p->first_offset, p->access_sizes_seen);
    }
    info_report("[INFERNO-RAMDISK-PROBE] === end unique guest-PC report ===");
}
