// SPDX-License-Identifier: GPL-2.0
/*
 * Replacement for pmem_user_v2p_video().  Walking userspace page tables from
 * an ioctl is not valid in current kernels.  Decoder ownership is keyed by
 * (tgid, userspace handle), and DMA addresses come only from dma_alloc_coherent.
 */
#include <linux/types.h>

u32 b8k_vcodec_legacy_pmem_removed(u32 user_va)
{
	return user_va;
}
