// SPDX-License-Identifier: Apache-2.0
/*
 * frame_pub -- stand in for the A53 rich UI, from Linux.
 *
 * The M7 consumes include/cluster/frame_ring.h (platform/fw_imx8mp/src/app_frame.c)
 * and the producer is meant to be a Zephyr image on the A53. That image does
 * not exist yet, so the consumer has nothing to consume and the interesting
 * half of the firmware -- take a frame, invalidate it, composite the safety
 * layer over it, flip, report back -- cannot be exercised at all.
 *
 * This is the smallest thing that removes that blocker: an ordinary Linux
 * program that maps the same physical pages through /dev/mem, paints a test
 * pattern, and publishes frames through the same header the A53 will use.
 * Not a simulation of the A53 -- the *same protocol code*, compiled for
 * another core. If the two sides ever disagree about the layout they disagree
 * here first, on a board, instead of later with nothing to point at.
 *
 * Build:  platform/fw_imx8mp/scripts/build_frame_pub.sh
 * Run:    sudo ./frame_pub [options]      (on the board; needs /dev/mem)
 *
 * The pages it touches are in the M7's no-map carveout, so they are not
 * System RAM and Linux has nothing else in them. It never touches Linux's own
 * CMA framebuffers.
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <cluster/frame_ring.h>

/*
 * From platform/fw_imx8mp/src/m7_mem.h. Repeated rather than included because
 * that header is the M7's own map and this is the other side of the wall --
 * and because the addresses are then checked against the firmware's running
 * status block below, which is a stronger check than sharing a #define.
 */
#define RING_ADDR 0x81005000u
#define FB_APP_ADDR 0x81408000u
#define STATUS_ADDR 0x81000000u

/*
 * The three buffers, at the addresses the A53 producer publishes
 * (samples/zephyr/gc_common/mcui_ring_a53.c in the driver repository), so
 * that a run here and a run there put the M7 through the same addresses.
 * The upper two are above the old 32 MiB carveout and need the 64 MiB one.
 *
 * Three, because the M7 blends the safety layer *into* the buffer it is given
 * and scans that buffer out: one is being painted here, one is being
 * composited, one is on the panel. With one buffer all three are the same
 * memory and the picture is whatever the race leaves behind.
 */
#define FB_MAX 3u
static const uint64_t fb_addr[FB_MAX] = { 0x81408000u, 0x82008000u, 0x82408000u };
#define STATUS_MAGIC 0x37464153u /* 'SAF7' */

#define FB_W 1280u
#define FB_H 800u
#define FB_STRIDE (FB_W * 4u)
#define FB_BYTES ((size_t)FB_H * FB_STRIDE)

#define FRAME_FORMAT_XRGB8888 0x7u

/*
 * Word offsets into struct m7_status, used only to check that the firmware
 * agrees with the addresses above before anything is written.
 */
#define STATUS_WORD_MAGIC 0
#define STATUS_WORD_VERSION 1
#define STATUS_WORD_FB_APP 9
#define STATUS_WORD_RING_ADDR 29
#define STATUS_WORDS 46

static volatile sig_atomic_t stop_requested;

static void on_signal(int sig)
{
	(void)sig;
	stop_requested = 1;
}

static void *map_phys(int fd, uint64_t phys, size_t len, int prot)
{
	const long page = sysconf(_SC_PAGESIZE);
	const uint64_t aligned = phys & ~((uint64_t)page - 1u);
	const size_t slack = (size_t)(phys - aligned);
	uint8_t *p = mmap(NULL, len + slack, prot, MAP_SHARED, fd, (off_t)aligned);

	if (p == MAP_FAILED) {
		fprintf(stderr, "mmap %#llx (%zu bytes): %s\n", (unsigned long long)phys, len,
			strerror(errno));
		return NULL;
	}
	return p + slack;
}

static uint32_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)(ts.tv_sec * 1000ull + ts.tv_nsec / 1000000ull);
}

/*
 * A pattern that says which frame it is without anyone counting pixels: wide
 * colour bands that step one band per frame, plus a marker block whose grey
 * cycles. Deliberately unlike the M7's own stand-in gradient, so a dump shows
 * at a glance which side painted what is on the screen.
 */
static void paint(uint32_t *fb, uint32_t seq)
{
	static const uint32_t band[] = { 0xFF202020u, 0xFFB00020u, 0xFF20B000u, 0xFF2020B0u,
					 0xFFB0B000u, 0xFF00B0B0u, 0xFFB000B0u, 0xFFD0D0D0u };
	const size_t bands = sizeof(band) / sizeof(band[0]);
	const uint32_t band_h = FB_H / (uint32_t)bands;

	for (uint32_t y = 0; y < FB_H; y++) {
		uint32_t *row = fb + (size_t)y * FB_W;
		const uint32_t c = band[((y / band_h) + seq) % bands];

		for (uint32_t x = 0; x < FB_W; x++) {
			row[x] = c;
		}
	}

	/*
	 * A 64x64 marker near the top-left corner, outside the 1024x600 safety
	 * window (which is centred, so it starts at 128,100). It stays visible
	 * whatever the safety layer draws, which makes it the thing to look
	 * for in a dump of the buffer the LCDIF is scanning.
	 */
	for (uint32_t y = 16; y < 80; y++) {
		uint32_t *row = fb + (size_t)y * FB_W;

		for (uint32_t x = 16; x < 80; x++) {
			row[x] = 0xFF000000u | ((seq & 0xFFu) << 16) | ((seq & 0xFFu) << 8) |
				 (seq & 0xFFu);
		}
	}
}

