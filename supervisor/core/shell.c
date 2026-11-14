/* SPDX-License-Identifier: Apache-2.0 */
/* operator shell for the Supervisor */

#include "supervisor.h"
#if defined(CONFIG_MCUI_M7_BOOT)
#include "m7_boot.h"
#endif
#include <zephyr/shell/shell.h>
#include <zephyr/sys/sys_heap.h>
#include <stdlib.h>
#include <string.h>

static int cmd_app_list(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	for (int i = 0; i < MCUI_MAX_APPS; i++) {
		struct app_slot *s = app_slot_get(i);

		shell_print(sh, "slot %d: %-12s %-12s v%u.%u.%u faults=%u restarts=%u exits=%u frames=%u "
			    "caps=0x%02llx src=%s%s",
			    i, s->state == CLUSTER_APP_EMPTY ? "-" : s->manifest.app_id,
			    app_state_name(s->state), s->manifest.version[0], s->manifest.version[1],
			    s->manifest.version[2], s->fault_count, s->restart_count, s->clean_exits,
			    s->frames_presented, (unsigned long long)s->caps, s->source,
			    s->trial ? " [trial]" : "");
	}
	return 0;
}

static int cmd_app_load(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_error(sh, "usage: app load <embedded-variant>");
		return -EINVAL;
	}
	const struct embedded_pkg *p = embedded_pkg_find(argv[1]);

	if (p == NULL) {
		shell_error(sh, "no embedded package '%s'", argv[1]);
		return -ENOENT;
	}
	struct app_slot *s = app_slot_alloc_free();

	if (s == NULL) {
		shell_error(sh, "no free slot");
		return -ENOSPC;
	}
	char src[48];

	snprintk(src, sizeof(src), "embedded:%s", argv[1]);
	int rc = app_load(s, p->data, p->len, src);

	if (rc == 0) {
		rc = app_start(s);
	}
	shell_print(sh, "load %s -> %d (%s)", argv[1], rc, app_state_name(s->state));
	if (rc != 0 && s->state == CLUSTER_APP_REJECTED) {
		app_unload(s);
	}
	return 0;
}

static struct app_slot *find_or_err(const struct shell *sh, const char *id)
{
	struct app_slot *s = app_slot_by_id(id);

	if (s == NULL) {
		shell_error(sh, "no app '%s'", id);
	}
	return s;
}

static int cmd_app_stop(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		return -EINVAL;
	}
	struct app_slot *s = find_or_err(sh, argv[1]);

	if (s) {
		app_request_terminate(s, 500);
		shell_print(sh, "%s: %s", argv[1], app_state_name(s->state));
	}
	return 0;
}

static int cmd_app_unload(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		return -EINVAL;
	}
	struct app_slot *s = find_or_err(sh, argv[1]);

	if (s) {
		app_unload(s);
		shell_print(sh, "%s: unloaded", argv[1]);
	}
	return 0;
}

static int cmd_app_start(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		return -EINVAL;
	}
	struct app_slot *s = find_or_err(sh, argv[1]);

	if (s) {
		int rc = 0;

		if (s->state == CLUSTER_APP_STOPPED && s->pkg_buf) {
			rc = app_load(s, s->pkg_buf, s->pkg_len, s->source);
		}
		if (rc == 0) {
			rc = app_start(s);
		}
		shell_print(sh, "%s: start -> %d (%s)", argv[1], rc, app_state_name(s->state));
	}
	return 0;
}

static int cmd_app_focus(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		return -EINVAL;
	}
	struct app_slot *s = find_or_err(sh, argv[1]);

	if (s) {
		display_set_focus(s);
		shell_print(sh, "focus -> %s", argv[1]);
	}
	return 0;
}

