/*
 * Apple T8030 SoC (iPhone 11).
 *
 * Copyright (c) 2023-2026 Visual Ehrmanntraut (VisualEhrmanntraut).
 * Copyright (c) 2023-2026 Christian Inci (chris-pcguy).
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Affero General Public License for more details.
 *
 * You should have received a copy of the GNU Affero General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#ifndef HW_ARM_APPLE_SILICON_T8030_H
#define HW_ARM_APPLE_SILICON_T8030_H

#include "qemu/osdep.h"
#include "exec/hwaddr.h"
#include "hw/arm/apple-silicon/a13.h"
#include "hw/arm/apple-silicon/boot.h"
#include "hw/boards.h"
#include "hw/sysbus.h"
#include "hw/usb/tcp-usb.h"
#include "system/kvm.h"

#define TYPE_APPLE_T8030 MACHINE_TYPE_NAME("t8030")

#define APPLE_T8030(obj) \
    OBJECT_CHECK(AppleT8030MachineState, (obj), TYPE_APPLE_T8030)

typedef enum {
    BOOT_STAGE_RAMDISK_ARGUMENT_PARSED = 0,
    BOOT_STAGE_MD0_INITIALIZED,
    BOOT_STAGE_FIRST_RAMDISK_READ,
    BOOT_STAGE_HFSX_HEADER_READ,
    BOOT_STAGE_HFSX_RECOGNIZED,
    BOOT_STAGE_MOUNTROOT_ENTERED,
    BOOT_STAGE_ROOT_MOUNT_SUCCEEDED,
    BOOT_STAGE_LAUNCHD_LOOKUP_ATTEMPTED,
    BOOT_STAGE_LAUNCHD_EXEC_ATTEMPTED,
    BOOT_STAGE_PID1_CREATED,
    BOOT_STAGE_PID1_FIRST_INSTRUCTION,
    BOOT_STAGE_RESTORED_UPDATE_LOOKUP_ATTEMPTED,
    BOOT_STAGE_RESTORED_UPDATE_EXEC_ATTEMPTED,
    BOOT_STAGE_RESTORED_UPDATE_STARTED,
    BOOT_STAGE_RESTORED_UPDATE_MAIN_REACHED,
    BOOT_STAGE_HOST_TRIGGER_WAIT_ENTERED,
    BOOT_STAGE_HOST_TRIGGER_TIMEOUT_CONFIGURED,
    BOOT_STAGE_HOST_TRIGGER_TIMEOUT_EXPIRED,
    BOOT_STAGE_RESTORE_RETRY_PATH_ENTERED,
    BOOT_STAGE_RESTORE_SHUTDOWN_PATH_ENTERED,
    BOOT_STAGE_SMC_REST_REQUESTED,
    BOOT_STAGE_COUNT,
} BootStageId;

/*
 * [INFERNO-PC-PROBE-PROFILE] Selects which disjoint probe target set
 * t8030_load_kernelcache() registers. Replaces the single combined
 * kernel-control-flow-probe flag -- see the switch in
 * t8030_load_kernelcache() for what each profile registers.
 */
typedef enum {
    INFERNO_CONTROL_FLOW_PROFILE_NONE = 0,
    INFERNO_CONTROL_FLOW_PROFILE_LAUNCHD,
    INFERNO_CONTROL_FLOW_PROFILE_RESTORED_UPDATE,
    INFERNO_CONTROL_FLOW_PROFILE_RESET_ATTRIBUTION,
} InfernoControlFlowProfile;

typedef struct BootStageRecord {
    bool reached;
    int64_t timestamp_ns;
    int cpu;
    uint64_t pc;
    int pid;
    uint64_t arg;
    int return_code;
    const char *evidence_source;
} BootStageRecord;

typedef struct AppleBootStageState {
    BootStageRecord stages[BOOT_STAGE_COUNT];
    int highest_stage_reached;
} AppleBootStageState;

void apple_boot_stage_reached(AppleBootStageState *state, BootStageId stage,
                               int cpu, uint64_t pc, int pid,
                               uint64_t arg, int return_code,
                               const char *evidence);
void apple_boot_stage_report(const AppleBootStageState *state);

typedef struct {
    MachineClass parent;
} AppleT8030MachineClass;

typedef struct {
    MachineState parent;

    hwaddr armio_base;
    hwaddr armio_size;
    unsigned long dram_size;
    AppleA13State *cpus[A13_MAX_CPU];
    AppleA13Cluster clusters[A13_MAX_CLUSTER];
    SysBusDevice *aic;
    MachoHeader64 *kernel;
    AppleDTNode *device_tree;
    uint8_t *trustcache;
    char *securerom;
    gsize securerom_size;
    AppleBootInfo boot_info;
    AppleVideoArgs video_args;
    char *trustcache_filename;
    char *ticket_filename;
    char *sep_rom_filename;
    char *sep_fw_filename;
    char *securerom_filename;
    uint32_t sio_protocol;
    uint32_t build_version;
    uint64_t ecid;
    Notifier init_done_notifier;
    hwaddr panic_base;
    hwaddr panic_size;
    uint8_t pmgr_reg[0x100000];
    MemoryRegion amcc;
    uint8_t amcc_reg[0x100000];
    bool kaslr_off;
    bool force_dfu;
    bool ramdisk_read_probe;
    bool hfsx_destination_load_probe;
    InfernoControlFlowProfile control_flow_profile;
    uint32_t board_id;
    uint32_t chip_revision;
    USBTCPRemoteConnType usb_conn_type;
    char *usb_conn_addr;
    uint16_t usb_conn_port;
    char *model_number;
    char *region_info;
    char *config_number;
    char *serial_number;
    char *mlb_serial_number;
    char *regulatory_model;
    uint32_t disp_width;
    uint32_t disp_height;
    AppleBootStageState boot_stages;
} AppleT8030MachineState;

#endif /* HW_ARM_APPLE_SILICON_T8030_H */