static void usage(const char *me)
{
	fprintf(stderr,
		"usage: %s [options]\n"
		"  -n N     publish N frames then stop (default: until interrupted)\n"
		"  -r HZ    frames per second (default 10, the M7's render rate)\n"
		"  -a 0|1   app_alive in each frame: 1 = a rich UI is painting, so\n"
		"           the safety layer draws transparent; 0 = it paints its\n"
		"           own background (default 1)\n"
		"  -b       beat the heartbeat but publish no frames: the M7 should\n"
		"           report 'no frame' and keep its own picture\n"
		"  -B       publish frames but stop beating after the first, to\n"
		"           watch the 1500 ms timeout take the panel back\n"
		"  -x ADDR  publish this buffer address instead of the rotation,\n"
		"           to see a frame refused (try a scan-out buffer,\n"
		"           0x81808000); implies -c 1\n"
		"  -c N     rotate N buffers, 1..3 (default 3). The M7 composites\n"
		"           into the buffer it is given and scans it out, so one\n"
		"           buffer means painting over the picture on the panel.\n"
		"           -c 1 is for the old 32 MiB carveout and for showing\n"
		"           what one buffer looks like.\n"
		"  -q       do not print per-frame progress\n",
		me);
}

int main(int argc, char **argv)
{
	unsigned long frames = 0; /* 0 = until interrupted */
	unsigned long rate_hz = 10;
	int app_alive = 1;
	bool beat_only = false;
	bool stop_beating = false;
	bool quiet = false;
	uint64_t publish_addr = 0; /* nonzero = -x, one fixed address */
	unsigned int buffers = FB_MAX;
	unsigned int waits = 0, wait_fails = 0, wait_ms = 0;
	uint32_t seq_of[FB_MAX] = { 0 };
	volatile struct cluster_frame_ring *ring;
	const volatile uint32_t *status;
	uint32_t *fb[FB_MAX] = { NULL };
	int fd;
	int opt;

	while ((opt = getopt(argc, argv, "n:r:a:bBx:c:qh")) != -1) {
		switch (opt) {
		case 'n':
			frames = strtoul(optarg, NULL, 0);
			break;
		case 'r':
			rate_hz = strtoul(optarg, NULL, 0);
			if (rate_hz == 0u) {
				rate_hz = 1u;
			}
			break;
		case 'a':
			app_alive = atoi(optarg) != 0;
			break;
		case 'b':
			beat_only = true;
			break;
		case 'B':
			stop_beating = true;
			break;
		case 'x':
			publish_addr = strtoull(optarg, NULL, 0);
			buffers = 1u;
			break;
		case 'c':
			buffers = (unsigned int)strtoul(optarg, NULL, 0);
			if (buffers < 1u || buffers > FB_MAX) {
				fprintf(stderr, "-c takes 1..%u\n", FB_MAX);
				return 2;
			}
			break;
		case 'q':
			quiet = true;
			break;
		default:
			usage(argv[0]);
			return opt == 'h' ? 0 : 2;
		}
	}

	fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (fd < 0) {
		fprintf(stderr, "open /dev/mem: %s (run me with sudo)\n", strerror(errno));
		return 1;
	}

	status = map_phys(fd, STATUS_ADDR, STATUS_WORDS * 4u, PROT_READ);
	ring = map_phys(fd, RING_ADDR, sizeof(*ring), PROT_READ | PROT_WRITE);
	if (status == NULL || ring == NULL) {
		return 1;
	}
	for (unsigned int n = 0; n < buffers; n++) {
		fb[n] = map_phys(fd, publish_addr != 0u ? publish_addr : fb_addr[n], FB_BYTES,
				 PROT_READ | PROT_WRITE);
		if (fb[n] == NULL) {
			return 1;
		}
	}

	/*
	 * Check the firmware is there and agrees with this program's idea of
	 * the map before writing a single word into it. That map has moved
	 * once already; publishing into the wrong page would mean writing over
	 * the M7's console, or its stack.
	 */
	if (status[STATUS_WORD_MAGIC] != STATUS_MAGIC) {
		fprintf(stderr, "no M7 firmware at %#x (magic %#x): is the M7 running?\n",
			STATUS_ADDR, status[STATUS_WORD_MAGIC]);
		return 1;
	}
	if (status[STATUS_WORD_VERSION] < 3u) {
		fprintf(stderr, "firmware status version %u has no frame ring; need 3 or later\n",
			status[STATUS_WORD_VERSION]);
		return 1;
	}
	if (status[STATUS_WORD_RING_ADDR] != RING_ADDR ||
	    status[STATUS_WORD_FB_APP] != FB_APP_ADDR) {
		fprintf(stderr,
			"map mismatch: firmware says ring %#x fb_app %#x, this build has %#x %#x\n",
			status[STATUS_WORD_RING_ADDR], status[STATUS_WORD_FB_APP], RING_ADDR,
			FB_APP_ADDR);
		return 1;
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	if (publish_addr != 0u) {
		printf("frame_pub: ring %#x, publishing %#llx only, %lu Hz, app_alive %d%s\n",
		       RING_ADDR, (unsigned long long)publish_addr, rate_hz, app_alive,
		       beat_only ? ", heartbeat only" : "");
	} else {
		printf("frame_pub: ring %#x, rotating %u buffer%s, %lu Hz, app_alive %d%s\n",
		       RING_ADDR, buffers, buffers == 1u ? "" : "s", rate_hz, app_alive,
		       beat_only ? ", heartbeat only" : "");
	}

	cluster_frame_ring_init(ring);

	for (unsigned long i = 0; !stop_requested && (frames == 0u || i < frames); i++) {
		const useconds_t period_us = (useconds_t)(1000000ul / rate_hz);
		uint32_t seq = 0;

		/*
		 * The heartbeat goes first and unconditionally: it says this
		 * core is alive even when it has no frame to show, which is
		 * exactly what -b exercises. -B stops it after the first beat
		 * so the M7's 1500 ms timeout can be watched instead.
		 */
		if (!stop_beating || i == 0u) {
			cluster_frame_ring_heartbeat(ring);
		}

		if (!beat_only) {
			struct cluster_frame f;
			const unsigned int n = cluster_frame_ring_next_slot(ring) % buffers;

			/*
			 * The release rule, the producer's whole half of it:
			 * the buffer holding sequence S is ours again once
			 * `shown` has moved PAST S -- not when the M7 has
			 * consumed it, because the LCDIF goes on reading it
			 * until a later frame replaces it on the panel. Same
			 * rule and same wording as mcui_ring_a53.c; the
			 * consumer's side is tested in tests/frame_ring.
			 *
			 * With one buffer there is nothing to wait for, and
			 * that is exactly the configuration this rule says is
			 * wrong -- which -c 1 exists to show.
			 */
			if (buffers > 1u && seq_of[n] != 0u) {
				const uint32_t t0 = now_ms();

				if (cluster_frame_ring_shown(ring) <= seq_of[n]) {
					waits++;
					while (cluster_frame_ring_shown(ring) <= seq_of[n]) {
						if (now_ms() - t0 > 500u) {
							wait_fails++;
							break;
						}
						usleep(200);
					}
					wait_ms += now_ms() - t0;
				}
			}
			paint(fb[n], (uint32_t)i);
			/*
			 * The producer's half of the cache rule: everything
			 * written has to be visible to the consumer before the
			 * counter that publishes it. This mapping is uncached
			 * (O_SYNC), so the barrier inside
			 * cluster_frame_ring_publish() is enough -- but say it
			 * here too, because a future version that maps cached
			 * must flush at this exact point.
			 */
			__sync_synchronize();

			memset(&f, 0, sizeof(f));
			f.pa = publish_addr != 0u ? publish_addr : fb_addr[n];
			f.width = FB_W;
			f.height = FB_H;
			f.stride_bytes = FB_STRIDE;
			f.format = FRAME_FORMAT_XRGB8888;
			f.app_alive = (uint8_t)app_alive;
			seq = cluster_frame_ring_publish(ring, &f);
			seq_of[n] = seq;
		}

		if (!quiet && (i % rate_hz) == 0u) {
			printf("  t=%u ms  seq=%u  beats=%u  M7: consumed=%u shown=%u\n", now_ms(),
			       seq, ring->a53_alive, ring->consumed, ring->shown);
			fflush(stdout);
		}
		usleep(period_us);
	}

	printf("frame_pub: stopped after %u beats; M7 consumed=%u shown=%u\n", ring->a53_alive,
	       ring->consumed, ring->shown);
	printf("frame_pub: waited for the M7 to release a buffer %u times, %u ms total, "
	       "%u gave up\n", waits, wait_ms, wait_fails);
	printf("frame_pub: the M7 %s into the buffers it was given\n",
	       cluster_frame_ring_consumer_writes(ring) ? "composites" : "does not write");
	/*
	 * The ring is deliberately left as it is. The M7 has to notice the
	 * producer is gone by the heartbeat timing out, which is the behaviour
	 * worth watching; clearing the magic on the way out would hide it
	 * behind a tidier answer than a crashed A53 would ever give.
	 */
	close(fd);
	return 0;
}
