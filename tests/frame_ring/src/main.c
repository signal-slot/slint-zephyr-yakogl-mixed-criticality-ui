/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The frame ring (include/cluster/frame_ring.h) exercised from both ends.
 *
 * The A53 side of this protocol does not exist yet, so nothing else proves
 * that the two halves agree. These run natively, one thread playing each core,
 * which is enough for what the protocol actually promises: the consumer sees
 * only complete frames, it sees the newest one, it skips the rest, and it
 * notices when the producer stops.
 */

#include <zephyr/ztest.h>
#include <cluster/frame_ring.h>
#include <string.h>

static struct cluster_frame_ring ring;

static void reset(void)
{
	memset(&ring, 0, sizeof(ring));
}

/* Publish one frame describing the buffer at `pa`; returns its sequence. */
static uint32_t publish(uint64_t pa, uint8_t app_alive)
{
	const struct cluster_frame f = {
		.pa = pa,
		.width = 1280,
		.height = 800,
		.stride_bytes = 1280 * 4,
		.format = 0x7, /* ARGB8888, as struct cluster_frame numbers it */
		.app_alive = app_alive,
	};

	return cluster_frame_ring_publish(&ring, &f);
}

ZTEST(frame_ring, test_nothing_before_the_a53_attaches)
{
	struct cluster_frame got;

	reset();
	zassert_false(cluster_frame_ring_attached(&ring), "an empty page is not a ring");
	zassert_false(cluster_frame_ring_take(&ring, &got), "nothing to take");

	/* A ring with the wrong version must be refused, not misread. */
	cluster_frame_ring_init(&ring);
	ring.version = CLUSTER_FRAME_RING_VERSION + 1u;
	zassert_false(cluster_frame_ring_attached(&ring), "version must be checked");
	ring.version = CLUSTER_FRAME_RING_VERSION;
	zassert_true(cluster_frame_ring_attached(&ring), "and accepted when it matches");

	/* Attached but nothing published yet is still nothing to show. */
	zassert_false(cluster_frame_ring_take(&ring, &got), "no frame published yet");
}

ZTEST(frame_ring, test_a_published_frame_arrives_whole)
{
	struct cluster_frame got;
	uint32_t seq;

	reset();
	cluster_frame_ring_init(&ring);
	seq = publish(0x81600000u, 1);

	zassert_equal(seq, 1, "the first frame is seq 1");
	zassert_true(cluster_frame_ring_take(&ring, &got), "the frame is there");
	zassert_equal(got.seq, 1, "and carries its number");
	zassert_equal(got.pa, 0x81600000u, "address");
	zassert_equal(got.width, 1280, "width");
	zassert_equal(got.height, 800, "height");
	zassert_equal(got.stride_bytes, 1280 * 4, "stride");
	zassert_equal(got.format, 0x7, "format");
	zassert_equal(got.app_alive, 1, "app_alive");
}

ZTEST(frame_ring, test_the_newest_frame_wins_and_the_rest_are_skipped)
{
	struct cluster_frame got;

	reset();
	cluster_frame_ring_init(&ring);
	for (unsigned int i = 1; i <= 7; i++) {
		publish(0x81600000u + i, 1);
	}
	zassert_true(cluster_frame_ring_take(&ring, &got), "a frame is there");
	zassert_equal(got.seq, 7, "the newest, not a backlog");
	zassert_equal(got.pa, 0x81600000u + 7u, "and its buffer");

	/* Taking twice without a publish in between gives the same frame: the
	 * consumer decides what to do about that, the ring does not consume.
	 */
	zassert_true(cluster_frame_ring_take(&ring, &got), "still there");
	zassert_equal(got.seq, 7, "unchanged");
}

ZTEST(frame_ring, test_the_producer_never_writes_the_slot_being_read)
{
	reset();
	cluster_frame_ring_init(&ring);

	/*
	 * The slot the next publish claims must differ from the slot holding
	 * the newest frame, otherwise the producer would overwrite what the
	 * consumer is about to read. With three slots that holds for every
	 * frame; this walks two full turns of the ring.
	 */
	for (unsigned int i = 1; i <= 2 * CLUSTER_FRAME_RING_SLOTS; i++) {
		const unsigned int next = cluster_frame_ring_next_slot(&ring);
		unsigned int newest;

		publish(0x81600000u + i, 1);
		newest = (unsigned int)((ring.produced - 1u) % CLUSTER_FRAME_RING_SLOTS);
		zassert_equal(next, newest, "publish claims the slot it announced");
		zassert_not_equal(cluster_frame_ring_next_slot(&ring), newest,
				  "and the next one is a different slot");
	}
}

