/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The display's touch, read by the M7 (boards/touch.overlay). I2C2 and the
 * ILI2132 are deferred devices: touch_m7_start() initialises them once the
 * A53 image has finished with I2C2 (main.c calls it when the backlight goes
 * on, after the A53's panel bring-up on every boot). The input subsystem's
 * thread delivers INPUT_BTN_TOUCH; touch_m7_pressed() is that value, a release held for TOUCH_RELEASE_MS.
 */
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/input/input.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/sys/sys_io.h>
#include <cmsis_core.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/sys/byteorder.h>
#include "m7_mem.h"
#include "touch_m7.h"

#define TOUCH_NODE DT_NODELABEL(touch)
#define TOUCH_BUS  DT_BUS(TOUCH_NODE)

static atomic_t started;
static atomic_t edges;
static atomic_t events;
static int start_rc = 1;   /* 1 = not started */
static int bus_rc = 1, dev_rc = 1;

/*
 * A release counts once no touched report has come for TOUCH_RELEASE_MS.
 * The controller reports a held finger about 60 times a second (2026-11-04
 * board run: some 250 input events a second while pressed, three per
 * report); a lone "not touched" report between two touched ones is not the
 * finger leaving, and the A53 must not boot again while it is still on the
 * screen. `bounces` counts the releases a touched report took back.
 */
#define TOUCH_RELEASE_MS 60u

/*
 * Polled, as the R5F polls the same controller on the AM62P
 * (platform/fw/src/display_hw.c, fw_touch_poll): the 8-byte report read
 * every TOUCH_POLL_MS once the controller is up, its interrupt switched off.
 * Board run 2026-11-16 with the driver's interrupt-driven reports: a release
 * went unreported for about 50 s (its report comes on one INT edge), and a
 * held finger does not report continuously (a 200 ms "no report means
 * released" rule restarted the rich UI several times under a held finger).
 * The poll reads the state itself, so neither can happen.
 */
#define TOUCH_POLL_MS 30u
#define ILI_IS_TOUCHED 0x40u
static atomic_t poll_down;   /* the polled state: a finger is on the screen */
static atomic_t polls, poll_errors;

static atomic_t raw_pressed;
static atomic_t touch_seen;
static atomic_t last_touch_ms;
static atomic_t raw_release_ms;
static atomic_t bounces;
static atomic_t pos_x, pos_y;

static void on_input(struct input_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);
	atomic_inc(&events);
	if (evt->type == INPUT_EV_ABS && evt->code == INPUT_ABS_X) {
		atomic_set(&pos_x, evt->value);
	} else if (evt->type == INPUT_EV_ABS && evt->code == INPUT_ABS_Y) {
		atomic_set(&pos_y, evt->value);
	}
	if (evt->type == INPUT_EV_KEY && evt->code == INPUT_BTN_TOUCH) {
		const uint32_t now = k_uptime_get_32();
		const bool down = evt->value != 0;

		if (atomic_set(&raw_pressed, down) != down) {
			atomic_inc(&edges);
			if (down && atomic_get(&touch_seen) &&
			    now - (uint32_t)atomic_get(&raw_release_ms) < TOUCH_RELEASE_MS) {
				atomic_inc(&bounces);
			}
			if (!down) {
				atomic_set(&raw_release_ms, (atomic_val_t)now);
			}
		}
		if (down) {
			atomic_set(&last_touch_ms, (atomic_val_t)now);
			atomic_set(&touch_seen, 1);
		}
	}
}

INPUT_CALLBACK_DEFINE(DEVICE_DT_GET(TOUCH_NODE), on_input, NULL);

static K_SEM_DEFINE(start_go, 0, 1);

/* Called from the M7's loop: the start runs in its own thread, because the
 * controller's reset below takes a third of a second. */
int touch_m7_start(void)
{
	if (atomic_set(&started, 1) == 0) {
		k_sem_give(&start_go);
	}
	return start_rc;
}

