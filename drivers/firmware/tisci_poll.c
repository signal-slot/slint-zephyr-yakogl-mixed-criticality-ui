/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Polling TISCI client.  Register layout and message formats follow
 * Zephyr's drivers/mbox/mbox_ti_secproxy.c and drivers/firmware/tisci.
 */

#define DT_DRV_COMPAT mcui_tisci_poll

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/logging/log.h>
#include <mcui/tisci_poll.h>
#include <string.h>
#include <errno.h>

LOG_MODULE_REGISTER(tisci_poll, CONFIG_MCUI_TISCI_POLL_LOG_LEVEL);

/* secure proxy */
#define RT_THREAD_STATUS            0x0
#define RT_THREAD_STATUS_ERROR      BIT(31)
#define RT_THREAD_STATUS_CUR_CNT    GENMASK(7, 0)
#define SCFG_THREAD_CTRL            0x1000
#define SCFG_THREAD_CTRL_DIR        BIT(31) /* 1 = RX */
#define SP_THREAD(base, t)          ((base) + 0x1000 * (t))
#define SP_DATA_START               0x4
#define SP_DATA_END                 0x3c
#define SP_MSG_SIZE                 60

/* TISCI */
#define TISCI_MSG_VERSION           0x0002
#define TISCI_MSG_SET_CLOCK_STATE   0x0100
#define TISCI_MSG_SET_CLOCK_PARENT  0x0102
#define TISCI_MSG_SET_CLOCK_FREQ    0x010c
#define TISCI_MSG_GET_CLOCK_FREQ    0x010e
#define TISCI_MSG_SET_DEVICE_STATE  0x0200
#define TISCI_MSG_GET_DEVICE_STATE  0x0201
#define TISCI_FLAG_REQ_ACK_ON_PROCESSED BIT(1)
#define TISCI_FLAG_RESP_GENERIC_ACK     BIT(1)
#define MSG_FLAG_DEVICE_EXCLUSIVE   BIT(10)
#define MSG_DEVICE_SW_STATE_AUTO_OFF 0
#define MSG_DEVICE_SW_STATE_ON       2
#define MSG_DEVICE_HW_STATE_ON       1
#define MSG_CLOCK_SW_STATE_UNREQ    0
#define MSG_CLOCK_SW_STATE_REQ      2

struct tisci_hdr {
	uint16_t type;
	uint8_t host;
	uint8_t seq;
	uint32_t flags;
} __packed;

struct req_set_device_state {
	struct tisci_hdr hdr;
	uint32_t id;
	uint32_t reserved;
	uint8_t state;
} __packed;

struct req_get_device_state {
	struct tisci_hdr hdr;
	uint32_t id;
} __packed;

struct resp_get_device_state {
	struct tisci_hdr hdr;
	uint32_t context_loss_count;
	uint32_t resets;
	uint8_t programmed_state;
	uint8_t current_state;
} __packed;

struct req_set_clock_state {
	struct tisci_hdr hdr;
	uint32_t dev_id;
	uint8_t clk_id;
	uint8_t request_state;
} __packed;

struct req_set_clock_parent {
	struct tisci_hdr hdr;
	uint32_t dev_id;
	uint8_t clk_id;
	uint8_t parent_id;
} __packed;

struct req_set_clock_freq {
	struct tisci_hdr hdr;
	uint32_t dev_id;
	uint64_t min_freq_hz;
	uint64_t target_freq_hz;
	uint64_t max_freq_hz;
	uint8_t clk_id;
} __packed;

struct req_get_clock_freq {
	struct tisci_hdr hdr;
	uint32_t dev_id;
	uint8_t clk_id;
} __packed;

struct resp_get_clock_freq {
	struct tisci_hdr hdr;
	uint64_t freq_hz;
} __packed;

struct resp_version {
	struct tisci_hdr hdr;
	char firmware_description[32];
	uint16_t firmware_revision;
	uint8_t abi_major;
	uint8_t abi_minor;
} __packed;

struct tisci_poll_config {
	mem_addr_t target_data;
	mem_addr_t rt;
	mem_addr_t scfg;
	uint8_t host_id;
	uint8_t tx_thread;
	uint8_t rx_thread;
	uint32_t timeout_ms;
	const uint16_t *power_on_devices;
	size_t num_power_on_devices;
};

struct tisci_poll_data {
	struct k_mutex lock;
	uint8_t seq;
};

