#ifndef Z52_PCNNP_ADDRS_H
#define Z52_PCNNP_ADDRS_H

#include <stdint.h>

/*
 * Nikon Z5 II C1.20 PCNNP AI Subject Detection and CEVA-XM6 CDNN
 * post-processing addresses.
 *
 * Stock image: local/unpacked_z52/eg2270_0120i0.bi
 *
 * Ten PCNNP v2.01 model blobs are loaded into NPU DRAM by
 * 0x40C9B680 via DMA 0x40CABFB8 and cache clean 0x40D30C4C.
 *
 * The CEVA-XM6 AI ELF at 0x417998E0 is loaded by 0x40C92E64.
 * XM6 virtual addresses are translated using MMU slot 0x60.
 */

/* PCNNP model descriptor and status tables. */
#define FW_PCNNP_TABLE_VA           0x0A02813840ULL
#define FW_PCNNP_TABLE_STRIDE       0x18u
#define FW_PCNNP_STATUS_VA          0x0A02813930ULL
#define FW_PCNNP_STATUS_STRIDE      0x14u
#define FW_PCNNP_SLOT_COUNT         10u
#define FW_PCNNP_LOADER_STEP_VA     0x0A02FBD820ULL
#define FW_PCNNP_LOADER_STEP_DONE   15u

/* Runtime NPU Normal-NC DRAM pool pointers & verified NC bounds (L2[0..11] AttrIndx=4). */
#define FW_PCNNP_NPU_BASE_PTR_VA    0x0A02FBD798ULL
#define FW_PCNNP_NPU_CFG_PTR_VA     0x0A02FBD818ULL
#define FW_PCNNP_NPU_CFG_SUBOFF_OFF 0x80u
#define FW_PCNNP_NPU_NC_WIN_LO      0x0A00000000ULL
#define FW_PCNNP_NPU_NC_WIN_HI      0x0A01800000ULL

/* IPU service callback slot (reloaded on every wait_flg loop @ 0x40C00288) & stock fn. */
#define FW_IPU_SVC_CB_SLOT_VA       0x0A02FBAA58ULL
#define FW_IPU_SVC_FN_VA            0x40C9A300ULL

/* IPU service & driver queues/pools (verified on Z5 II C1.20 ROM). */
#define FW_IPU_Q_SVC_0_VA           0x0A02FBAA80ULL
#define FW_IPU_Q_SVC_1_VA           0x0A02FBAA98ULL
#define FW_IPU_Q_SVC_2_VA           0x0A02FBAAB0ULL
#define FW_IPU_SVC_FREE_HEAD_VA     0x0A02FBAAC8ULL
#define FW_IPU_SVC_NODE_BASE_VA     0x0A02FBAAE0ULL
#define FW_IPU_SVC_NODE_STRIDE      0x48u
#define FW_IPU_SVC_NODE_COUNT       16u
#define FW_IPU_Q_DRV_0_VA           0x0A02DAF0E0ULL
#define FW_IPU_Q_DRV_ACT_VA         0x0A02DAEFC0ULL
#define FW_IPU_Q_DRV_2_VA           0x0A02DAEFA8ULL
#define FW_IPU_IRQ_RD_VA            0x0A02DAEFD8ULL
#define FW_IPU_IRQ_WR_VA            0x0A02DAEFDCULL
#define FW_IPU_DRV_FREE_HEAD_VA     0x0A02DAF0F8ULL
#define FW_IPU_DRV_NODE_BASE_VA     0x0A02DAF110ULL
#define FW_IPU_DRV_NODE_STRIDE      0x38u
#define FW_IPU_DRV_NODE_COUNT       128u
#define FW_IPU_DRV_FREE_MIN         126u
#define FW_IPU_DRV_NODE_CMD_OFF     28u
#define FW_IPU_DRV_NODE_LEN_OFF     40u
#define FW_IPU_DRV_NODE_ASSOC_OFF   48u
#define FW_IPU_BOOT_CMD             5u
#define FW_IPU_BOOT_LEN             0xA8u

/* C1.20 descriptor endpoints in slot order. Never follow a mutable RAM
 * descriptor unless both endpoints match the signed-off ROM extent. */
