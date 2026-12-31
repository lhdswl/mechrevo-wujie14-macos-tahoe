/*
 * avd_abi.h — AppleGVA <-> NinpiaVADriver macOS Tahoe 26.7.3 binary plugin interface.
 * SPDX-License-Identifier: MIT
 */
#pragma once
#include <stdint.h>
#include <stddef.h>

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

typedef struct AVD_BufferFormat {
    uint32_t fourcc;
    uint32_t flags;
} AVD_BufferFormat;

typedef struct AVD_EngineInfo {
    uint32_t hw_id;
    char     name[0x84];
    uint64_t bandwidth;
    uint32_t busy_pct;
    uint32_t pad94;
} AVD_EngineInfo;

typedef struct AVD_FunctionInfo {
    uint32_t         func_id;
    uint32_t         pad004;
    uint64_t         sub_id;
    uint32_t         hw_id;
    uint32_t         pad014;
    uint64_t         bandwidth_max;
    uint64_t         bandwidth_avail;
    uint32_t         num_in_formats;
    AVD_BufferFormat in_fmts[64];
    uint32_t         num_out_formats;
    AVD_BufferFormat out_fmts[64];
    struct AVD_FunctionInfo *buddy;
} AVD_FunctionInfo;

typedef struct AVD_CapabilityHeader {
    uint32_t           num_engines;
    uint32_t           pad04;
    AVD_EngineInfo   **engines;
    uint32_t           num_functions;
    uint32_t           pad14;
    AVD_FunctionInfo **functions;
} AVD_CapabilityHeader;

typedef struct AVD_AcceleratorInfo {
    uint32_t              renderer_id;
    uint32_t              reserved_04;
    AVD_CapabilityHeader *capability_ptr;
    uint64_t              version;
    uint32_t              reserved_18;
    char                  driver_name[16];
} AVD_AcceleratorInfo;

typedef struct AVDAccelerator {
    void *private_ctx;
    int (*CreateDriver)(void **driver, AVD_DriverCreate *create);
    int (*DeleteDriver)(void *driver);
    int (*CreateContexts)(void *driver, AVD_DriverContextInit *init);
    int (*DeleteContexts)(void *driver, AVD_DriverContextDelete *del);
    int (*GetBitstreamBufferInfo)(void *driver, AVD_DriverBitstreamBufferRequirementInfo *info);
    int (*AllocateBitstreamBufferPool)(void *driver, AVD_DriverBitstreamBufferPoolInfo *pool);
    int (*FreeBitstreamBufferPool)(void *driver, uint32_t pool_id);
    int (*GetPixelBufferInfo)(void *driver, AVD_DriverBufferRequirementInfo *info);
    int (*AllocatePixelBufferPool)(void *driver, AVD_DriverBufferPoolInfo *pool);
    int (*FreePixelBufferPool)(void *driver, uint32_t pool_id);
    int (*ScheduleAVDCommands)(void *driver, AVD_CmdList *cmds, AVD_RefConList *refcons);
    int (*QueryAVDCommandStatus)(void *driver, AVD_QueryList *query);
    int (*SetContextParameter)(void *driver, AVD_ContextParamList *params);
    int (*GetContextParameter)(void *driver, AVD_ContextParamList *params);
    int (*SetDriverParameter)(void *driver, AVD_DriverParamList *params);
    int (*GetDriverParameter)(void *driver, AVD_DriverParamList *params);
} AVDAccelerator;

int AVD_CreateAVDAccelerator(AVDAccelerator **out_accel, const void *arg2, AVD_AcceleratorInfo *out_info);
int AVD_DestroyAVDAccelerator(AVDAccelerator *accel);
