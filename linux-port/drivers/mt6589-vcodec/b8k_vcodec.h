/* SPDX-License-Identifier: GPL-2.0 */
#ifndef B8K_VCODEC_H
#define B8K_VCODEC_H

#include <linux/ioctl.h>
#include <linux/types.h>

/* 32-bit MT6589 userspace ABI.  Keep fields and command encoding unchanged. */
#define VCODEC_THREAD_MAX_NUM 16
#define IRQ_STATUS_MAX_NUM 16

enum val_driver_type {
	VAL_DRIVER_TYPE_NONE = 0,
	VAL_DRIVER_TYPE_MP4_ENC = 1,
	VAL_DRIVER_TYPE_MP4_DEC = 2,
	VAL_DRIVER_TYPE_H263_ENC = 3,
	VAL_DRIVER_TYPE_H263_DEC = 4,
	VAL_DRIVER_TYPE_H264_ENC = 5,
	VAL_DRIVER_TYPE_H264_DEC = 6,
	VAL_DRIVER_TYPE_SORENSON_SPARK_DEC = 7,
	VAL_DRIVER_TYPE_VC1_SP_DEC = 8,
	VAL_DRIVER_TYPE_RV9_DEC = 9,
	VAL_DRIVER_TYPE_MP1_MP2_DEC = 10,
	VAL_DRIVER_TYPE_XVID_DEC = 11,
	VAL_DRIVER_TYPE_DIVX4_DIVX5_DEC = 12,
	VAL_DRIVER_TYPE_VC1_MP_WMV9_DEC = 13,
	VAL_DRIVER_TYPE_RV8_DEC = 14,
	VAL_DRIVER_TYPE_WMV7_DEC = 15,
	VAL_DRIVER_TYPE_WMV8_DEC = 16,
	VAL_DRIVER_TYPE_AVS_DEC = 17,
	VAL_DRIVER_TYPE_DIVX_3_11_DEC = 18,
	VAL_DRIVER_TYPE_H264_DEC_MAIN = 19,
	VAL_DRIVER_TYPE_H264_DEC_MAIN_CABAC = 20,
	VAL_DRIVER_TYPE_VP8_DEC = 21,
	VAL_DRIVER_TYPE_VP8_ENC = 22,
	VAL_DRIVER_TYPE_MP2_DEC = 23,
	VAL_DRIVER_TYPE_VC1_ADV_DEC = 24,
	VAL_DRIVER_TYPE_VC1_DEC = 25,
};

struct val_memory {
	u32 eMemType;
	u32 u4MemSize;
	u32 pvMemVa;
	u32 pvMemPa;
	u32 eAlignment;
	u32 pvAlignMemVa;
	u32 pvAlignMemPa;
	u32 eMemCodec;
	u32 pvReserved;
	u32 u4ReservedSize;
};

struct val_hw_lock {
	u32 pvHandle;
	u32 u4HandleSize;
	u32 pvLock;
	u32 u4TimeoutMs;
	u32 pvReserved;
	u32 u4ReservedSize;
	u32 eDriverType;
};

struct val_isr {
	u32 pvHandle;
	u32 u4HandleSize;
	u32 eDriverType;
	u32 pvIsrFunction;
	u32 pvReserved;
	u32 u4ReservedSize;
	u32 u4TimeoutMs;
	u32 u4IrqStatusNum;
	u32 u4IrqStatus[IRQ_STATUS_MAX_NUM];
};

struct val_thread_id {
	u32 u4VCodecThreadNum;
	u32 u4VCodecThreadID[VCODEC_THREAD_MAX_NUM];
};

struct val_oal_hw_register {
	u32 u4HWIsCompleted;
	u32 u4HWIsTimeout;
	u32 u4NumOfRegister;
	u32 pHWStatus;
};

struct val_cpu_loading_info {
	u64 cpu_idle_time;
	u64 thread_cpu_time;
	u64 sched_clock_value;
	u32 inst_count;
};

struct val_core_loading {
	s32 CPUid;
	s32 Loading;
};

struct val_cpu_opp_limit {
	s32 limited_freq;
	s32 limited_cpu;
	s32 enable;
};

