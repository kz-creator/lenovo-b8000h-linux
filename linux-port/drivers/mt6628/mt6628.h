/* SPDX-License-Identifier: GPL-2.0 */
/*
 * MT6628 glue shared by the WMT and WLAN modules.
 *
 * Hardware constants are taken from Lenovo's GPL kernel release.  This file
 * deliberately contains no Android private API.
 */
#ifndef _B8000_MT6628_H
#define _B8000_MT6628_H

#include <linux/types.h>

int mt6628_wmt_wifi_on(void);
void mt6628_wmt_wifi_off(void);

/* RX runs under a spinlock: callback must not sleep or call WMT APIs.
 * Unregister synchronizes with the last callback. One BT consumer only. */
typedef void (*mt6628_bt_rx_t)(void *context, const u8 *data, size_t len);
int mt6628_wmt_bt_register(mt6628_bt_rx_t receive, void *context);
void mt6628_wmt_bt_unregister(void *context);
int mt6628_wmt_bt_on(void);
int mt6628_wmt_bt_off(void);
int mt6628_wmt_bt_send(const u8 *data, size_t len);

#endif