ZTEST(frame_ring, test_a_half_written_slot_is_not_shown)
{
	struct cluster_frame got;

	reset();
	cluster_frame_ring_init(&ring);
	publish(0x81600000u, 1);

	/*
	 * A producer caught mid-publish: the slot carries a newer sequence
	 * number than the counter that publishes it. The consumer must not
	 * hand that frame on, because the rest of the slot may be half
	 * written.
	 */
	ring.slot[1].seq = 2;
	ring.slot[1].pa = 0xdeadbeefu;
	zassert_true(cluster_frame_ring_take(&ring, &got), "the last complete frame");
	zassert_equal(got.seq, 1, "not the one still being written");
	zassert_equal(got.pa, 0x81600000u, "and not its address");

	/* Once the counter catches up, the frame is fair game. */
	ring.produced = 2;
	zassert_true(cluster_frame_ring_take(&ring, &got), "now it is complete");
	zassert_equal(got.seq, 2, "and it is the one we get");
}

ZTEST(frame_ring, test_the_heartbeat_times_out)
{
	uint32_t last_beat = 0, last_change = 0;
	uint32_t now = 1000;

	reset();
	zassert_false(cluster_frame_ring_alive(&ring, now, &last_beat, &last_change),
		      "no ring, no application");

	cluster_frame_ring_init(&ring);
	zassert_false(cluster_frame_ring_alive(&ring, now, &last_beat, &last_change),
		      "attached but never beat: still no application");

	cluster_frame_ring_heartbeat(&ring);
	zassert_true(cluster_frame_ring_alive(&ring, now, &last_beat, &last_change),
		     "a beat means alive");

	/* Beating keeps it alive across any gap shorter than the timeout. */
	for (unsigned int i = 0; i < 10; i++) {
		now += CLUSTER_FRAME_RING_TIMEOUT_MS - 1u;
		cluster_frame_ring_heartbeat(&ring);
		zassert_true(cluster_frame_ring_alive(&ring, now, &last_beat, &last_change),
			     "still beating");
	}

	/* Silence for the timeout, and the M7 takes the screen. */
	now += CLUSTER_FRAME_RING_TIMEOUT_MS;
	zassert_false(cluster_frame_ring_alive(&ring, now, &last_beat, &last_change),
		      "the A53 is gone");

	/* And it comes back when the beats do. */
	cluster_frame_ring_heartbeat(&ring);
	zassert_true(cluster_frame_ring_alive(&ring, now, &last_beat, &last_change), "back");
}

ZTEST(frame_ring, test_the_m7_reports_back)
{
	reset();
	cluster_frame_ring_init(&ring);
	publish(0x81600000u, 1);

	zassert_equal(cluster_frame_ring_shown(&ring), 0, "nothing on the panel yet");
	cluster_frame_ring_consumed(&ring, 1);
	cluster_frame_ring_set_shown(&ring, 1);
	zassert_equal(ring.consumed, 1, "composited");
	zassert_equal(cluster_frame_ring_shown(&ring), 1, "and on the panel");
}

/*
 * The release rule, which is what the two halves must agree on now that the
 * M7 composites its safety layer INTO the newest complete frame and flips
 * THAT buffer. A published buffer is no longer the producer's again as soon
 * as the consumer has read it: it goes on scanning out until a later frame
 * replaces it on the panel. So the buffer holding sequence S is free when,
 * and only when, `shown` has moved PAST S.
 *
 * Drawing into it any earlier tears the picture the safety layer is sitting
 * on -- and it is the safety layer that tears.
 */
ZTEST(frame_ring, test_a_buffer_is_free_only_once_the_panel_moved_past_it)
{
	uint32_t seq[CLUSTER_FRAME_RING_SLOTS];
	unsigned int slot;

	reset();
	cluster_frame_ring_init(&ring);
	memset(seq, 0, sizeof(seq));

	/* Fill the ring; nothing has reached the panel yet. */
	for (unsigned int i = 0; i < CLUSTER_FRAME_RING_SLOTS; i++) {
		slot = cluster_frame_ring_next_slot(&ring);
		seq[slot] = publish(0x81600000u + i, 1);
	}
	slot = cluster_frame_ring_next_slot(&ring);
	zassert_not_equal(seq[slot], 0, "the ring has wrapped onto a used slot");
	zassert_false(cluster_frame_ring_shown(&ring) > seq[slot],
		      "with nothing shown, no buffer has been released");

	/* The M7 shows exactly the frame this slot holds: still not free --
	 * that IS the buffer the panel is scanning. */
	cluster_frame_ring_set_shown(&ring, seq[slot]);
	zassert_false(cluster_frame_ring_shown(&ring) > seq[slot],
		      "the buffer on the panel is not free");

	/* One frame later, something else is on the panel, so it is. */
	cluster_frame_ring_set_shown(&ring, seq[slot] + 1u);
	zassert_true(cluster_frame_ring_shown(&ring) > seq[slot],
		     "once the panel moved past it, the buffer is ours again");
}

