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
#define FW_PCNNP_SLOT_COUNT         10u
#define FW_PCNNP_LOADER_STEP_VA     0x0A02FBD820ULL
#define FW_PCNNP_LOADER_STEP_DONE   15u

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

/* PCNNP v2.01 binary header constants. */
#define FW_PCNNP_MAGIC_LO           0x4E4E4350u
#define FW_PCNNP_MAGIC_HI           0x00000050u
#define FW_PCNNP_HDR_SIZE           0x48u
#define FW_PCNNP_VERSION            0x0201u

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