static int cmd_stats(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	struct app_runtime_stats st;
	struct display_stats ds;

	app_runtime_stats(&st);
	display_get_stats(&ds);
	shell_print(sh, "loads ok=%u failed=%u reclaims=%u stacks_in_use=%u", st.loads_ok,
		    st.loads_failed, st.reclaims, st.stacks_in_use);
#if defined(CONFIG_MCUI_RICH_UI_SLINT)
	if (rich_ui_active()) {
		uint32_t drawn, skipped, faults;

		rich_ui_get_stats(&drawn, &skipped, &faults);
		shell_print(sh, "rich ui frames drawn=%u skipped=%u faults=%u", drawn, skipped, faults);
	}
#endif
	shell_print(sh, "display composited=%u app_frames=%u stalls=%u fallbacks=%u front_busy=%u",
		    ds.composited_frames, ds.app_frames_used, ds.hw_stalls,
		    ds.hw_stall_fallbacks, ds.front_busy);
#if defined(CONFIG_SYS_HEAP_RUNTIME_STATS)
	extern struct k_heap _system_heap;
	struct sys_memory_stats hs;

	if (sys_heap_runtime_stats_get(&_system_heap.heap, &hs) == 0) {
		shell_print(sh, "system heap free=%zu allocated=%zu max_allocated=%zu", hs.free_bytes,
			    hs.allocated_bytes, hs.max_allocated_bytes);
	}
#endif
	shell_print(sh, "supervisor state=%u heartbeat=%u uptime=%lld ms", supervisor_state(),
		    supervisor_heartbeat_counter(), k_uptime_get());
#if defined(CONFIG_MCUI_LINK_IPM)
	uint32_t pf, kf;

	platform_link_get_tx_stats(&pf, &kf);
	shell_print(sh, "link tx: ring pushes failed=%u mailbox kicks failed=%u", pf, kf);
#endif
#if defined(CONFIG_MCUI_LINK_NONE)
	shell_print(sh, "link: none (stub), frames dropped=%u", platform_link_frames_dropped());
#endif
#if defined(CONFIG_MCUI_LINK_RING)
	char ring_line[256];

	platform_link_ring_describe(ring_line, sizeof(ring_line));
	shell_print(sh, "%s", ring_line);
#endif
#if defined(CONFIG_MCUI_M7_BOOT)
	char m7_line[320];

	m7_boot_describe(m7_line, sizeof(m7_line));
	shell_print(sh, "%s", m7_line);
#endif
	return 0;
}

/* ---- sd ---- */
#if defined(CONFIG_MCUI_SD_STORE)

static void sd_line(const char *line, void *arg)
{
	shell_print((const struct shell *)arg, "%s", line);
}

static int cmd_sd_ls(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	return sd_store_list(sd_line, (void *)sh);
}

static int cmd_sd_stage(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 4) {
		shell_error(sh, "usage: sd stage <embedded-variant> <app_id> <a|b>");
		return -EINVAL;
	}
	int rc = sd_store_stage(argv[1], argv[2], argv[3][0]);

	shell_print(sh, "stage -> %d", rc);
	return 0;
}

static int cmd_sd_activate(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 3) {
		return -EINVAL;
	}
	shell_print(sh, "activate -> %d", sd_store_activate(argv[1], argv[2][0]));
	return 0;
}

static int cmd_sd_reload(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		return -EINVAL;
	}
	shell_print(sh, "reload -> %d", sd_store_reload(argv[1]));
	return 0;
}

static int cmd_sd_boot(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	shell_print(sh, "booted %d app(s)", sd_store_boot_apps());
	return 0;
}

#endif /* CONFIG_MCUI_SD_STORE */

static int cmd_embedded(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	for (size_t i = 0; i < mcui_embedded_pkgs_count; i++) {
		shell_print(sh, "%-20s %zu B", mcui_embedded_pkgs[i].name, mcui_embedded_pkgs[i].len);
	}
	return 0;
}

/* ---- platform inputs ---- */
#if defined(CONFIG_MCUI_LINK_SIM) || defined(CONFIG_MCUI_LINK_IPM)
static bool onoff(const char *s)
{
	return strcmp(s, "on") == 0 || strcmp(s, "in") == 0 || strcmp(s, "1") == 0;
}

#if defined(CONFIG_MCUI_LINK_IPM)
/* On the real board the inputs live on the R5F: the shell keeps the last
 * override it sent (starting from the firmware's own defaults) and sends the
 * whole set again after each edit. */
static struct plat_inputs ipm_inputs = {
	.ignition = true, .simulator_connected = true, .lead_attached = 0x7,
	.sim_heart_rate = 72, .sim_spo2 = 97,
};

static void platform_sim_get_inputs(struct plat_inputs *out)
{
	*out = ipm_inputs;
}

