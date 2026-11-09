/* SPDX-License-Identifier: Apache-2.0
 *
 * Linux remoteproc mailbox protocol (TI k3_r5 driver): answer the shutdown
 * request so "echo stop > /sys/class/remoteproc/.../state" works, and echo
 * pings.  Without the ack the TI driver refuses to stop the core and the only
 * way out is a board reboot.
 *
 * Mailbox queues follow the Linux mbox-mcu-r5-0 node: the A53 sends on
 * queue 1 and receives on queue 0, so this core receives on 1 ("rx") and
 * sends on 0 ("tx").
 */
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/drivers/mbox.h>
#include <zephyr/sys/printk.h>
#include <zephyr/irq.h>

#define RP_MBOX_READY        0xFFFFFF00U
#define RP_MBOX_ECHO_REQUEST 0xFFFFFF03U
#define RP_MBOX_ECHO_REPLY   0xFFFFFF04U
#define RP_MBOX_SHUTDOWN     0xFFFFFF14U
#define RP_MBOX_SHUTDOWN_ACK 0xFFFFFF15U

static const struct mbox_dt_spec rx = MBOX_DT_SPEC_GET(DT_CHOSEN(zephyr_ipc), rx);
static const struct mbox_dt_spec tx = MBOX_DT_SPEC_GET(DT_CHOSEN(zephyr_ipc), tx);
static K_SEM_DEFINE(shutdown_sem, 0, 1);

static void reply(uint32_t value)
{
	struct mbox_msg msg = { .data = &value, .size = sizeof(value) };

	(void)mbox_send_dt(&tx, &msg);
}

static void rproc_mbox_cb(const struct device *dev, mbox_channel_id_t ch, void *user_data,
			  struct mbox_msg *msg)
{
	uint32_t value = 0;

	if (msg == NULL || msg->data == NULL || msg->size < sizeof(value)) {
		return;
	}
	memcpy(&value, msg->data, sizeof(value));

	switch (value) {
	case RP_MBOX_ECHO_REQUEST:
		reply(RP_MBOX_ECHO_REPLY);
		break;
	case RP_MBOX_SHUTDOWN:
		/* Ack and halt from a thread, not here: leaving the ISR lets the
		 * VIM retire this interrupt, so the next firmware instance does not
		 * inherit an "active" IRQ that blocks everything else.
		 */
		k_sem_give(&shutdown_sem);
		break;
	default:
		/* vring kicks etc. are not used in this configuration */
		break;
	}
}

static void shutdown_thread(void *a, void *b, void *c)
{
	k_sem_take(&shutdown_sem, K_FOREVER);
	printk("rproc: shutdown requested by Linux, halting\n");
	(void)irq_lock();
	reply(RP_MBOX_SHUTDOWN_ACK);
	for (;;) {
		__asm__ volatile("wfi");
	}
}

K_THREAD_DEFINE(rproc_shutdown_tid, 1024, shutdown_thread, NULL, NULL, NULL,
		K_HIGHEST_THREAD_PRIO, 0, 0);

static int rproc_mbox_init(void)
{
	int rc = mbox_register_callback_dt(&rx, rproc_mbox_cb, NULL);

	if (rc == 0) {
		rc = mbox_set_enabled_dt(&rx, true);
	}
	if (rc != 0) {
		printk("rproc: mailbox setup failed (%d)\n", rc);
		return rc;
	}
	reply(RP_MBOX_READY);
	return 0;
}

SYS_INIT(rproc_mbox_init, POST_KERNEL, 60);