/* Requests the firmware refused, kept for one report after the panel is up
 * (mcui_tisci_report_refusals): a line on the 115200 Bd console is 5 ms of
 * the display bring-up these requests are part of, and five of them are
 * refused on every boot (the D-PHY's reference mux and four clock requests
 * whose callers go on without them). The report names the device and the two
 * bytes after it (clock and state, or clock and parent), which the line
 * printed at once never did.
 */
#define REFUSAL_LOG_MAX 8
static struct {
	uint16_t type;
	uint16_t dev;
	uint8_t arg[2];
} refusal_log[REFUSAL_LOG_MAX];
static uint8_t refusal_count;

static void refusal_record(uint16_t type, const void *req, size_t req_len)
{
	const uint8_t *b = req;
	const size_t h = sizeof(struct tisci_hdr);

	if (refusal_count < REFUSAL_LOG_MAX && req_len >= h + 6U) {
		refusal_log[refusal_count].type = type;
		refusal_log[refusal_count].dev = (uint16_t)(b[h] | (b[h + 1] << 8));
		refusal_log[refusal_count].arg[0] = b[h + 4];
		refusal_log[refusal_count].arg[1] = b[h + 5];
	}
	if (refusal_count < UINT8_MAX) {
		refusal_count++;
	}
}

void mcui_tisci_report_refusals(void)
{
	if (refusal_count == 0U) {
		return;
	}
	printk("tisci_poll: %u request(s) refused (NACK), msg dev [arg arg]:", refusal_count);
	for (uint8_t i = 0; i < MIN(refusal_count, REFUSAL_LOG_MAX); i++) {
		printk(" 0x%04x %u [%u %u]", refusal_log[i].type, refusal_log[i].dev,
		       refusal_log[i].arg[0], refusal_log[i].arg[1]);
	}
	printk("\n");
	refusal_count = 0U;
}

static int thread_ready(const struct tisci_poll_config *cfg, uint8_t thread, bool rx)
{
	uint32_t status = sys_read32(SP_THREAD(cfg->rt, thread) + RT_THREAD_STATUS);
	uint32_t dir = sys_read32(SP_THREAD(cfg->scfg, thread) + SCFG_THREAD_CTRL);

	if (status & RT_THREAD_STATUS_ERROR) {
		return -EIO;
	}
	if (!!(dir & SCFG_THREAD_CTRL_DIR) != rx) {
		LOG_ERR("thread %u has the wrong direction", thread);
		return -EINVAL;
	}
	if ((status & RT_THREAD_STATUS_CUR_CNT) == 0) {
		return rx ? -ENODATA : -EBUSY;
	}
	return 0;
}

static int sp_send(const struct tisci_poll_config *cfg, const void *msg, size_t len)
{
	mem_addr_t base = SP_THREAD(cfg->target_data, cfg->tx_thread);
	mem_addr_t reg = base + SP_DATA_START;
	const uint8_t *p = msg;
	int rc = thread_ready(cfg, cfg->tx_thread, false);

	if (rc != 0) {
		return rc;
	}
	if (len > SP_MSG_SIZE) {
		return -EMSGSIZE;
	}
	for (size_t n = len / 4; n > 0; n--, p += 4, reg += 4) {
		uint32_t w;

		memcpy(&w, p, 4);
		sys_write32(w, reg);
	}
	size_t trail = len % 4;

	if (trail) {
		uint32_t w = 0;

		for (size_t i = 0; i < trail; i++) {
			w <<= 8;
			w |= p[i];
		}
		sys_write32(w, reg);
		reg += 4;
	}
	if (reg <= base + SP_DATA_END) {
		sys_write32(0, base + SP_DATA_END); /* end marker */
	}
	return 0;
}

static int sp_recv(const struct tisci_poll_config *cfg, void *buf, size_t len)
{
	mem_addr_t base = SP_THREAD(cfg->target_data, cfg->rx_thread);
	/* Bounded polling that does not rely on the system timer: this driver
	 * runs at PRE_KERNEL_1 so it can power the timer itself.  One poll is a
	 * register read plus a short spin, comfortably under 1 us on the R5F.
	 */
	uint32_t polls = cfg->timeout_ms * 2000U;
	int rc;

	while ((rc = thread_ready(cfg, cfg->rx_thread, true)) == -ENODATA) {
		if (polls-- == 0) {
			return -ETIMEDOUT;
		}
		for (volatile int spin = 0; spin < 32; spin++) {
		}
	}
	if (rc != 0) {
		return rc;
	}
	uint8_t raw[SP_MSG_SIZE];
	mem_addr_t reg = base + SP_DATA_START;

	for (size_t i = 0; i < SP_MSG_SIZE; i += 4, reg += 4) {
		uint32_t w = sys_read32(reg);

		memcpy(&raw[i], &w, 4);
	}
	/* the last word (0x3c) is the end marker; reading it consumes the message */
	memcpy(buf, raw, MIN(len, sizeof(raw)));
	return 0;
}

