/* SPDX-License-Identifier: Apache-2.0 */
/* demo input overrides and status for the R5F firmware */
#include "fw.h"
#include <zephyr/shell/shell.h>
#include <stdlib.h>
#include <string.h>

static struct plat_inputs cur;
static bool have_cur;

static bool onoff(const char *s)
{
	return strcmp(s, "on") == 0 || strcmp(s, "in") == 0 || strcmp(s, "1") == 0;
}

static int cmd_show(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	struct plat *p = fw_plat();

	fw_plat_lock();
	shell_print(sh, "a53=%s rich_ui=%d apps=%u hb=%u warnings=0x%x input_gen=%u safety_frame=%u",
		    p->a53_alive ? "alive" : "LOST", plat_rich_ui_alive(p), p->n_apps, p->hb_counter,
		    p->snap.warnings, p->input_gen, p->safety_frame);
	shell_print(sh, "fuel=%d mL speed=%d.%d km/h gear=%d rpm=%d | hr=%d spo2=%d leads=0x%x",
		    p->fuel_ml, p->speed_kmh_x10 / 10, p->speed_kmh_x10 % 10, p->gear, p->rpm,
		    p->heart_rate, p->spo2, p->in.lead_attached);
	for (int i = 0; i < CLUSTER_SENSOR_COUNT; i++) {
		char v[16];

		plat_format_value(&p->snap.sensors[i], 1, v, sizeof(v));
		shell_print(sh, "  sensor %2d = %s", i, v);
	}
	fw_plat_unlock();
	return 0;
}

static int cmd_set(const struct shell *sh, size_t argc, char **argv)
{
	if (!have_cur) {
		fw_inputs_read(&cur);
		have_cur = true;
	}
	if (argc < 3) {
		shell_error(sh, "usage: plat set <ignition|accel|nozzle|blink|sim|lead|hr|spo2> <value> [lead: <n> <on|off>]");
		return -EINVAL;
	}
	if (strcmp(argv[1], "ignition") == 0) {
		cur.ignition = onoff(argv[2]);
	} else if (strcmp(argv[1], "accel") == 0) {
		cur.accel_pct = (int8_t)atoi(argv[2]);
		fw_inputs_demo_manual(); /* operator takes the pedal; 'plat demo on' resumes auto */
	} else if (strcmp(argv[1], "nozzle") == 0) {
		cur.nozzle_inserted = onoff(argv[2]);
	} else if (strcmp(argv[1], "blink") == 0) {
		cur.indicator_left = argv[2][0] == 'l';
		cur.indicator_right = argv[2][0] == 'r';
	} else if (strcmp(argv[1], "sim") == 0) {
		cur.simulator_connected = onoff(argv[2]);
	} else if (strcmp(argv[1], "lead") == 0 && argc >= 4) {
		int n = atoi(argv[2]);

		cur.lead_attached = onoff(argv[3]) ? (cur.lead_attached | BIT(n)) : (cur.lead_attached & ~BIT(n));
	} else if (strcmp(argv[1], "hr") == 0) {
		cur.sim_heart_rate = (uint16_t)atoi(argv[2]);
	} else if (strcmp(argv[1], "spo2") == 0) {
		cur.sim_spo2 = (uint8_t)atoi(argv[2]);
	} else {
		shell_error(sh, "unknown input");
		return -EINVAL;
	}
	fw_inputs_override(&cur, true);
	shell_print(sh, "ok (override active; 'plat release' returns to physical inputs)");
	return 0;
}

static int cmd_demo(const struct shell *sh, size_t argc, char **argv)
{
	if (argc > 1) {
		fw_inputs_demo_enable(strcmp(argv[1], "on") == 0);
	}
	shell_print(sh, "demo autopilot (auto refuel): %s", fw_inputs_demo_enabled() ? "on" : "off");
	return 0;
}