/*
 * And why the rule cannot be replaced by "three slots is enough". Three slots
 * are enough only while the consumer keeps up. A consumer that falls behind --
 * a slow composite, a missed vblank -- walks the producer straight onto the
 * buffer being scanned out, and the ring geometry alone never notices.
 */
ZTEST(frame_ring, test_three_slots_alone_do_not_protect_a_lagging_panel)
{
	uint32_t seq[CLUSTER_FRAME_RING_SLOTS];
	unsigned int collisions = 0;
	unsigned int slot;

	reset();
	cluster_frame_ring_init(&ring);
	memset(seq, 0, sizeof(seq));

	/* The panel stays two frames behind throughout. */
	for (unsigned int i = 1; i <= 3u * CLUSTER_FRAME_RING_SLOTS; i++) {
		slot = cluster_frame_ring_next_slot(&ring);
		if (seq[slot] != 0u && !(cluster_frame_ring_shown(&ring) > seq[slot])) {
			collisions++;
		}
		seq[slot] = publish(0x81600000u + i, 1);
		if (ring.produced > 2u) {
			cluster_frame_ring_set_shown(&ring, ring.produced - 2u);
		}
	}
	zassert_true(collisions > 0,
		     "a producer that ignores `shown` does reuse a live buffer; "
		     "that is why next_buffer() waits");
}


/*
 * The consumer may blend straight into the buffer it was handed -- that is
 * what lets the M7 meet 60 Hz, because the alternative is a 4 MiB copy every
 * frame. The price is that the buffer comes back changed, so a producer that
 * would otherwise keep pixels between frames has to be told.
 *
 * Told through the ring rather than through a build option, because the two
 * halves are built separately and an option would let them disagree in
 * silence: a producer redrawing only what changed on top of somebody else's
 * safety layer leaves that layer smeared across its own frame.
 */
ZTEST(frame_ring, test_the_consumer_says_whether_it_writes_the_buffer)
{
	reset();
	/* An unattached page claims nothing, whatever bits happen to be in it. */
	ring.consumer_writes = 1u;
	zassert_false(cluster_frame_ring_consumer_writes(&ring),
		      "no ring here, so no promise either");

	/* A page nobody has written yet, so that "never said" means what it
	 * says -- the leftover bit above was the point of the check before it.
	 */
	reset();
	cluster_frame_ring_init(&ring);
	zassert_false(cluster_frame_ring_consumer_writes(&ring),
		      "a consumer that never said is assumed not to");

	cluster_frame_ring_declare_writes(&ring, true);
	zassert_true(cluster_frame_ring_consumer_writes(&ring));

	/*
	 * And a producer restart must not erase it: the M7 goes on
	 * compositing into these buffers across an A53 reboot, and a producer
	 * that came back believing otherwise would redraw partially into a
	 * frame the safety layer is already in.
	 */
	cluster_frame_ring_init(&ring);
	zassert_true(cluster_frame_ring_consumer_writes(&ring),
		     "init() must leave the consumer's own word alone");

	cluster_frame_ring_declare_writes(&ring, false);
	zassert_false(cluster_frame_ring_consumer_writes(&ring));
}

ZTEST(frame_ring, test_the_layout_is_the_one_both_sides_were_told)
{
	/*
	 * The A53 side may be built from another repository and another
	 * compiler. These are the offsets docs/integration.md publishes; if
	 * one moves, the two cores stop understanding each other, and they
	 * would do it silently.
	 */
	zassert_equal(offsetof(struct cluster_frame_ring, magic), 0, "magic");
	zassert_equal(offsetof(struct cluster_frame_ring, version), 4, "version");
	zassert_equal(offsetof(struct cluster_frame_ring, slots), 8, "slots");
	zassert_equal(offsetof(struct cluster_frame_ring, produced), 12, "produced");
	zassert_equal(offsetof(struct cluster_frame_ring, slot), 16, "slot[]");
	zassert_equal(sizeof(struct cluster_frame), 32, "the message itself");
	zassert_equal(offsetof(struct cluster_frame_ring, a53_alive),
		      16 + CLUSTER_FRAME_RING_SLOTS * sizeof(struct cluster_frame), "a53_alive");
	/* Appended after version 1 shipped, so it must stay at the end: an A53
	 * built against the older header still reads every field before it.
	 */
	zassert_equal(offsetof(struct cluster_frame_ring, consumer_writes),
		      offsetof(struct cluster_frame_ring, a53_alive) + 12, "consumer_writes");
	/* Version 4 appended the producer's session, last for the same reason. */
	zassert_equal(offsetof(struct cluster_frame_ring, session),
		      sizeof(struct cluster_frame_ring) - 4, "session is last");
	zassert_true(sizeof(struct cluster_frame_ring) <= 4096,
		     "the ring has one page of non-cacheable DDR");
	zassert_equal(CLUSTER_FRAME_RING_MAGIC, 0x374d5246u, "'FRM7'");
}

