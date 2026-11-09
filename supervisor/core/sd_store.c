/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * SD card application store: A/B slots per app, boot configuration,
 * trial/rollback, per-app persistent data.  Layout:
 *
 *   /SD:/apps/<app_id>/a/app.pkg
 *   /SD:/apps/<app_id>/b/app.pkg
 *   /SD:/apps/<app_id>/boot.cfg      active=a tries=0 trial=0
 *   /SD:/data/<app_id>/<key>
 *
 * On QEMU the "SD card" is a FAT file system on a RAM disk that is
 * provisioned from packages embedded in the image at first boot.  Staging a
 * different embedded variant into a slot is the equivalent of the operator
 * swapping files on the card.
 */

#include "supervisor.h"
#include <zephyr/fs/fs.h>
#include <zephyr/logging/log.h>
#include <ff.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>

LOG_MODULE_REGISTER(sd_store, CONFIG_MCUI_LOG_LEVEL);

#define MNT "/SD:"
#define APPS_DIR MNT "/apps"
#define DATA_DIR MNT "/data"
#define PKG_MAX_BYTES (4 * 1024 * 1024)

static FATFS fat_fs;
static struct fs_mount_t mp = {
	.type = FS_FATFS,
	.mnt_point = MNT,
	.fs_data = &fat_fs,
};

struct boot_cfg {
	char active;
	int tries;
	int trial;
};

static int mkdir_one(const char *path)
{
	struct fs_dirent st;

	if (fs_stat(path, &st) == 0) {
		return st.type == FS_DIR_ENTRY_DIR ? 0 : -ENOTDIR;
	}
	return fs_mkdir(path);
}

static int mkdir_p(const char *path)
{
	char tmp[96];
	size_t n = strlen(path);

	if (n >= sizeof(tmp)) {
		return -ENAMETOOLONG;
	}
	strcpy(tmp, path);
	/* skip "/SD:/" */
	for (size_t i = strlen(MNT) + 1; i < n; i++) {
		if (tmp[i] == '/') {
			tmp[i] = '\0';
			int rc = mkdir_one(tmp);

			if (rc != 0) {
				return rc;
			}
			tmp[i] = '/';
		}
	}
	return mkdir_one(tmp);
}

static int write_file(const char *path, const void *data, size_t len)
{
	struct fs_file_t f;
	int rc;

	fs_file_t_init(&f);
	rc = fs_open(&f, path, FS_O_CREATE | FS_O_WRITE | FS_O_TRUNC);
	if (rc != 0) {
		return rc;
	}
	ssize_t w = fs_write(&f, data, len);

	fs_close(&f);
	return (w == (ssize_t)len) ? 0 : -EIO;
}

/* Reads a whole file into a k_malloc'ed buffer. */
static int read_file(const char *path, uint8_t **out, size_t *out_len, size_t max)
{
	struct fs_dirent st;
	int rc = fs_stat(path, &st);

	if (rc != 0) {
		return rc;
	}
	if (st.type != FS_DIR_ENTRY_FILE || st.size == 0 || st.size > max) {
		return -EINVAL;
	}
	uint8_t *buf = k_malloc(st.size);

	if (buf == NULL) {
		return -ENOMEM;
	}
	struct fs_file_t f;

	fs_file_t_init(&f);
	rc = fs_open(&f, path, FS_O_READ);
	if (rc != 0) {
		k_free(buf);
		return rc;
	}
	ssize_t r = fs_read(&f, buf, st.size);

	fs_close(&f);
	if (r != (ssize_t)st.size) {
		k_free(buf);
		return -EIO;
	}
	*out = buf;
	*out_len = st.size;
	return 0;
}

static void cfg_path(const char *app_id, char *buf, size_t len)
{
	snprintf(buf, len, APPS_DIR "/%s/boot.cfg", app_id);
}

static void pkg_path(const char *app_id, char slot, char *buf, size_t len)
{
	snprintf(buf, len, APPS_DIR "/%s/%c/app.pkg", app_id, slot);
}

static int cfg_read(const char *app_id, struct boot_cfg *cfg)
{
	char path[96];
	uint8_t *buf;
	size_t len;

	cfg->active = 'a';
	cfg->tries = 0;
	cfg->trial = 0;
	cfg_path(app_id, path, sizeof(path));
	int rc = read_file(path, &buf, &len, 256);

	if (rc != 0) {
		return rc;
	}
	char txt[257];

	memcpy(txt, buf, len);
	txt[len] = '\0';
	k_free(buf);
	char *p = strstr(txt, "active=");

	if (p) {
		cfg->active = p[7];
	}
	p = strstr(txt, "tries=");
	if (p) {
		cfg->tries = atoi(p + 6);
	}
	p = strstr(txt, "trial=");
	if (p) {
		cfg->trial = atoi(p + 6);
	}
	return 0;
}