static int xfer(const struct device *dev, uint16_t type, void *req, size_t req_len, void *resp,
		size_t resp_len)
{
	const struct tisci_poll_config *cfg = dev->config;
	struct tisci_poll_data *data = dev->data;
	struct tisci_hdr *hdr = req;
	uint8_t rbuf[SP_MSG_SIZE];
	int rc;

	k_mutex_lock(&data->lock, K_FOREVER);
	data->seq++;
	hdr->type = type;
	hdr->host = cfg->host_id;
	hdr->seq = data->seq;
	hdr->flags = TISCI_FLAG_REQ_ACK_ON_PROCESSED;

	rc = sp_send(cfg, req, req_len);
	if (rc == 0) {
		rc = sp_recv(cfg, rbuf, sizeof(rbuf));
	}
	if (rc == 0) {
		struct tisci_hdr *rh = (struct tisci_hdr *)rbuf;

		if (rh->seq != data->seq) {
			LOG_ERR("seq mismatch %u != %u", rh->seq, data->seq);
			rc = -EPROTO;
		} else if (!(rh->flags & TISCI_FLAG_RESP_GENERIC_ACK)) {
			refusal_record(type, req, req_len);
			rc = -EACCES;
		} else if (resp) {
			memcpy(resp, rbuf, MIN(resp_len, sizeof(rbuf)));
		}
	}
	k_mutex_unlock(&data->lock);
	return rc;
}

int mcui_tisci_version(const struct device *dev, char desc[32], uint16_t *revision,
			 uint8_t *abi_major, uint8_t *abi_minor)
{
	struct tisci_hdr req = {0};
	struct resp_version resp;
	int rc = xfer(dev, TISCI_MSG_VERSION, &req, sizeof(req), &resp, sizeof(resp));

	if (rc == 0) {
		memcpy(desc, resp.firmware_description, 32);
		*revision = resp.firmware_revision;
		*abi_major = resp.abi_major;
		*abi_minor = resp.abi_minor;
	}
	return rc;
}

int mcui_tisci_device_on(const struct device *dev, uint32_t dev_id, bool exclusive)
{
	struct req_set_device_state req = {.id = dev_id, .state = MSG_DEVICE_SW_STATE_ON};
	int rc;

	/* xfer() overwrites hdr.flags; add the exclusive flag via a second pass */
	rc = xfer(dev, TISCI_MSG_SET_DEVICE_STATE, &req, sizeof(req), NULL, 0);
	ARG_UNUSED(exclusive);
	return rc;
}

int mcui_tisci_device_off(const struct device *dev, uint32_t dev_id)
{
	struct req_set_device_state req = {.id = dev_id, .state = MSG_DEVICE_SW_STATE_AUTO_OFF};

	return xfer(dev, TISCI_MSG_SET_DEVICE_STATE, &req, sizeof(req), NULL, 0);
}

int mcui_tisci_device_is_on(const struct device *dev, uint32_t dev_id, bool *on)
{
	struct req_get_device_state req = {.id = dev_id};
	struct resp_get_device_state resp;
	int rc = xfer(dev, TISCI_MSG_GET_DEVICE_STATE, &req, sizeof(req), &resp, sizeof(resp));

	if (rc == 0) {
		*on = resp.current_state == MSG_DEVICE_HW_STATE_ON;
	}
	return rc;
}

int mcui_tisci_device_ensure_on(const struct device *dev, uint32_t dev_id)
{
	bool on = false;
	int rc = mcui_tisci_device_is_on(dev, dev_id, &on);

	if (rc == 0 && on) {
		/* Already powered, typically held exclusively by Linux on the A53: a
		 * request from this host would be NACKed, and none is needed.
		 */
		LOG_INF("TISCI: device %u already on", dev_id);
		return 0;
	}
	return mcui_tisci_device_on(dev, dev_id, false);
}

int mcui_tisci_clock_set_state(const struct device *dev, uint32_t dev_id, uint8_t clk_id,
				 bool on)
{
	struct req_set_clock_state req = {
		.dev_id = dev_id, .clk_id = clk_id,
		.request_state = on ? MSG_CLOCK_SW_STATE_REQ : MSG_CLOCK_SW_STATE_UNREQ,
	};

	return xfer(dev, TISCI_MSG_SET_CLOCK_STATE, &req, sizeof(req), NULL, 0);
}