#if defined(CONFIG_MCUI_M7_TOUCH_DIAG)
static void diag_probe(const char *when);
static void diag_regs(void);
static void diag_raw(const char *when, uint8_t addr);
static void diag_pend(const char *when);
#else
#define diag_pend(w) do { } while (0)
#define diag_probe(w) do { } while (0)
#define diag_regs() do { } while (0)
#define diag_raw(w, a) do { } while (0)
#endif

/*
 * The controller's report, read every TOUCH_POLL_MS on this thread: byte 1
 * bit 6 is "touched", bytes 2..5 x and y (little-endian), as the R5F reads
 * it. A touch outside the panel is junk from a controller still starting; a
 * press counts only when two polls in a row (60 ms) see it, a release at
 * once.
 */
static void poll_loop(void)
{
	const struct i2c_dt_spec bus = I2C_DT_SPEC_GET(TOUCH_NODE);
	unsigned int down_polls = 0;
	bool down = false;

	for (;;) {
		uint8_t buf[8];

		k_msleep(TOUCH_POLL_MS);
		atomic_inc(&polls);
		if (i2c_read_dt(&bus, buf, sizeof(buf)) < 0) {
			atomic_inc(&poll_errors);
			continue;
		}
		const bool now_down = (buf[1] & ILI_IS_TOUCHED) != 0u;
		const uint16_t x = sys_get_le16(&buf[2]);
		const uint16_t y = sys_get_le16(&buf[4]);

		if (now_down && (x >= M7_FB_W || y >= M7_FB_H)) {
			down_polls = 0;
			continue;
		}
		if (now_down && !down && ++down_polls < 2u) {
			continue;
		}
		if (!now_down) {
			down_polls = 0;
		}
		if (now_down) {
			atomic_set(&pos_x, x);
			atomic_set(&pos_y, y);
		}
		if (now_down != down) {
			down = now_down;
			atomic_inc(&edges);
			atomic_set(&poll_down, down ? 1 : 0);
		}
	}
}

/*
 * The controller's reset, before the driver: Zephyr's ili2132a init asserts
 * and releases its reset with no time in between, and on the first board run
 * (2026-11-04) the ILI2132 then NAKed every read and its INT never moved,
 * while Linux's ilitek_ts drives the same controller fine. Asserted for 20 ms
 * and given 300 ms after release, as Linux's ilitek_ts_i2c does with its
 * reset delays, before the driver's own (instant) pulse.
 */