/* ------------------------------------------- the M7's page (version 3) */

/* The ring and the page share one 4 KiB page, as they do in DDR. */
static union {
	struct cluster_frame_ring ring;
	uint8_t bytes[4096];
} shared_page;

ZTEST(frame_ring, test_the_m7_page_layout_is_pinned)
{
	/* Both cores, two compilers, two word sizes: these are the offsets
	 * platform/fw_imx8mp/docs/route3-vehicle-and-background.md publishes. */
	zassert_equal(CLUSTER_M7_PAGE_OFFSET, 0x800u);
	zassert_equal(sizeof(struct cluster_m7_page), 160);
	zassert_equal(offsetof(struct cluster_m7_page, bg), 32);
	zassert_equal(offsetof(struct cluster_m7_page, vehicle), 96);
	zassert_equal(offsetof(struct cluster_background, state), 0);
	zassert_equal(offsetof(struct cluster_background, pa_lo), 8);
	zassert_equal(offsetof(struct cluster_background, checksum), 40);
	zassert_equal(offsetof(struct cluster_vehicle_state, gen), 0);
	zassert_equal(offsetof(struct cluster_vehicle_state, speed_kmh_x10), 8);
	zassert_equal(offsetof(struct cluster_vehicle_state, valid), 36);
	zassert_equal(offsetof(struct cluster_vehicle_state, source), 48);
	zassert_equal(CLUSTER_M7_PAGE_MAGIC, 0x4750374du, "'M7PG'");
	zassert_equal(CLUSTER_FRAME_RING_VERSION, 4u);
}

ZTEST(frame_ring, test_the_page_is_not_there_until_the_m7_says_so)
{
	volatile struct cluster_m7_page *p = cluster_m7_page_of(&shared_page.ring);
	struct cluster_vehicle_state v;
	struct cluster_background b;

	memset(&shared_page, 0, sizeof(shared_page));
	zassert_false(cluster_m7_page_ok(p), "a zeroed page is no page");

	/* Whatever the last boot left: the init clears it. */
	memset(&shared_page.bytes[CLUSTER_M7_PAGE_OFFSET], 0x5a, sizeof(struct cluster_m7_page));
	cluster_m7_page_init(p);
	zassert_true(cluster_m7_page_ok(p));
	zassert_false(cluster_vehicle_read(p, &v), "no state before the first publish");
	zassert_false(cluster_background_read(p, &b), "no background before it is rendered");
	zassert_equal(b.state, CLUSTER_BG_NONE);

	/* An M7 that speaks another ring version is not one this A53 can use. */
	p->ring_version = 2u;
	zassert_false(cluster_m7_page_ok(p));
}

ZTEST(frame_ring, test_the_page_does_not_touch_the_ring)
{
	volatile struct cluster_m7_page *p = cluster_m7_page_of(&shared_page.ring);
	struct cluster_vehicle_state v = { .speed_kmh_x10 = 1234 };

	memset(&shared_page, 0, sizeof(shared_page));
	cluster_frame_ring_init(&shared_page.ring);
	cluster_m7_page_init(p);
	cluster_vehicle_publish(p, &v);
	zassert_true(cluster_frame_ring_attached(&shared_page.ring));
	zassert_equal(shared_page.ring.produced, 0);

	/* ...and the other way round: a producer's init leaves the page. */
	cluster_frame_ring_init(&shared_page.ring);
	zassert_true(cluster_m7_page_ok(p));
	zassert_equal(p->vehicle.speed_kmh_x10, 1234);
}