static int cmd_scene(const struct shell *sh, size_t argc, char **argv)
{
	struct plat *p = fw_plat_get();

	if (argc > 1) {
		if (strcmp(argv[1], "auto") == 0) {
			p->scene_override = -1;
		} else if (strcmp(argv[1], "cluster") == 0) {
			p->scene_override = PLAT_SCENE_CLUSTER;
		} else if (strcmp(argv[1], "medical") == 0) {
			p->scene_override = PLAT_SCENE_MEDICAL;
		} else {
			shell_error(sh, "usage: plat scene auto|cluster|medical");
			return -EINVAL;
		}
	}
	shell_print(sh, "scene: %s (%s)", plat_scene(p) == PLAT_SCENE_MEDICAL ? "medical" : "cluster",
		    p->scene_override < 0 ? "auto" : "forced");
	return 0;
}

static int cmd_release(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	fw_inputs_override(NULL, false);
	have_cur = false;
	shell_print(sh, "physical inputs");
	return 0;
}

#if defined(CONFIG_MCUI_FW_DISPLAY_DSS)
#include <mcui/am62p_dss.h>
#include "compositor.h"
static int cmd_dss(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	uint32_t sf = 0;
	struct am62p_dss_stats st = {0};
	struct cluster_frame f = {0};

	fw_display_stats(&sf, &st, &f);
	shell_print(sh, "safety frames=%u vsyncs=%u app_frames=%u underflows=%u sync_lost=%u go_timeouts=%u app_plane=%d",
		    sf, st.vsyncs, st.app_frames, st.underflows, st.sync_lost, st.go_timeouts,
		    st.app_plane_enabled);
	shell_print(sh, "last A53 frame: pa=0x%llx %ux%u stride=%u fmt=0x%x seq=%u alive=%u",
		    (unsigned long long)f.pa, f.width, f.height, f.stride_bytes, f.format, f.seq,
		    f.app_alive);
	struct fw_link_stats ls;

	fw_link_get_stats(&ls);
	shell_print(sh, "link: doorbells=%u drains=%u frames_rx=%u skipped=%u go_waits=%u", ls.doorbells,
		    ls.drains, ls.frames_rx, ls.frames_skipped, st.go_waits);
	shell_print(sh, "safety: flips=%u render_deferred=%u", st.safety_flips,
		    fw_display_render_deferred());
	const char *fp_state;
	uint32_t fp_ms;

	fw_display_first_picture(&fp_state, &fp_ms);
	shell_print(sh, "first picture: %s, backlight on at %u ms", fp_state, fp_ms);
	shell_print(sh, "link: hb_rx=%u max_hb_gap=%u ms max_drain_gap=%u ms", ls.hb_rx, ls.max_hb_gap_ms,
		    ls.max_drain_gap_ms);
	struct fw_comp_stats cs;

	fw_comp_get_stats(&cs);
	shell_print(sh, "engine: presents=%u refused=%u (last %d, layer %u, reasons 0x%x) presented=%u "
		    "dropped=%u latch_timeouts=%u poll_errors=%u tag_overruns=%u",
		    cs.presents, cs.present_failures, cs.last_error.status, cs.last_error.layer,
		    cs.last_error.reasons, cs.presented, cs.dropped, cs.latch_timeouts,
		    cs.poll_errors, cs.tag_overruns);
	return 0;
}
#endif

SHELL_STATIC_SUBCMD_SET_CREATE(sub_plat,
	SHELL_CMD(show, NULL, "model and sensor state", cmd_show),
	SHELL_CMD(demo, NULL, "demo [on|off]: auto refuel when empty and stopped", cmd_demo),
	SHELL_CMD(scene, NULL, "scene [auto|cluster|medical]: safety layer design", cmd_scene),
	SHELL_CMD(set, NULL, "override an input: set <input> <value>", cmd_set),
	SHELL_CMD(release, NULL, "return to physical inputs", cmd_release),
#if defined(CONFIG_MCUI_FW_DISPLAY_DSS)
	SHELL_CMD(dss, NULL, "DSS statistics and last A53 frame", cmd_dss),
#endif
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(plat, &sub_plat, "Platform firmware", NULL);