static void start_thread(void *a, void *b, void *c)
{
	const struct gpio_dt_spec rst = GPIO_DT_SPEC_GET(TOUCH_NODE, rst_gpios);
	int rc;

	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	k_sem_take(&start_go, K_FOREVER);
	/* the controller as the A53 left it, before this core's driver */
	diag_raw("before the M7 driver", 0x2C);
	diag_pend("before the M7 driver's init");
	/*
	 * I2C2's interrupt is pending in this core's NVIC before its driver
	 * exists: the A53 image drove I2C2 with interrupts to set up the
	 * bridge, and an NVIC records a pending interrupt while the line is
	 * disabled. The driver's init enables the line; its ISR then ran on no
	 * transfer, took the status the A53 left (I2SR RXAK) as a NAK and
	 * completed a transfer that never started. The first read took that
	 * completion, aborted itself halfway and left IBB set, and every later
	 * start was refused as busy (board run 2026-11-04: nvic-pend 1 before
	 * the init, then sem 1 with kStatus_I2C_Nak before any transfer, then
	 * I2SR 0xa4 and -EIO on every read). The A53 image is done with I2C2
	 * now and never uses it again (on a restart it does not initialise
	 * it), so clearing the stale status and the pending bit once, here,
	 * before the driver enables the line, is enough. IAL and IIF are
	 * cleared by writing 0 (IMX8MPRM Rev. 3 17.1.6.4); the register is
	 * 16 bits wide.
	 */
	sys_write16(0u, 0x30A3000Cu);
	NVIC_ClearPendingIRQ((IRQn_Type)DT_IRQN(TOUCH_BUS));
	diag_pend("pending cleared");
	rc = device_init(DEVICE_DT_GET(TOUCH_BUS));
	bus_rc = rc;
	if (rc != 0 && rc != -EALREADY) {
		start_rc = rc;
		return;
	}
	diag_regs();
#if defined(CONFIG_MCUI_M7_TOUCH_DIAG)
	/* the same with the driver's set-up, its interrupt held off */
	irq_disable(DT_IRQ(TOUCH_BUS, irq));
	diag_raw("after the M7 driver's init", 0x2C);
	diag_raw("after the M7 driver's init", 0x41);
	irq_enable(DT_IRQ(TOUCH_BUS, irq));
#endif
	diag_probe("bus up, before any reset");
	rc = gpio_pin_configure_dt(&rst, GPIO_OUTPUT_ACTIVE);
	if (rc == 0) {
		k_msleep(20);
		gpio_pin_set_dt(&rst, 0);
		k_msleep(300);
	}
	diag_probe("after a 20 ms reset and 300 ms");
	rc = device_init(DEVICE_DT_GET(TOUCH_NODE));
	dev_rc = rc;
	if (rc == -EALREADY) {
		rc = 0;
	}
	if (rc == 0) {
		/*
		 * The report is ready on INT's rising edge: Toradex's overlay
		 * for this display gives `interrupts = <25
		 * IRQ_TYPE_EDGE_RISING>`. Zephyr's ili2132a driver asks for
		 * GPIO_INT_EDGE_FALLING, which is the physical falling edge
		 * whatever the pin's polarity (GPIO_INT_LEVELS_LOGICAL is not
		 * in it; the 2026-11-04 board run read ICR 3, falling): read
		 * there, held fingers came back as "not touched" now and then.
		 * Its callback stays; only the edge is set again.
		 */
		const struct gpio_dt_spec irq = GPIO_DT_SPEC_GET(TOUCH_NODE, irq_gpios);

		/* Polled below: the driver's interrupt-driven reads are off,
		 * so the bus has one reader. */
		rc = gpio_pin_interrupt_configure_dt(&irq, GPIO_INT_DISABLE);
	}
	k_msleep(300);
	diag_probe("after the driver's init and 300 ms");
	start_rc = rc;
	if (rc != 0) {
		return;
	}
	poll_loop();
}
K_THREAD_DEFINE(touch_start, 2048, start_thread, NULL, NULL, NULL, 12, 0, 0);

bool touch_m7_pressed(void)
{
	return atomic_get(&poll_down) != 0;
}

void touch_m7_pos(int32_t *x, int32_t *y)
{
	*x = (int32_t)atomic_get(&pos_x);
	*y = (int32_t)atomic_get(&pos_y);
}

uint32_t touch_m7_edges(void)
{
	return (uint32_t)atomic_get(&edges);
}

int touch_m7_start_result(void)
{
	return start_rc;
}

#if defined(CONFIG_MCUI_M7_TOUCH_DIAG)
/*
 * Where the touch path stops, on UART1 (the timeline UART, idle after the A53
 * image's report at 3 s): touch_m7_start()'s two results, one direct 8-byte
 * read of the controller, and GPIO4_IO25 (the controller's INT) every second:
 * PSR (level), IMR, ISR, ICR2 [19:18] and EDGE_SEL for bit 25 (IMX8MPRM Rev. 3
 * §8.3.5), with the input events and press/release edges seen. A line is
 * printed when anything changed.
 */
#include <zephyr/drivers/i2c.h>
#include <zephyr/sys/sys_io.h>

#define D_UART1   0x30860000u
#define D_GPIO4   0x30230000u
#define D_PIN     25u