ZTEST(frame_ring, test_vehicle_state_round_trip_and_sequence)
{
	volatile struct cluster_m7_page *p = cluster_m7_page_of(&shared_page.ring);
	struct cluster_vehicle_state in = {
		.time_ms = 4242,
		.speed_kmh_x10 = 1015,
		.engine_rpm = 3200,
		.gear = -1,
		.fuel_ml = 2500,
		.fuel_tank_ml = 4000,
		.odometer_m = 123456,
		.trip_m = 789,
		.valid = CLUSTER_VEHICLE_VALID_SPEED | CLUSTER_VEHICLE_VALID_GEAR,
		.lamps = CLUSTER_VEHICLE_LAMP_TURN_LEFT | CLUSTER_VEHICLE_LAMP_BLINK_ON,
		.warnings = CLUSTER_WARN_FUEL_LOW,
		.source = CLUSTER_VEHICLE_SOURCE_DEMO,
		.gen = 999u, /* ignored: the page owns the count */
	};
	struct cluster_vehicle_state out = {0};

	memset(&shared_page, 0, sizeof(shared_page));
	cluster_m7_page_init(p);
	cluster_vehicle_publish(p, &in);
	zassert_true(cluster_vehicle_read(p, &out));
	zassert_equal(out.gen, 2u, "first publish: even, non-zero");
	zassert_equal(out.time_ms, 4242);
	zassert_equal(out.speed_kmh_x10, 1015);
	zassert_equal(out.engine_rpm, 3200);
	zassert_equal(out.gear, -1);
	zassert_equal(out.fuel_ml, 2500);
	zassert_equal(out.fuel_tank_ml, 4000);
	zassert_equal(out.odometer_m, 123456);
	zassert_equal(out.trip_m, 789);
	zassert_equal(out.valid, in.valid);
	zassert_equal(out.lamps, in.lamps);
	zassert_equal(out.warnings, CLUSTER_WARN_FUEL_LOW);
	zassert_equal(out.source, CLUSTER_VEHICLE_SOURCE_DEMO);

	in.speed_kmh_x10 = 1020;
	cluster_vehicle_publish(p, &in);
	zassert_true(cluster_vehicle_read(p, &out));
	zassert_equal(out.gen, 4u, "+2 per publish");
	zassert_equal(out.speed_kmh_x10, 1020);
}

ZTEST(frame_ring, test_a_record_being_written_is_not_read)
{
	volatile struct cluster_m7_page *p = cluster_m7_page_of(&shared_page.ring);
	struct cluster_vehicle_state in = { .speed_kmh_x10 = 500 };
	struct cluster_vehicle_state out = { .speed_kmh_x10 = -7 };

	memset(&shared_page, 0, sizeof(shared_page));
	cluster_m7_page_init(p);
	cluster_vehicle_publish(p, &in);

	/* The M7 stopped (or was reset) halfway through the next update: an
	 * odd generation. The reader must not take the half-written record,
	 * and must say so rather than hand back what it had. */
	p->vehicle.gen = 3u;
	p->vehicle.speed_kmh_x10 = 999;
	zassert_false(cluster_vehicle_read(p, &out));
	zassert_equal(out.speed_kmh_x10, -7, "the caller's copy is left alone");

	/* The writer recovers on its next publish, from the odd count. */
	in.speed_kmh_x10 = 600;
	cluster_vehicle_publish(p, &in);
	zassert_true(cluster_vehicle_read(p, &out));
	zassert_equal(out.gen, 4u);
	zassert_equal(out.speed_kmh_x10, 600);
}

ZTEST(frame_ring, test_background_is_ready_only_when_described)
{
	volatile struct cluster_m7_page *p = cluster_m7_page_of(&shared_page.ring);
	struct cluster_background b = {
		.state = CLUSTER_BG_READY,
		.gen = 1,
		.pa_lo = 0x83008000u,
		.width = 1280,
		.height = 800,
		.stride_bytes = 5120,
		.format = 0x7,
		.bytes = 5120 * 800,
		.checksum = 0xdeadbeefu,
	};
	struct cluster_background out = {0};

	memset(&shared_page, 0, sizeof(shared_page));
	cluster_m7_page_init(p);
	cluster_background_publish(p, &b);
	zassert_true(cluster_background_read(p, &out));
	zassert_equal(out.pa_lo, 0x83008000u);
	zassert_equal(out.bytes, 5120u * 800u);
	zassert_equal(out.checksum, 0xdeadbeefu);

	b.state = CLUSTER_BG_FAILED;
	cluster_background_publish(p, &b);
	zassert_false(cluster_background_read(p, &out));
	zassert_equal(out.state, CLUSTER_BG_FAILED, "and says why");
}

ZTEST_SUITE(frame_ring, NULL, NULL, NULL, NULL, NULL);