static int cfg_write(const char *app_id, const struct boot_cfg *cfg)
{
	char path[96], txt[64];

	cfg_path(app_id, path, sizeof(path));
	snprintf(txt, sizeof(txt), "active=%c\ntries=%d\ntrial=%d\n", cfg->active, cfg->tries,
		 cfg->trial);
	return write_file(path, txt, strlen(txt));
}

static bool pkg_exists(const char *app_id, char slot)
{
	char path[96];
	struct fs_dirent st;

	pkg_path(app_id, slot, path, sizeof(path));
	return fs_stat(path, &st) == 0 && st.type == FS_DIR_ENTRY_FILE;
}

/* ------------------------------------------------------------------ */

static int load_slot(const char *app_id, char slot, bool trial, struct app_slot **out)
{
	char path[96];
	uint8_t *buf;
	size_t len;

	pkg_path(app_id, slot, path, sizeof(path));
	int rc = read_file(path, &buf, &len, PKG_MAX_BYTES);

	if (rc != 0) {
		LOG_ERR("%s: cannot read (%d)", path, rc);
		return rc;
	}
	struct app_slot *s = app_slot_by_id(app_id);

	if (s == NULL) {
		s = app_slot_alloc_free();
	}
	if (s == NULL) {
		k_free(buf);
		return -ENOSPC;
	}
	rc = app_load(s, buf, len, path);
	k_free(buf);
	if (rc != 0) {
		return rc;
	}
	s->trial = trial;
	rc = app_start(s);
	if (rc == 0 && out) {
		*out = s;
	}
	return rc;
}

static int boot_app(const char *app_id)
{
	struct boot_cfg cfg;

	(void)cfg_read(app_id, &cfg);
	char other = (cfg.active == 'a') ? 'b' : 'a';

	if (cfg.trial && cfg.tries >= CONFIG_MCUI_AB_MAX_TRIES && pkg_exists(app_id, other)) {
		LOG_WRN("%s: slot %c failed %d boots during trial -> rolling back to %c", app_id,
			cfg.active, cfg.tries, other);
		cfg.active = other;
		cfg.trial = 0;
		cfg.tries = 0;
		(void)cfg_write(app_id, &cfg);
	}
	if (cfg.trial) {
		cfg.tries++;
		(void)cfg_write(app_id, &cfg);
	}
	int rc = load_slot(app_id, cfg.active, cfg.trial != 0, NULL);

	if (rc != 0 && pkg_exists(app_id, other)) {
		LOG_WRN("%s: slot %c unusable (%d) -> falling back to slot %c", app_id, cfg.active,
			rc, other);
		cfg.active = other;
		cfg.trial = 0;
		cfg.tries = 0;
		(void)cfg_write(app_id, &cfg);
		rc = load_slot(app_id, cfg.active, false, NULL);
	}
	return rc;
}

int sd_store_boot_apps(void)
{
	struct fs_dir_t dir;
	struct fs_dirent ent;
	int n = 0;

	fs_dir_t_init(&dir);
	if (fs_opendir(&dir, APPS_DIR) != 0) {
		LOG_WRN("no " APPS_DIR " directory");
		return 0;
	}
	while (fs_readdir(&dir, &ent) == 0 && ent.name[0] != '\0') {
		if (ent.type != FS_DIR_ENTRY_DIR) {
			continue;
		}
		LOG_INF("booting app '%s' from SD", ent.name);
		if (boot_app(ent.name) == 0) {
			n++;
		}
	}
	fs_closedir(&dir);
	return n;
}

int sd_store_stage(const char *variant, const char *app_id, char slot)
{
	const struct embedded_pkg *p = embedded_pkg_find(variant);
	char path[96];

	if (p == NULL) {
		return -ENOENT;
	}
	if (slot != 'a' && slot != 'b') {
		return -EINVAL;
	}
	snprintf(path, sizeof(path), APPS_DIR "/%s/%c", app_id, slot);
	int rc = mkdir_p(path);

	if (rc != 0) {
		return rc;
	}
	pkg_path(app_id, slot, path, sizeof(path));
	rc = write_file(path, p->data, p->len);
	LOG_INF("staged '%s' (%zu B) -> %s (%d)", variant, p->len, path, rc);
	return rc;
}

int sd_store_activate(const char *app_id, char slot)
{
	struct boot_cfg cfg;

	if (slot != 'a' && slot != 'b') {
		return -EINVAL;
	}
	(void)cfg_read(app_id, &cfg);
	cfg.active = slot;
	cfg.trial = 1;
	cfg.tries = 0;
	return cfg_write(app_id, &cfg);
}

int sd_store_reload(const char *app_id)
{
	struct app_slot *s = app_slot_by_id(app_id);

	if (s != NULL) {
		app_unload(s);
	}
	return boot_app(app_id);
}