static void d_putc(char c)
{
	while (sys_read32(D_UART1 + 0xB4u) & BIT(4)) {
	}
	sys_write32((uint8_t)c, D_UART1 + 0x40u);
}
static void d_puts(const char *s)
{
	for (; *s; s++) {
		if (*s == '\n') {
			d_putc('\r');
		}
		d_putc(*s);
	}
}
static void d_hex(uint32_t v, int digits)
{
	static const char h[] = "0123456789abcdef";

	for (int sh = (digits - 1) * 4; sh >= 0; sh -= 4) {
		d_putc(h[(v >> sh) & 0xFu]);
	}
}
static void d_dec(int32_t v)
{
	char b[12];
	int i = 11;
	uint32_t u = v < 0 ? (uint32_t)-v : (uint32_t)v;

	b[i] = '\0';
	do {
		b[--i] = (char)('0' + u % 10u);
		u /= 10u;
	} while (u != 0u && i > 1);
	if (v < 0) {
		b[--i] = '-';
	}
	d_puts(&b[i]);
}

/*
 * The driver's data, mirrored to read what its -EIO hides: the HAL status the
 * ISR reported and the completion semaphore's count (one per finished
 * transfer; a count left over means a completion no transfer waited for).
 * Same members, same order as struct nxp_ii2c_data
 * (zephyr/drivers/i2c/i2c_nxp_ii2c.c); only the leading ones are read.
 */
#include <zephyr/sys/device_mmio.h>
#include <fsl_i2c.h>
struct ii2c_data_mirror {
	DEVICE_MMIO_NAMED_RAM(reg_base);
	i2c_master_handle_t handle;
	struct k_sem lock;
	struct k_sem device_sync_sem;
	status_t callback_status;
};

static void d_drv(void)
{
	struct ii2c_data_mirror *m = DEVICE_DT_GET(TOUCH_BUS)->data;

	d_puts(" [hal ");
	d_dec((int32_t)m->callback_status);
	d_puts(" st ");
	d_dec((int32_t)m->handle.state);
	d_puts(" sem ");
	d_dec((int32_t)k_sem_count_get(&m->device_sync_sem));
	d_puts(" sr ");
	d_hex(sys_read16(0x30A3000Cu), 2);
	d_puts(" cr ");
	d_hex(sys_read16(0x30A30008u), 2);
	d_puts(" nvic-pend ");
	d_dec(NVIC_GetPendingIRQ((IRQn_Type)DT_IRQN(TOUCH_BUS)) ? 1 : 0);
	d_puts("]");
}

static void diag_pend(const char *when)
{
	d_puts("M7T ");
	d_puts(when);
	d_puts(":");
	d_drv();
	d_puts("\n");
}

static void d_read(uint16_t addr)
{
	uint8_t buf[8] = {0};
	int rc;

	d_drv();
	rc = i2c_read(DEVICE_DT_GET(TOUCH_BUS), buf, sizeof(buf), addr);
	d_drv();

	d_puts(" 0x");
	d_hex(addr, 2);
	d_puts(": rc ");
	d_dec(rc);
	if (rc == 0) {
		for (size_t i = 0; i < sizeof(buf); i++) {
			d_puts(" ");
			d_hex(buf[i], 2);
		}
	}
}

static void diag_probe(const char *when)
{
	d_puts("M7T ");
	d_puts(when);
	d_puts(":");
	d_read(0x2C); /* the SN65DSI84, known to answer */
	d_read(DT_REG_ADDR(TOUCH_NODE));
	d_puts(" | rst DR ");
	d_dec((int32_t)(sys_read32(0x30240000u) & 1u));
	d_puts(" GDIR ");
	d_dec((int32_t)(sys_read32(0x30240004u) & 1u));
	d_puts(" PSR ");
	d_dec((int32_t)(sys_read32(0x30240008u) & 1u));
	d_puts(" | int PSR ");
	d_dec((int32_t)((sys_read32(D_GPIO4 + 0x08u) >> D_PIN) & 1u));
	d_puts("\n");
}

/* hal_nxp mimx8ml8dvnlz-pinctrl.dtsi gives the pads' registers; CCM ROOT 91
 * is I2C2_CLK_ROOT (IMX8MPRM Rev. 3 Table 5-1, 0xAD80). */