static void platform_sim_set_inputs(const struct plat_inputs *in)
{
	ipm_inputs = *in;
	platform_link_send_inputs(in);
}
#endif

static int cmd_plat(const struct shell *sh, size_t argc, char **argv)
{
	struct plat_inputs in;

	platform_sim_get_inputs(&in);
	if (argc < 2 || strcmp(argv[1], "show") == 0) {
		struct cluster_snapshot snap;

		platform_link_get_snapshot(&snap);
		shell_print(sh, "ignition=%d accel=%d nozzle=%d blink=%d%d | sim=%d leads=0x%x hr=%u spo2=%u",
			    in.ignition, in.accel_pct, in.nozzle_inserted, in.indicator_left,
			    in.indicator_right, in.simulator_connected, in.lead_attached,
			    in.sim_heart_rate, in.sim_spo2);
		shell_print(sh, "snapshot gen=%u input_gen=%u warnings=0x%x a53_alive=%u bg_opaque=%u safety_frame=%u scene=%u",
			    snap.gen, snap.input_gen, snap.warnings, snap.a53_alive,
			    snap.safety_bg_opaque, snap.safety_frame, snap.scene);
		for (int i = 0; i < CLUSTER_SENSOR_COUNT; i++) {
			shell_print(sh, "  sensor %2d = %8d %s", i, snap.sensors[i].value,
				    (snap.sensors[i].flags & CLUSTER_SENSOR_VALID) ? "valid" :
				    (snap.sensors[i].flags & CLUSTER_SENSOR_STALE) ? "STALE" : "invalid");
		}
		return 0;
	}
	if (argc < 3) {
		shell_error(sh, "usage: plat <ignition|accel|nozzle|blink|sim|lead|hr|spo2|fuel> <value>");
		return -EINVAL;
	}
	if (strcmp(argv[1], "ignition") == 0) {
		in.ignition = onoff(argv[2]);
	} else if (strcmp(argv[1], "accel") == 0) {
		in.accel_pct = (int8_t)atoi(argv[2]);
	} else if (strcmp(argv[1], "nozzle") == 0) {
		in.nozzle_inserted = onoff(argv[2]);
	} else if (strcmp(argv[1], "blink") == 0) {
		in.indicator_left = argv[2][0] == 'l';
		in.indicator_right = argv[2][0] == 'r';
	} else if (strcmp(argv[1], "sim") == 0) {
		in.simulator_connected = onoff(argv[2]);
	} else if (strcmp(argv[1], "lead") == 0 && argc >= 4) {
		int n = atoi(argv[2]);

		if (onoff(argv[3])) {
			in.lead_attached |= BIT(n);
		} else {
			in.lead_attached &= ~BIT(n);
		}
	} else if (strcmp(argv[1], "hr") == 0) {
		in.sim_heart_rate = (uint16_t)atoi(argv[2]);
	} else if (strcmp(argv[1], "spo2") == 0) {
		in.sim_spo2 = (uint8_t)atoi(argv[2]);
#if defined(CONFIG_MCUI_LINK_SIM)
	} else if (strcmp(argv[1], "fuel") == 0) {
		/* test hook: set the tank directly (the demo uses drive/nozzle) */
		platform_sim_state()->fuel_ml = atoi(argv[2]);
		platform_sim_state()->input_gen++;
		shell_print(sh, "fuel set to %d mL", atoi(argv[2]));
		return 0;
#endif
	} else {
		shell_error(sh, "unknown input");
		return -EINVAL;
	}
	platform_sim_set_inputs(&in);
	shell_print(sh, "ok");
	return 0;
}
#endif

/* ---- display ---- */

static int cmd_display_dump(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	const uint16_t *fb = display_output_fb();
	static const char ramp[] = " .:-=+*#%@";
	char line[PLAT_DISPLAY_W / 8 + 1];

	for (int y = 0; y < PLAT_DISPLAY_H; y += 16) {
		for (int x = 0; x < PLAT_DISPLAY_W; x += 8) {
			uint16_t p = fb[y * PLAT_DISPLAY_W + x];
			int lum = ((p >> 11) * 8 + ((p >> 5) & 0x3F) * 4 + (p & 0x1F) * 8) / 3;

			line[x / 8] = ramp[MIN(lum * 10 / 256, 9)];
		}
		line[PLAT_DISPLAY_W / 8] = '\0';
		shell_print(sh, "%s", line);
	}
	return 0;
}

