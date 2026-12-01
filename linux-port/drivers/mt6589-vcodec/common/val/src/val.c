// SPDX-License-Identifier: GPL-2.0
/*
 * Modern replacement for the vendor VAL event/time helpers.  The old source
 * allocated wait queues behind ABI structures and used do_gettimeofday().
 * The port keeps all synchronization in videocodec_kernel_driver.c instead.
 */
#include <linux/types.h>

int b8k_vcodec_val_port_marker(void)
{
	return 0;
}
