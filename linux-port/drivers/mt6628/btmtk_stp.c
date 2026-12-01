// SPDX-License-Identifier: GPL-2.0
/* MT6628 HCI over the shared WMT UART/STP transport. */
#include <linux/firmware.h>
#include <linux/hex.h>
#include <linux/module.h>
#include <linux/workqueue.h>
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci_core.h>
#include "mt6628.h"
#include "bt-h4.h"
#include "btmtk-init.h"

static bool full_init;
module_param(full_init, bool, 0400);
MODULE_PARM_DESC(full_init, "Experimental stock HAL init with public MT6628 defaults");

static char *bdaddr;
module_param(bdaddr, charp, 0400);
MODULE_PARM_DESC(bdaddr, "Private BD address: 12 hex digits, display order");

struct btmtk_stp {
	struct hci_dev *hdev;
	struct sk_buff_head txq;
	struct work_struct tx_work;
	struct mt6628_h4 rx;
	bool running;
	bool failed;
	bdaddr_t address;
};

static struct btmtk_stp *bt;

static void btmtk_receive(void *context, const u8 *data, size_t len)
{
	struct btmtk_stp *b = context;
	struct sk_buff *skb;
	int ret;

	if (!READ_ONCE(b->running) || READ_ONCE(b->failed))
		return;
	b->hdev->stat.byte_rx += len;
	while (len--) {
		ret = mt6628_h4_byte(&b->rx, *data++);
		if (ret < 0) {
			b->hdev->stat.err_rx++;
			WRITE_ONCE(b->failed, true);
			bt_dev_err(b->hdev, "Malformed H4 stream; close/open required");
			return;
		}
		if (!ret)
			continue;
		skb = bt_skb_alloc(b->rx.need - 1, GFP_ATOMIC);
		if (!skb) {
			b->hdev->stat.err_rx++;
			continue;
		}
		hci_skb_pkt_type(skb) = b->rx.data[0];
		skb_put_data(skb, b->rx.data + 1, b->rx.need - 1);
		hci_recv_frame(b->hdev, skb);
	}
}

static void btmtk_tx_work(struct work_struct *work)
{
	struct btmtk_stp *b = container_of(work, struct btmtk_stp, tx_work);
	struct sk_buff *skb;
	int ret;

	while ((skb = skb_dequeue(&b->txq))) {
		if (!READ_ONCE(b->running) || READ_ONCE(b->failed)) {
			kfree_skb(skb);
			continue;
		}
		ret = mt6628_wmt_bt_send(skb->data, skb->len);
		if (ret) {
			b->hdev->stat.err_tx++;
			WRITE_ONCE(b->failed, true);
			bt_dev_err(b->hdev, "STP send failed (%d); no automatic chip reset", ret);
		} else {
			b->hdev->stat.byte_tx += skb->len;
		}
		kfree_skb(skb);
	}
}

static int btmtk_open(struct hci_dev *hdev)
{
	struct btmtk_stp *b = hci_get_drvdata(hdev);
	int ret;

	memset(&b->rx, 0, sizeof(b->rx));
	WRITE_ONCE(b->failed, false);
	WRITE_ONCE(b->running, true);
	ret = mt6628_wmt_bt_register(btmtk_receive, b);
	if (ret)
		goto fail;
	ret = mt6628_wmt_bt_on();
	if (!ret)
		return 0;
	mt6628_wmt_bt_unregister(b);
fail:
	WRITE_ONCE(b->running, false);
	return ret;
}

static int btmtk_flush(struct hci_dev *hdev)
{
	struct btmtk_stp *b = hci_get_drvdata(hdev);

	cancel_work_sync(&b->tx_work);
	skb_queue_purge(&b->txq);
	return 0;
}

static int btmtk_close(struct hci_dev *hdev)
{
	struct btmtk_stp *b = hci_get_drvdata(hdev);
	int ret;

	WRITE_ONCE(b->running, false);
	btmtk_flush(hdev);
	mt6628_wmt_bt_unregister(b);
	ret = mt6628_wmt_bt_off();
	if (ret)
		bt_dev_err(hdev, "BT off unconfirmed (%d); shared power retained", ret);
	memset(&b->rx, 0, sizeof(b->rx));
	return ret;
}

static int btmtk_send(struct hci_dev *hdev, struct sk_buff *skb)
{
	struct btmtk_stp *b = hci_get_drvdata(hdev);
	u8 type = hci_skb_pkt_type(skb);

	if (!READ_ONCE(b->running))
		return -ENETDOWN;
	if (READ_ONCE(b->failed))
		return -EIO;
	if (type != HCI_COMMAND_PKT && type != HCI_ACLDATA_PKT &&
	    type != HCI_SCODATA_PKT)
		return -EINVAL;
	if (skb_queue_len(&b->txq) >= 64)
		return -ENOBUFS;
	if (skb_cow_head(skb, 1))
		return -ENOMEM;
	*(u8 *)skb_push(skb, 1) = type;
	if (type == HCI_COMMAND_PKT)
		hdev->stat.cmd_tx++;
	else if (type == HCI_ACLDATA_PKT)
		hdev->stat.acl_tx++;
	else
		hdev->stat.sco_tx++;
	skb_queue_tail(&b->txq, skb);
	schedule_work(&b->tx_work);
	return 0;
}