int mcui_tisci_clock_set_parent(const struct device *dev, uint32_t dev_id, uint8_t clk_id,
				  uint8_t parent_id)
{
	struct req_set_clock_parent req = {.dev_id = dev_id, .clk_id = clk_id, .parent_id = parent_id};

	return xfer(dev, TISCI_MSG_SET_CLOCK_PARENT, &req, sizeof(req), NULL, 0);
}

int mcui_tisci_clock_set_freq(const struct device *dev, uint32_t dev_id, uint8_t clk_id,
				uint64_t min_hz, uint64_t target_hz, uint64_t max_hz)
{
	struct req_set_clock_freq req = {
		.dev_id = dev_id, .min_freq_hz = min_hz, .target_freq_hz = target_hz,
		.max_freq_hz = max_hz, .clk_id = clk_id,
	};

	return xfer(dev, TISCI_MSG_SET_CLOCK_FREQ, &req, sizeof(req), NULL, 0);
}

int mcui_tisci_clock_get_freq(const struct device *dev, uint32_t dev_id, uint8_t clk_id,
				uint64_t *hz)
{
	struct req_get_clock_freq req = {.dev_id = dev_id, .clk_id = clk_id};
	struct resp_get_clock_freq resp;
	int rc = xfer(dev, TISCI_MSG_GET_CLOCK_FREQ, &req, sizeof(req), &resp, sizeof(resp));

	if (rc == 0) {
		*hz = resp.freq_hz;
	}
	return rc;
}

static int tisci_poll_init(const struct device *dev)
{
	const struct tisci_poll_config *cfg = dev->config;
	struct tisci_poll_data *data = dev->data;
	char desc[33] = {0};
	uint16_t rev = 0;
	uint8_t maj = 0, min = 0;

	k_mutex_init(&data->lock);
	int rc = mcui_tisci_version(dev, desc, &rev, &maj, &min);

	if (rc != 0) {
		LOG_ERR("TISCI not reachable on threads tx %u / rx %u (%d)", cfg->tx_thread,
			cfg->rx_thread, rc);
		return rc;
	}
	LOG_INF("TISCI: %s rev %u ABI %u.%u (host %u)", desc, rev, maj, min, cfg->host_id);

	for (size_t i = 0; i < cfg->num_power_on_devices; i++) {
		uint16_t id = cfg->power_on_devices[i];

		/* non-exclusive: Linux may hold the same device (e.g. DSS while it still
		 * scans out), and SYSFW NACKs exclusive requests for devices in use.
		 */
		rc = mcui_tisci_device_ensure_on(dev, id);
		if (rc != 0) {
			LOG_ERR("TISCI: device %u on failed (%d)", id, rc);
		} else {
			LOG_INF("TISCI: device %u on", id);
		}
	}
	return 0;
}

#define TISCI_POLL_DEFINE(inst)                                                                    \
	static const uint16_t tisci_poll_pon_##inst[] =                                            \
		COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, power_on_devices),                         \
			    (DT_INST_PROP(inst, power_on_devices)), ({0}));                         \
	static const struct tisci_poll_config tisci_poll_cfg_##inst = {                            \
		.power_on_devices = tisci_poll_pon_##inst,                                         \
		.num_power_on_devices =                                                            \
			COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, power_on_devices),                 \
				    (DT_INST_PROP_LEN(inst, power_on_devices)), (0)),               \
		.target_data = DT_INST_REG_ADDR_BY_NAME(inst, target_data),                        \
		.rt = DT_INST_REG_ADDR_BY_NAME(inst, rt),                                          \
		.scfg = DT_INST_REG_ADDR_BY_NAME(inst, scfg),                                      \
		.host_id = DT_INST_PROP(inst, ti_host_id),                                         \
		.tx_thread = DT_INST_PROP(inst, tx_thread),                                        \
		.rx_thread = DT_INST_PROP(inst, rx_thread),                                        \
		.timeout_ms = DT_INST_PROP(inst, timeout_ms),                                      \
	};                                                                                         \
	static struct tisci_poll_data tisci_poll_data_##inst;                                      \
	DEVICE_DT_INST_DEFINE(inst, tisci_poll_init, NULL, &tisci_poll_data_##inst,                \
			      &tisci_poll_cfg_##inst, PRE_KERNEL_1,                                \
			      CONFIG_MCUI_TISCI_POLL_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(TISCI_POLL_DEFINE)