static inline int fw_pcnnp_rom_matches(uint32_t slot, uint64_t start, uint64_t end) {
    static const uint32_t bounds[FW_PCNNP_SLOT_COUNT][2] = {
        {0x42040000u, 0x42180000u}, {0x421B0000u, 0x421E0000u},
        {0x421E0000u, 0x42230000u}, {0x42230000u, 0x42350000u},
        {0x424D0000u, 0x425F0000u}, {0x42770000u, 0x42870000u},
        {0x42870000u, 0x428A0000u}, {0x428A0000u, 0x428D0000u},
        {0x42350000u, 0x424D0000u}, {0x425F0000u, 0x42770000u},
    };
    return slot < FW_PCNNP_SLOT_COUNT && start == bounds[slot][0] && end == bounds[slot][1];
}

/* Verified C1.20 EXPEED 7 model IDs from FW_PCNNP_STATUS_VA (0x0A02813930). */
static inline uint32_t fw_pcnnp_slot_model_id(uint32_t slot) {
    static const uint16_t ids[FW_PCNNP_SLOT_COUNT] = {
        700u, 710u, 720u, 740u, 750u, 760u, 1100u, 1104u, 744u, 754u,
    };
    return slot < FW_PCNNP_SLOT_COUNT ? (uint32_t)ids[slot] : 0u;
}

static inline int fw_pcnnp_model_id_to_slot(uint32_t model_id) {
    if (model_id == 0u) return -1;
    for (uint32_t s = 0u; s < FW_PCNNP_SLOT_COUNT; ++s) {
        if (fw_pcnnp_slot_model_id(s) == model_id) return (int)s;
    }
    return -1;
}

/* PCNNP v2.01 binary header constants. */
#define FW_PCNNP_MAGIC_LO           0x4E4E4350u
#define FW_PCNNP_MAGIC_HI           0x00000050u
#define FW_PCNNP_HDR_SIZE           0x48u
#define FW_PCNNP_VERSION            0x0201u
/* Z8 Bird 744 Z8M1 container signature (verified unique to C1.20 Slot 8 / ID 744). */
#define FW_PCNNP_Z8_BIRD744_PAYLOAD 0x178E2Eu
#define FW_PCNNP_Z8_BIRD744_HDR_END 0xB0u

/* CEVA-XM6 AI ELF and VA-to-DRAM translation table. */
#define FW_XM6_ELF_AI_ROM_VA        0x417998E0ULL
#define FW_XM6_MMU_TBL_VA           0x0A02814940ULL
#define FW_XM6_MMU_SLOT_EXT         0x60u
#define FW_XM6_MMU_ENTRY_STRIDE     0x18u
#define FW_XM6_DRAM_WIN_LO          0x0A01800000ULL
#define FW_XM6_DRAM_WIN_HI          0x0A02800000ULL

/* ELF2_AI .data.external and .data.external.clone (0x4F9B8 B each).
 * XM6 crt0 (__init_data_sections) saves .data.external -> .data.external.clone
 * on first boot (count == 0) and restores clone -> .data.external on every
 * subsequent XM6 restart (e.g. Photo <-> Video switch without ELF reload). */
#define FW_XM6_DATA_EXT_VA          0x421F0000u
#define FW_XM6_DATA_EXT_CLONE_VA    0x42243A80u
#define FW_XM6_DATA_EXT_BYTES       0x4F9B8u
#define FW_XM6_CLONE_DELTA          (FW_XM6_DATA_EXT_CLONE_VA - FW_XM6_DATA_EXT_VA)

/* Animal and Bird detection tables. */
#define FW_XM6_ANIMAL_EFF_TH_VA     0x421F17A8u
#define FW_XM6_ANIMAL_EFF_TH_CNT    10u
#define FW_XM6_ANIMAL_REF_TH_VA     0x421F17BCu
#define FW_XM6_ANIMAL_REF_TH_CNT    10u
#define FW_XM6_ANIMAL_THRESH_VA     0x421F17D0u
#define FW_XM6_ANIMAL_THRESH_CNT    3u
#define FW_XM6_ANIMAL_TBL_BYTES     52u

/* Vehicle and Airplane detection tables. */
#define FW_XM6_VEHICLE_EFF_TH_VA    0x421FD388u
#define FW_XM6_VEHICLE_EFF_TH_CNT   8u
#define FW_XM6_VEHICLE_REF_TH_VA    0x421FD398u
#define FW_XM6_VEHICLE_REF_TH_CNT   8u
#define FW_XM6_VEHICLE_THRESH_VA    0x421FD3A8u
#define FW_XM6_VEHICLE_THRESH_CNT   3u
#define FW_XM6_VEHICLE_TBL_BYTES    44u

#endif /* Z52_PCNNP_ADDRS_H */