static int btmtk_address(struct btmtk_stp *b)
{
	const struct firmware *fw = NULL;
	const char *text = bdaddr;
	u8 bytes[6];
	size_t len;
	int ret, i;

	if (text) {
		len = strlen(text);
	} else {
		ret = request_firmware_direct(&fw, "mt6628_bdaddr", &b->hdev->dev);
		if (ret) {
			bt_dev_err(b->hdev, "Supply bdaddr=12hex or firmware mt6628_bdaddr");
			return ret;
		}
		text = (const char *)fw->data;
		len = fw->size;
		if (len == 13 && text[12] == '\n')
			len--;
	}
	ret = -EINVAL;
	if (len != 12 || hex2bin(bytes, text, 6))
		goto out;
	if (!memchr_inv(bytes, 0, 6) || !memchr_inv(bytes, 0xff, 6))
		goto out;
	for (i = 0; i < 6; i++)
		b->address.b[i] = bytes[5 - i];
	ret = 0;
out:
	release_firmware(fw);
	return ret;
}

static int btmtk_command_status(struct hci_dev *hdev, u16 opcode,
				unsigned int len, const void *data)
{
	struct sk_buff *skb;
	int ret;

	skb = __hci_cmd_sync(hdev, opcode, len, data, HCI_INIT_TIMEOUT);
	if (IS_ERR(skb))
		return PTR_ERR(skb);
	ret = skb->len == 1 ? (skb->data[0] ? -EIO : 0) : -EPROTO;
	if (ret)
		bt_dev_err(hdev, "Init opcode %04x: response length %u, status %d",
			   opcode, skb->len, skb->len ? skb->data[0] : -1);
	kfree_skb(skb);
	return ret;
}

static int btmtk_set_bdaddr(struct hci_dev *hdev, const bdaddr_t *address)
{
	/* Stock libbluetooth_mtk.so: 0xfc1a, six bytes in HCI byte order. */
	return btmtk_command_status(hdev, 0xfc1a, 6, address);
}

static int btmtk_setup(struct hci_dev *hdev)
{
	struct btmtk_stp *b = hci_get_drvdata(hdev);
	struct sk_buff *skb;
	int ret;
	unsigned int i;

	ret = btmtk_address(b);
	if (ret)
		return ret;
	ret = btmtk_command_status(hdev, HCI_OP_RESET, 0, NULL);
	if (ret)
		return ret;
	skb = __hci_cmd_sync(hdev, HCI_OP_READ_LOCAL_VERSION, 0, NULL, HCI_INIT_TIMEOUT);
	if (IS_ERR(skb))
		return PTR_ERR(skb);
	ret = skb->len == sizeof(struct hci_rp_read_local_version) && !skb->data[0] ?
		0 : -EPROTO;
	kfree_skb(skb);
	if (ret)
		return ret;
	ret = btmtk_set_bdaddr(hdev, &b->address);
	if (ret || !full_init)
		return ret;
	for (i = 0; i < ARRAY_SIZE(btmtk_init_commands); i++) {
		const struct btmtk_init_command *cmd = &btmtk_init_commands[i];

		ret = btmtk_command_status(hdev, cmd->opcode, cmd->len, cmd->data);
		if (ret)
			return ret;
	}
	bt_dev_info(hdev, "Stock MT6628 init with public defaults completed");
	return 0;
}

static int __init btmtk_init(void)
{
	struct hci_dev *hdev;
	int ret;

	bt = kzalloc(sizeof(*bt), GFP_KERNEL);
	if (!bt)
		return -ENOMEM;
	hdev = hci_alloc_dev();
	if (!hdev) {
		kfree(bt);
		return -ENOMEM;
	}
	bt->hdev = hdev;
	skb_queue_head_init(&bt->txq);
	INIT_WORK(&bt->tx_work, btmtk_tx_work);
	hci_set_drvdata(hdev, bt);
	hdev->bus = HCI_UART;
	hdev->open = btmtk_open;
	hdev->close = btmtk_close;
	hdev->flush = btmtk_flush;
	hdev->send = btmtk_send;
	hdev->setup = btmtk_setup;
	hdev->set_bdaddr = btmtk_set_bdaddr;
	hci_set_quirk(hdev, HCI_QUIRK_NON_PERSISTENT_SETUP);
	/* The MT6628 reports extended feature pages up to 2 but answers a page 2 read with status
	 * 0x30 (found on the tablet 2026-10-07, hcimon.py); without this quirk init fails and
	 * hci0 never becomes available to bluetoothd. */
	hci_set_quirk(hdev, HCI_QUIRK_BROKEN_LOCAL_EXT_FEATURES_PAGE_2);
	ret = hci_register_dev(hdev);
	if (ret) {
		hci_free_dev(hdev);
		kfree(bt);
	}
	return ret;
}

static void __exit btmtk_exit(void)
{
	hci_unregister_dev(bt->hdev);
	WRITE_ONCE(bt->running, false);
	btmtk_flush(bt->hdev);
	mt6628_wmt_bt_unregister(bt);
	hci_free_dev(bt->hdev);
	kfree(bt);
}
module_init(btmtk_init);
module_exit(btmtk_exit);
MODULE_DESCRIPTION("MT6628 Bluetooth HCI over WMT/STP (experimental)");
MODULE_LICENSE("GPL");
MODULE_FIRMWARE("mt6628_bdaddr");