#define MFV_IOC_MAGIC 'M'
#define MFV_TEST_CMD                  _IO(MFV_IOC_MAGIC, 0x00)
#define MFV_INIT_CMD                  _IO(MFV_IOC_MAGIC, 0x01)
#define MFV_DEINIT_CMD                _IO(MFV_IOC_MAGIC, 0x02)
#define VCODEC_WAITISR                _IOW(MFV_IOC_MAGIC, 0x0b, void *)
#define VCODEC_LOCKHW                 _IOW(MFV_IOC_MAGIC, 0x0d, void *)
#define VCODEC_PMEM_FLUSH             _IOW(MFV_IOC_MAGIC, 0x10, void *)
#define VCODEC_PMEM_CLEAN             _IOW(MFV_IOC_MAGIC, 0x11, void *)
#define VCODEC_INC_SYSRAM_USER        _IOW(MFV_IOC_MAGIC, 0x13, void *)
#define VCODEC_DEC_SYSRAM_USER        _IOW(MFV_IOC_MAGIC, 0x14, void *)
#define VCODEC_INC_ENC_EMI_USER       _IOW(MFV_IOC_MAGIC, 0x15, void *)
#define VCODEC_DEC_ENC_EMI_USER       _IOW(MFV_IOC_MAGIC, 0x16, void *)
#define VCODEC_INC_DEC_EMI_USER       _IOW(MFV_IOC_MAGIC, 0x17, void *)
#define VCODEC_DEC_DEC_EMI_USER       _IOW(MFV_IOC_MAGIC, 0x18, void *)
#define VCODEC_INITHWLOCK             _IOW(MFV_IOC_MAGIC, 0x20, void *)
#define VCODEC_DEINITHWLOCK           _IOW(MFV_IOC_MAGIC, 0x21, void *)
#define VCODEC_ALLOC_NON_CACHE_BUFFER _IOW(MFV_IOC_MAGIC, 0x22, void *)
#define VCODEC_FREE_NON_CACHE_BUFFER  _IOW(MFV_IOC_MAGIC, 0x23, void *)
#define VCODEC_SET_THREAD_ID          _IOW(MFV_IOC_MAGIC, 0x24, void *)
#define VCODEC_SET_SYSRAM_INFO        _IOW(MFV_IOC_MAGIC, 0x25, void *)
#define VCODEC_GET_SYSRAM_INFO        _IOW(MFV_IOC_MAGIC, 0x26, void *)
#define VCODEC_INC_PWR_USER           _IOW(MFV_IOC_MAGIC, 0x27, void *)
#define VCODEC_DEC_PWR_USER           _IOW(MFV_IOC_MAGIC, 0x28, void *)
#define VCODEC_GET_CPU_LOADING_INFO   _IOW(MFV_IOC_MAGIC, 0x29, void *)
#define VCODEC_GET_CORE_LOADING       _IOW(MFV_IOC_MAGIC, 0x30, void *)
#define VCODEC_GET_CORE_NUMBER        _IOW(MFV_IOC_MAGIC, 0x31, void *)
#define VCODEC_SET_CPU_OPP_LIMIT      _IOW(MFV_IOC_MAGIC, 0x32, void *)
#define VCODEC_UNLOCKHW               _IOW(MFV_IOC_MAGIC, 0x33, void *)
#define VCODEC_MB                     _IOW(MFV_IOC_MAGIC, 0x34, void *)
/* Port extensions (not in the vendor ABI): output frames the CPU has to read quickly live in cacheable memory.  The
 * decoder writes them straight to DRAM; before the CPU reads a frame the stale cache lines are dropped with SYNC_FOR_CPU. */
#define VCODEC_ALLOC_CACHED_BUFFER    _IOW(MFV_IOC_MAGIC, 0x40, void *)	/* same struct as ALLOC_NON_CACHE_BUFFER, freed with FREE_NON_CACHE_BUFFER */
#define VCODEC_SYNC_CACHED_FOR_CPU    _IOW(MFV_IOC_MAGIC, 0x41, void *)	/* val_memory: pvMemPa (any address inside the buffer) */

bool b8k_vcodec_is_decoder(u32 type);

#endif