int sd_store_mark_stable(const char *app_id)
{
	struct boot_cfg cfg;

	(void)cfg_read(app_id, &cfg);
	cfg.trial = 0;
	cfg.tries = 0;
	return cfg_write(app_id, &cfg);
}

static char rollback_id[CLUSTER_APP_ID_MAX];
static void rollback_work_fn(struct k_work *w)
{
	ARG_UNUSED(w);
	LOG_WRN("%s: reloading after rollback", rollback_id);
	(void)sd_store_reload(rollback_id);
}
static K_WORK_DEFINE(rollback_work, rollback_work_fn);

int sd_store_on_crash_loop(const char *app_id)
{
	struct boot_cfg cfg;

	(void)cfg_read(app_id, &cfg);
	char other = (cfg.active == 'a') ? 'b' : 'a';

	if (!cfg.trial || !pkg_exists(app_id, other)) {
		return -ENOENT;
	}
	cfg.active = other;
	cfg.trial = 0;
	cfg.tries = 0;
	(void)cfg_write(app_id, &cfg);
	strncpy(rollback_id, app_id, sizeof(rollback_id) - 1);
	k_work_submit(&rollback_work);
	return 0;
}

int sd_store_data_read(const char *app_id, const char *key, void *buf, size_t len)
{
	char path[96];
	struct fs_file_t f;

	snprintf(path, sizeof(path), DATA_DIR "/%s/%s", app_id, key);
	fs_file_t_init(&f);
	int rc = fs_open(&f, path, FS_O_READ);

	if (rc != 0) {
		return rc;
	}
	ssize_t r = fs_read(&f, buf, len);

	fs_close(&f);
	return r < 0 ? (int)r : (int)r;
}

int sd_store_data_write(const char *app_id, const char *key, const void *buf, size_t len)
{
	char path[96];

	snprintf(path, sizeof(path), DATA_DIR "/%s", app_id);
	int rc = mkdir_p(path);

	if (rc != 0) {
		return rc;
	}
	snprintf(path, sizeof(path), DATA_DIR "/%s/%s", app_id, key);
	rc = write_file(path, buf, len);
	return rc == 0 ? (int)len : rc;
}

static void list_dir(const char *path, int depth, void (*cb)(const char *, void *), void *arg)
{
	struct fs_dir_t dir;
	struct fs_dirent ent;
	char line[128];

	fs_dir_t_init(&dir);
	if (fs_opendir(&dir, path) != 0) {
		return;
	}
	while (fs_readdir(&dir, &ent) == 0 && ent.name[0] != '\0') {
		snprintf(line, sizeof(line), "%*s%.64s%s (%zu)", depth * 2, "", ent.name,
			 ent.type == FS_DIR_ENTRY_DIR ? "/" : "", ent.size);
		cb(line, arg);
		if (ent.type == FS_DIR_ENTRY_DIR && depth < 4) {
			char sub[96];

			snprintf(sub, sizeof(sub), "%.40s/%.48s", path, ent.name);
			list_dir(sub, depth + 1, cb, arg);
		}
	}
	fs_closedir(&dir);
}

int sd_store_list(void (*cb)(const char *line, void *arg), void *arg)
{
	list_dir(MNT, 0, cb, arg);
	return 0;
}

static int provision(void)
{
	const char *list = CONFIG_MCUI_PROVISION_APPS;
	char name[32];
	int n = 0;

	while (*list) {
		size_t i = 0;

		while (*list && *list != ',' && i < sizeof(name) - 1) {
			name[i++] = *list++;
		}
		name[i] = '\0';
		if (*list == ',') {
			list++;
		}
		const struct embedded_pkg *p = embedded_pkg_find(name);

		if (p == NULL) {
			LOG_WRN("provision: no embedded package '%s'", name);
			continue;
		}
		struct mcui_pkg_view v;

		if (mcui_pkg_parse(p->data, p->len, &v) != 0) {
			LOG_WRN("provision: '%s' is not a valid package", name);
			continue;
		}
		if (sd_store_stage(name, v.hdr->manifest.app_id, 'a') == 0) {
			struct boot_cfg cfg = {.active = 'a', .tries = 0, .trial = 0};

			(void)cfg_write(v.hdr->manifest.app_id, &cfg);
			n++;
		}
	}
	return n;
}

int sd_store_init(void)
{
	int rc = fs_mount(&mp);

	if (rc != 0) {
		LOG_ERR("mount " MNT " failed (%d)", rc);
		return rc;
	}
	struct fs_dirent st;

	if (fs_stat(APPS_DIR, &st) != 0) {
		LOG_INF("fresh card: provisioning embedded packages [%s]", CONFIG_MCUI_PROVISION_APPS);
		(void)mkdir_p(APPS_DIR);
		(void)mkdir_p(DATA_DIR);
		int n = provision();

		LOG_INF("provisioned %d app(s)", n);
	}
	return 0;
}