static void diag_regs(void)
{
	static const struct {
		const char *name;
		uint32_t addr;
		bool w16;
	} r[] = {
		{"I2C2 IFDR", 0x30A30004u, true}, {"I2C2 I2CR", 0x30A30008u, true},
		{"I2C2 I2SR", 0x30A3000Cu, true}, {"CCM ROOT91", 0x3038AD80u, false},
		{"CCGR24 i2c2", 0x30384180u, false},
		{"mux SCL", 0x30330208u, false}, {"pad SCL", 0x30330468u, false},
		{"mux SDA", 0x3033020Cu, false}, {"pad SDA", 0x3033046Cu, false},
		{"sel SCL", 0x303305ACu, false}, {"sel SDA", 0x303305B0u, false},
		{"mux RST", 0x303301C8u, false}, {"pad RST", 0x30330428u, false},
		{"mux INT", 0x303301ACu, false}, {"pad INT", 0x3033040Cu, false},
	};

	d_puts("\nM7T regs:");
	for (size_t i = 0; i < ARRAY_SIZE(r); i++) {
		d_puts(" ");
		d_puts(r[i].name);
		d_puts(" ");
		/* The I2C block's registers are 16 bits wide (IMX8MPRM Rev. 3
		 * §17.1.6, all 16-bit): a 32-bit read of them faults the M7
		 * (the x9 board run stopped here). */
		d_hex(r[i].w16 ? sys_read16(r[i].addr) : sys_read32(r[i].addr), r[i].w16 ? 4 : 8);
	}
	d_puts("\n");
}

/*
 * One read of `addr`, by hand and polled, I2C2's status after each step
 * (IMX8MPRM Rev. 3 §17.1.6, 16-bit registers: I2CR IEN 0x80 IIEN 0x40 MSTA
 * 0x20 MTX 0x10; I2SR ICF 0x80 IBB 0x20 IAL 0x10 IIF 0x02 RXAK 0x01; IAL and
 * IIF are cleared by writing 0). The ii2c driver folds a refused start, a NAK,
 * lost arbitration and a timeout into one -EIO; this tells them apart:
 * IBB never set = no Start on the bus; no IIF = no clock; IAL = the line did
 * not read back what was driven; RXAK = nobody answered.
 */
#define I2_BASE 0x30A30000u
#define I2_IFDR (I2_BASE + 0x04u)
#define I2_I2CR (I2_BASE + 0x08u)
#define I2_I2SR (I2_BASE + 0x0Cu)
#define I2_I2DR (I2_BASE + 0x10u)

static int i2_wait(uint16_t mask, uint16_t want, uint32_t us, uint16_t *sr)
{
	for (uint32_t t = 0; t < us; t += 10u) {
		*sr = sys_read16(I2_I2SR);
		if ((*sr & mask) == want) {
			return (int)t;
		}
		k_busy_wait(10);
	}
	*sr = sys_read16(I2_I2SR);
	return -1;
}

static void d_step(const char *what, int us, uint16_t sr)
{
	d_puts(" | ");
	d_puts(what);
	d_puts(us < 0 ? " TIMEOUT" : " ok");
	d_puts(" sr ");
	d_hex(sr, 2);
}

static void diag_raw(const char *when, uint8_t addr)
{
	uint16_t sr;
	int us;

	d_puts("M7T raw ");
	d_puts(when);
	d_puts(" 0x");
	d_hex(addr, 2);
	d_puts(": i2cr ");
	d_hex(sys_read16(I2_I2CR), 2);
	d_puts(" i2sr ");
	d_hex(sys_read16(I2_I2SR), 2);
	d_puts(" ifdr ");
	d_hex(sys_read16(I2_IFDR), 2);
	sys_write16(0x0Fu, I2_IFDR);                 /* 24 MHz / 240 = 100 kHz */
	sys_write16(0x80u, I2_I2CR);                 /* IEN, polled */
	k_busy_wait(50);
	sys_write16(0u, I2_I2SR);                    /* IAL, IIF cleared */
	us = i2_wait(0x20u, 0x00u, 2000u, &sr);      /* bus idle */
	d_step("idle", us, sr);
	sys_write16(0x80u | 0x20u | 0x10u, I2_I2CR); /* MSTA|MTX: Start */
	us = i2_wait(0x20u, 0x20u, 2000u, &sr);      /* IBB */
	d_step("start", us, sr);
	sys_write16((uint16_t)(addr << 1), I2_I2DR);     /* address, write: an ACK leaves the slave waiting, so the Stop is clean */
	us = i2_wait(0x02u, 0x02u, 5000u, &sr);      /* IIF */
	d_step("addr", us, sr);
	d_puts(sr & 0x10u ? " IAL" : "");
	d_puts(sr & 0x01u ? " NAK" : " ACK");
	sys_write16(0u, I2_I2SR);
	sys_write16(0x80u, I2_I2CR);                 /* MSTA 0: Stop */
	us = i2_wait(0x20u, 0x00u, 2000u, &sr);
	d_step("stop", us, sr);
	d_puts("\n");
}

