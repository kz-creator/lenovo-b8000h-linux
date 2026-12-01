// SPDX-License-Identifier: GPL-2.0
/*
 * The MT6589 vendor file stored hybrid-MPEG4 encoder contexts and a coherent
 * allocation list here.  Stage 1 is decoder-only; coherent allocations are
 * owned per open file by the main driver, so no exported legacy globals remain.
 */
#include "../../../b8k_vcodec.h"

bool b8k_vcodec_is_decoder(u32 type)
{
	switch (type) {
	case VAL_DRIVER_TYPE_MP4_DEC:
	case VAL_DRIVER_TYPE_H264_DEC:
	case VAL_DRIVER_TYPE_RV9_DEC:
	case VAL_DRIVER_TYPE_MP1_MP2_DEC:
	case VAL_DRIVER_TYPE_H264_DEC_MAIN:
	case VAL_DRIVER_TYPE_H264_DEC_MAIN_CABAC:
	case VAL_DRIVER_TYPE_VP8_DEC:
	case VAL_DRIVER_TYPE_MP2_DEC:
	case VAL_DRIVER_TYPE_VC1_ADV_DEC:
	case VAL_DRIVER_TYPE_VC1_DEC:
		return true;
	default:
		return false;
	}
}
