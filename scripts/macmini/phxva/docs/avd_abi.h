#pragma once
#include <stdint.h>
#include <stddef.h>

/*
 * AppleGVA <-> AMDRadeonVADriver2 (PhxVADriver) ABI
 * Reconstructed from Tahoe 26.7.3 (25G342) x86_64h AMDRadeonVADriver2 symbols.
 * Verified byte-for-byte against AvdCapability::initDriverCapability & setupStaticCoreFunctions.
 */

typedef struct AVD_DriverCreate AVD_DriverCreate;
typedef struct AVD_DriverContextInit AVD_DriverContextInit;
typedef struct AVD_DriverContextDelete AVD_DriverContextDelete;
typedef struct AVD_DriverBitstreamBufferRequirementInfo AVD_DriverBitstreamBufferRequirementInfo;
typedef struct AVD_DriverBitstreamBufferPoolInfo AVD_DriverBitstreamBufferPoolInfo;
typedef struct AVD_DriverBufferRequirementInfo AVD_DriverBufferRequirementInfo;
typedef struct AVD_DriverBufferPoolInfo AVD_DriverBufferPoolInfo;
typedef struct AVD_CmdList AVD_CmdList;
typedef struct AVD_RefConList AVD_RefConList;
typedef struct AVD_QueryList AVD_QueryList;
typedef struct AVD_ContextParamList AVD_ContextParamList;
typedef struct AVD_DriverParamList AVD_DriverParamList;

/* 8-byte format descriptor */
typedef struct AVD_BufferFormat {
    uint32_t fourcc;    /* 'rawb'=0x72617762, 'NV12'=0x4e563132, 'x420'=0x78343230, '420f'=0x34323066, 'xf20'=0x78663230 */
    uint32_t flags;     /* 1 */
} AVD_BufferFormat;

/* 0x98-byte engine descriptor (at AvdCapability + 0xd0, +0x168, ...) */
typedef struct AVD_EngineInfo {
    uint32_t hw_id;       /* +0x00: 4="vcn0 engine", 1="graphics engine" */
    char     name[0x84];  /* +0x04 */
    uint64_t bandwidth;   /* +0x88 */
    uint32_t busy_pct;    /* +0x90: 0..100 */
    uint32_t pad94;       /* +0x94 */
} AVD_EngineInfo;

/* 0x438-byte function capability descriptor */
typedef struct AVD_FunctionInfo {
    uint32_t         func_id;        /* +0x000: 0x01=Dec, 0x02=PP, 0x10=CSC, 0x20=Enc */
    uint32_t         pad004;         /* +0x004 */
    uint64_t         sub_id;         /* +0x008: codec/profile mask */
    uint32_t         hw_id;          /* +0x010: 4=vcn0, 1=graphics */
    uint32_t         pad014;         /* +0x014 */
    uint64_t         bandwidth_max;  /* +0x018 */
    uint64_t         bandwidth_avail;/* +0x020 */
    uint32_t         num_in_formats; /* +0x028 */
    AVD_BufferFormat in_fmts[64];    /* +0x02c (0x200 bytes) */
    uint32_t         num_out_formats;/* +0x22c */
    AVD_BufferFormat out_fmts[64];   /* +0x230 (0x200 bytes) */
    struct AVD_FunctionInfo *buddy;  /* +0x430 */
} AVD_FunctionInfo;

/* Header pointed to by out_info->capability_ptr (AvdCapability + 0x08) */
typedef struct AVD_CapabilityHeader {
    uint32_t          num_engines;   /* +0x00 */
    uint32_t          pad04;         /* +0x04 */
    AVD_EngineInfo  **engines;       /* +0x08 */
    uint32_t          num_functions; /* +0x10 */
    uint32_t          pad14;         /* +0x14 */
    AVD_FunctionInfo**functions;     /* +0x18 */
} AVD_CapabilityHeader;

/* arg3 passed to AVD_CreateAVDAccelerator (0x128 bytes zeroed by AppleGVA) */
typedef struct AVD_AcceleratorInfo {
    uint32_t              renderer_id;     /* +0x00: 0x01020002 (AMD) */
    uint32_t              reserved_04;     /* +0x04: 0 */
    AVD_CapabilityHeader *capability_ptr;  /* +0x08 */
    uint64_t              version;         /* +0x10: 1 */
    uint32_t              reserved_18;     /* +0x18: 0 */
    char                  driver_name[16]; /* +0x1c: "ATIAVDVADriver " */
} AVD_AcceleratorInfo;

/* 0x88-byte object returned via *out_accel in AVD_CreateAVDAccelerator */
typedef struct AVDAccelerator {
    void *private_ctx;                                                                                   /* +0x00 */
    int (*CreateDriver)(void **driver, AVD_DriverCreate *create);                                        /* +0x08 */
    int (*DeleteDriver)(void *driver);                                                                   /* +0x10 */
    int (*CreateContexts)(void *driver, AVD_DriverContextInit *init);                                    /* +0x18 */
    int (*DeleteContexts)(void *driver, AVD_DriverContextDelete *del);                                   /* +0x20 */
    int (*GetBitstreamBufferInfo)(void *driver, AVD_DriverBitstreamBufferRequirementInfo *info);         /* +0x28 */
    int (*AllocateBitstreamBufferPool)(void *driver, AVD_DriverBitstreamBufferPoolInfo *pool);           /* +0x30 */
    int (*FreeBitstreamBufferPool)(void *driver, uint32_t pool_id);                                      /* +0x38 */
    int (*GetPixelBufferInfo)(void *driver, AVD_DriverBufferRequirementInfo *info);                      /* +0x40 */
    int (*AllocatePixelBufferPool)(void *driver, AVD_DriverBufferPoolInfo *pool);                        /* +0x48 */
    int (*FreePixelBufferPool)(void *driver, uint32_t pool_id);                                          /* +0x50 */
    int (*ScheduleAVDCommands)(void *driver, AVD_CmdList *cmds, AVD_RefConList *refcons);                /* +0x58 */
    int (*QueryAVDCommandStatus)(void *driver, AVD_QueryList *query);                                    /* +0x60 */
    int (*SetContextParameter)(void *driver, AVD_ContextParamList *params);                              /* +0x68 */
    int (*GetContextParameter)(void *driver, AVD_ContextParamList *params);                              /* +0x70 */
    int (*SetDriverParameter)(void *driver, AVD_DriverParamList *params);                                /* +0x78 */
    int (*GetDriverParameter)(void *driver, AVD_DriverParamList *params);                                /* +0x80 */
} AVDAccelerator;

int AVD_CreateAVDAccelerator(AVDAccelerator **out_accel, const void *arg2, AVD_AcceleratorInfo *out_info);
int AVD_DestroyAVDAccelerator(AVDAccelerator *accel);