static void diag_thread(void *a, void *b, void *c)
{
	uint32_t last = 0xFFFFFFFFu;

	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	for (int i = 0; start_rc == 1 && i < 100; i++) {
		k_msleep(100);
	}
	k_msleep(2500); /* past the A53 image's timeline report (3 s of uptime) */
	if (start_rc == 1) {
		d_puts("\nM7T start never ran (no backlight-on pass)\n");
	}
	d_puts("\nM7T start: i2c2 ");
	d_dec(bus_rc);
	d_puts(", touch ");
	d_dec(dev_rc);
	d_puts("\n");
	{
		uint8_t buf[8] = {0};
		int rc = i2c_read(DEVICE_DT_GET(TOUCH_BUS), buf, sizeof(buf), DT_REG_ADDR(TOUCH_NODE));

		d_puts("M7T direct read 0x41: rc ");
		d_dec(rc);
		d_puts(", bytes");
		for (size_t i = 0; i < sizeof(buf); i++) {
			d_puts(" ");
			d_hex(buf[i], 2);
		}
		d_puts("\n");
	}
	for (;;) {
		uint32_t psr = (sys_read32(D_GPIO4 + 0x08u) >> D_PIN) & 1u;
		uint32_t imr = (sys_read32(D_GPIO4 + 0x14u) >> D_PIN) & 1u;
		uint32_t isr = (sys_read32(D_GPIO4 + 0x18u) >> D_PIN) & 1u;
		uint32_t icr = (sys_read32(D_GPIO4 + 0x10u) >> ((D_PIN - 16u) * 2u)) & 3u;
		uint32_t esel = (sys_read32(D_GPIO4 + 0x1Cu) >> D_PIN) & 1u;
		uint32_t ev = (uint32_t)atomic_get(&events), ed = (uint32_t)atomic_get(&edges);
		uint32_t key = psr | imr << 1 | isr << 2 | icr << 3 | esel << 5 | (ev & 0xFFFFu) << 6 |
			       (uint32_t)touch_m7_pressed() << 22;

		/* On a change only: UART1 is also the A53 image's timeline UART
		 * (its TL and restart reports), and a line every few seconds
		 * would run into them (desk audit D10). */
		if (key != last) {
			d_puts("M7T io25 level ");
			d_dec((int32_t)psr);
			d_puts(" imr ");
			d_dec((int32_t)imr);
			d_puts(" isr ");
			d_dec((int32_t)isr);
			d_puts(" icr ");
			d_dec((int32_t)icr);
			d_puts(" edgesel ");
			d_dec((int32_t)esel);
			d_puts(" | events ");
			d_dec((int32_t)ev);
			d_puts(" edges ");
			d_dec((int32_t)ed);
			d_puts(" bounces ");
			d_dec((int32_t)atomic_get(&bounces));
			d_puts(" pressed ");
			d_dec((int32_t)touch_m7_pressed());
			d_puts("\n");
			last = key;
		}
		k_msleep(1000);
	}
}
K_THREAD_DEFINE(touch_diag, 2048, diag_thread, NULL, NULL, NULL, 14, 0, 0);
#endif