static int cmd_touch(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 3) {
		return -EINVAL;
	}
	int x = atoi(argv[1]), y = atoi(argv[2]);
	const char *phase = argc > 3 ? argv[3] : NULL;

	if (phase && strcmp(phase, "down") == 0) {
		display_push_touch(CLUSTER_INPUT_TOUCH_DOWN, x, y);
	} else if (phase && strcmp(phase, "up") == 0) {
		display_push_touch(CLUSTER_INPUT_TOUCH_UP, x, y);
	} else {
		display_push_touch(CLUSTER_INPUT_TOUCH_DOWN, x, y);
		display_push_touch(CLUSTER_INPUT_TOUCH_UP, x, y);
	}
	shell_print(sh, "touch %d,%d", x, y);
	return 0;
}

#if defined(CONFIG_MCUI_R5_BOOT)
static int cmd_r5_start(const struct shell *sh, size_t argc, char **argv)
{
	uintptr_t pa = CONFIG_MCUI_R5_TCM_BLOB_ADDR;

	if (argc > 1) {
		pa = (uintptr_t)strtoul(argv[1], NULL, 0);
	}
	int rc = r5_boot_start(pa);

	shell_print(sh, "r5 start: %d (running=%d)", rc, r5_boot_is_running());
	return 0;
}
#endif

SHELL_STATIC_SUBCMD_SET_CREATE(sub_app,
	SHELL_CMD(list, NULL, "list slots", cmd_app_list),
	SHELL_CMD(load, NULL, "load <embedded-variant> directly (bypasses SD)", cmd_app_load),
	SHELL_CMD(start, NULL, "start <app_id>", cmd_app_start),
	SHELL_CMD(stop, NULL, "stop <app_id> (terminate request, then force)", cmd_app_stop),
	SHELL_CMD(unload, NULL, "unload <app_id>", cmd_app_unload),
	SHELL_CMD(focus, NULL, "focus <app_id> on the display", cmd_app_focus),
	SHELL_SUBCMD_SET_END);
SHELL_STATIC_SUBCMD_SET_CREATE(sub_sd,
#if defined(CONFIG_MCUI_SD_STORE)
	SHELL_CMD(ls, NULL, "list the SD card", cmd_sd_ls),
	SHELL_CMD(stage, NULL, "stage <variant> <app_id> <a|b>", cmd_sd_stage),
	SHELL_CMD(activate, NULL, "activate <app_id> <a|b> (starts trial)", cmd_sd_activate),
	SHELL_CMD(reload, NULL, "reload <app_id> from SD", cmd_sd_reload),
	SHELL_CMD(boot, NULL, "boot all apps from SD", cmd_sd_boot),
#endif
	SHELL_CMD(embedded, NULL, "list embedded package variants", cmd_embedded),
	SHELL_SUBCMD_SET_END);
SHELL_STATIC_SUBCMD_SET_CREATE(sub_display,
	SHELL_CMD(dump, NULL, "ASCII dump of the composited frame", cmd_display_dump),
	SHELL_SUBCMD_SET_END);
SHELL_STATIC_SUBCMD_SET_CREATE(sub_mcui,
#if defined(CONFIG_MCUI_R5_BOOT)
	SHELL_CMD(r5, NULL, "r5 [tcm_blob_pa]: start the MCU R5F via TISCI", cmd_r5_start),
#endif
	SHELL_CMD(app, &sub_app, "application control", NULL),
	SHELL_CMD(sd, &sub_sd, "SD card store", NULL),
	SHELL_CMD(display, &sub_display, "display", NULL),
	SHELL_CMD(touch, NULL, "touch <x> <y> [down|up]", cmd_touch),
	SHELL_CMD(stats, NULL, "runtime statistics", cmd_stats),
#if defined(CONFIG_MCUI_LINK_SIM) || defined(CONFIG_MCUI_LINK_IPM)
	SHELL_CMD(plat, NULL, "platform (R5F) inputs: show | <input> <value>", cmd_plat),
#endif
	SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(mcui, &sub_mcui, "Application supervisor", NULL);
