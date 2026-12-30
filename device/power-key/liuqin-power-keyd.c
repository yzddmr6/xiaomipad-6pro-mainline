// SPDX-License-Identifier: MIT
/*
 * Android-like power-key policy for the liuqin GNOME image.
 *
 * Native zero-fork C implementation using libsystemd (sd-bus):
 *   - Does NOT EVIOCGRAB pmic_pwrkey so Mutter still sees KEY_POWER to wake
 *     a blanked panel.
 *   - Samples physical backlight/DRM DPMS state synchronously at FSM_PRESS,
 *     before Mutter can react to the same evdev event.
 *   - Dispatches short, long, and resuspend actions directly over persistent
 *     system and per-user sd-bus connections (<10 ms, zero shell forks).
 *   - Preserves --action-helper PATH and --test-script PATH for testing.
 */
#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>

#define POWER_KEY_NAME "pmic_pwrkey"
#define POWER_MENU_BIN "/usr/local/libexec/liuqin-power-menu"
#define POWER_SCHEMA_DIR "/usr/share/liuqin/power"
#define STATE_DIR "/run/liuqin-power-keyd"
#define STATE_FILE "/run/liuqin-power-keyd/display-state"
#define WAKEUP_DIR "/sys/class/wakeup"

#define LONG_PRESS_MS 1500
#define SHORT_PRESS_MIN_MS 40
#define RECONNECT_MS 1000
#define ACTION_TIMEOUT_MS 5000
#define DBUS_TIMEOUT_USEC (5000000ULL)
#define RESUME_WAKE_GRACE_MS 1500

/* GNOME blanks a locked session after 30 idle seconds; the first look comes
 * before that and resuspend waits for the blank. */
#define RESUSPEND_FIRST_MS 20000
#define RESUSPEND_RETRY_MS 5000
#define RESUSPEND_WINDOW_MS (10 * 60 * 1000)
#define RESUME_MIN_SLEEP_MS 1000
#define HELPER_NOT_YET 75

#define BITS_PER_LONG (sizeof(unsigned long) * 8U)
#define NBITS(x) (((x) + BITS_PER_LONG - 1U) / BITS_PER_LONG)

enum short_policy {
	POLICY_UNKNOWN = -1,
	POLICY_BLANK = 0,
	POLICY_SUSPEND = 1,
	POLICY_NOTHING = 2,
};

enum fsm_event {
	FSM_PRESS,
	FSM_REPEAT,
	FSM_RELEASE,
	FSM_SYNC_DROPPED,
	FSM_DISCONNECT,
	FSM_RECONNECT_UP,
	FSM_RECONNECT_DOWN,
	FSM_STOP,
};

struct power_fsm {
	bool pressed;
	bool long_fired;
	bool woke_on_press;
	bool ignore_until_release;
	bool test_mode;
	int pressed_dark; /* -1 = unknown, 0 = lit, 1 = dark at FSM_PRESS */
	int64_t pressed_at_ms;
	int64_t last_resume_ms;
};

struct background_wake {
	bool armed;
	int64_t next_ms;
	int64_t deadline_ms;
};

struct session_info {
	uid_t uid;
	gid_t gid;
	char name[128];
	char home[512];
	char bus_path[128];
};

struct native_ctx {
	sd_bus *sys_bus;
	sd_bus *user_bus;
	uid_t user_bus_uid;

	/* Recent async display target (900 ms window) to prevent double-tap bl_power race */
	int last_target_dark; /* -1 = none, 0 = ON, 1 = OFF */
	int64_t last_target_ms;

	/* Cached gsettings policy keyed by (uid, dconf/user mtime) */
	bool policy_valid;
	uid_t policy_uid;
	struct timespec policy_dconf_mtime;
	bool policy_dconf_exists;
	enum short_policy policy;
};

static volatile sig_atomic_t stopping;

static int64_t monotonic_us(void)
{
	struct timespec now;

	if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
		return -1;
	return (int64_t)now.tv_sec * 1000000LL + now.tv_nsec / 1000LL;
}

static int64_t monotonic_ms(void)
{
	int64_t us = monotonic_us();

	return us < 0 ? -1 : us / 1000;
}

static int64_t suspended_ms(void)
{
	struct timespec boot, mono;

	if (clock_gettime(CLOCK_BOOTTIME, &boot) < 0 ||
	    clock_gettime(CLOCK_MONOTONIC, &mono) < 0)
		return -1;
	return ((int64_t)boot.tv_sec - mono.tv_sec) * 1000 +
	       ((int64_t)boot.tv_nsec - mono.tv_nsec) / 1000000;
}

static int64_t input_event_ms(const struct input_event *event, int64_t now_ms)
{
	int64_t event_ms = (int64_t)event->time.tv_sec * 1000 +
			   event->time.tv_usec / 1000;

	if (event_ms <= 0 || event_ms > now_ms + 1000 || event_ms < now_ms - 60000)
		return now_ms;
	return event_ms;
}

static void handle_signal(int signal_number)
{
	(void)signal_number;
	stopping = 1;
}

static int read_sysfs_token(const char *path, char *buf, size_t size)
{
	int fd;
	ssize_t got;
	size_t len;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	got = read(fd, buf, size - 1);
	close(fd);
	if (got <= 0)
		return -1;
	len = (size_t)got;
	while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' ||
			   buf[len - 1] == ' ' || buf[len - 1] == '\t'))
		len--;
	buf[len] = '\0';
	return 0;
}

static int sample_display_dark(void)
{
	char buf[64];
	bool saw_backlight = false;
	bool saw_dsi = false;
	DIR *dir;
	struct dirent *ent;

	dir = opendir("/sys/class/backlight");
	if (dir) {
		while ((ent = readdir(dir)) != NULL) {
			char path[320];

			if (ent->d_name[0] == '.')
				continue;
			if (snprintf(path, sizeof(path),
				     "/sys/class/backlight/%s/bl_power",
				     ent->d_name) >= (int)sizeof(path))
				continue;
			if (read_sysfs_token(path, buf, sizeof(buf)) == 0) {
				saw_backlight = true;
				if (strcmp(buf, "0") != 0) {
					closedir(dir);
					return 1;
				}
			}
		}
		closedir(dir);
	}

	dir = opendir("/sys/class/drm");
	if (dir) {
		while ((ent = readdir(dir)) != NULL) {
			char path[320];

			if (!strstr(ent->d_name, "-DSI-"))
				continue;
			if (snprintf(path, sizeof(path),
				     "/sys/class/drm/%s/dpms",
				     ent->d_name) >= (int)sizeof(path))
				continue;
			if (read_sysfs_token(path, buf, sizeof(buf)) == 0) {
				saw_dsi = true;
				if (strcmp(buf, "On") != 0) {
					closedir(dir);
					return 1;
				}
			}
			if (snprintf(path, sizeof(path),
				     "/sys/class/drm/%s/enabled",
				     ent->d_name) >= (int)sizeof(path))
				continue;
			if (read_sysfs_token(path, buf, sizeof(buf)) == 0) {
				saw_dsi = true;
				if (strcmp(buf, "enabled") != 0) {
					closedir(dir);
					return 1;
				}
			}
		}
		closedir(dir);
	}

	return (saw_backlight || saw_dsi) ? 0 : -1;
}

static int write_state_file(const char *state)
{
	struct stat st;
	char tmp[256];
	int fd;
	size_t len;

	if (lstat(STATE_DIR, &st) < 0 || !S_ISDIR(st.st_mode))
		return -1;
	if (snprintf(tmp, sizeof(tmp), "%s/display-state.%ld",
		     STATE_DIR, (long)getpid()) >= (int)sizeof(tmp))
		return -1;
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0)
		return -1;
	len = strlen(state);
	if (write(fd, state, len) != (ssize_t)len ||
	    write(fd, "\n", 1) != 1) {
		close(fd);
		unlink(tmp);
		return -1;
	}
	if (close(fd) < 0) {
		unlink(tmp);
		return -1;
	}
	if (rename(tmp, STATE_FILE) < 0) {
		unlink(tmp);
		return -1;
	}
	return 0;
}

/* ==================== Native sd-bus Backend ==================== */

static void native_drop_user_bus(struct native_ctx *ctx)
{
	if (ctx->user_bus) {
		sd_bus_flush_close_unref(ctx->user_bus);
		ctx->user_bus = NULL;
	}
	ctx->user_bus_uid = (uid_t)-1;
}

static void native_cleanup(struct native_ctx *ctx)
{
	native_drop_user_bus(ctx);
	if (ctx->sys_bus) {
		sd_bus_flush_close_unref(ctx->sys_bus);
		ctx->sys_bus = NULL;
	}
}

static int ensure_sys_bus(struct native_ctx *ctx)
{
	int r;

	if (ctx->sys_bus && sd_bus_is_open(ctx->sys_bus) > 0)
		return 0;
	if (ctx->sys_bus) {
		sd_bus_flush_close_unref(ctx->sys_bus);
		ctx->sys_bus = NULL;
	}
	r = sd_bus_open_system(&ctx->sys_bus);
	if (r < 0) {
		fprintf(stderr, "liuqin-power-keyd: open system bus failed: %s\n",
			strerror(-r));
		ctx->sys_bus = NULL;
		return r;
	}
	(void)sd_bus_set_method_call_timeout(ctx->sys_bus, DBUS_TIMEOUT_USEC);
	return 0;
}

static int resolve_active_session(struct native_ctx *ctx, struct session_info *out)
{
	sd_bus_error err = SD_BUS_ERROR_NULL;
	sd_bus_message *reply = NULL;
	const char *sid = NULL, *spath = NULL;
	char spath_copy[256];
	int active = 0;
	char *sclass = NULL, *sname = NULL;
	uint32_t uid = 0;
	const char *upath = NULL;
	struct passwd *pw;
	int r;

	memset(out, 0, sizeof(*out));
	if (ensure_sys_bus(ctx) < 0)
		return -1;

	/* org.freedesktop.login1.Seat.ActiveSession -> (so) */
	r = sd_bus_get_property(ctx->sys_bus,
				"org.freedesktop.login1",
				"/org/freedesktop/login1/seat/seat0",
				"org.freedesktop.login1.Seat",
				"ActiveSession",
				&err, &reply, "(so)");
	if (r < 0) {
		sd_bus_error_free(&err);
		return -1;
	}
	r = sd_bus_message_read(reply, "(so)", &sid, &spath);
	if (r < 0 || !sid || !sid[0] || !strcmp(sid, "n/a") || !spath || !spath[0]) {
		sd_bus_message_unref(reply);
		return -1;
	}
	if (snprintf(spath_copy, sizeof(spath_copy), "%s", spath) >= (int)sizeof(spath_copy)) {
		sd_bus_message_unref(reply);
		return -1;
	}
	sd_bus_message_unref(reply);
	reply = NULL;

	/* Verify Active == true */
	r = sd_bus_get_property_trivial(ctx->sys_bus,
					"org.freedesktop.login1", spath_copy,
					"org.freedesktop.login1.Session", "Active",
					&err, 'b', &active);
	sd_bus_error_free(&err);
	if (r < 0 || !active)
		return -1;

	/* Verify Class == "user" */
	r = sd_bus_get_property_string(ctx->sys_bus,
				       "org.freedesktop.login1", spath_copy,
				       "org.freedesktop.login1.Session", "Class",
				       &err, &sclass);
	sd_bus_error_free(&err);
	if (r < 0 || !sclass || strcmp(sclass, "user") != 0) {
		free(sclass);
		return -1;
	}
	free(sclass);

	/* Get User -> (uo) */
	r = sd_bus_get_property(ctx->sys_bus,
				"org.freedesktop.login1", spath_copy,
				"org.freedesktop.login1.Session", "User",
				&err, &reply, "(uo)");
	sd_bus_error_free(&err);
	if (r < 0)
		return -1;
	r = sd_bus_message_read(reply, "(uo)", &uid, &upath);
	sd_bus_message_unref(reply);
	if (r < 0 || uid < 1000)
		return -1;

	/* Get Name */
	r = sd_bus_get_property_string(ctx->sys_bus,
				       "org.freedesktop.login1", spath_copy,
				       "org.freedesktop.login1.Session", "Name",
				       &err, &sname);
	sd_bus_error_free(&err);
	if (r < 0 || !sname || !sname[0]) {
		free(sname);
		return -1;
	}
	snprintf(out->name, sizeof(out->name), "%s", sname);
	free(sname);

	pw = getpwuid((uid_t)uid);
	if (!pw || !pw->pw_dir || !pw->pw_dir[0])
		return -1;

	out->uid = (uid_t)uid;
	out->gid = pw->pw_gid;
	snprintf(out->home, sizeof(out->home), "%s", pw->pw_dir);
	snprintf(out->bus_path, sizeof(out->bus_path), "/run/user/%u/bus", uid);
	return 0;
}

static int ensure_user_bus(struct native_ctx *ctx, const struct session_info *sess)
{
	sd_bus *bus = NULL;
	sd_bus_error err = SD_BUS_ERROR_NULL;
	struct stat st;
	char addr[192];
	int r = -1;

	if (ctx->user_bus && ctx->user_bus_uid == sess->uid &&
	    sd_bus_is_open(ctx->user_bus) > 0)
		return 0;

	native_drop_user_bus(ctx);

	if (snprintf(addr, sizeof(addr), "unix:path=%s", sess->bus_path) >= (int)sizeof(addr))
		return -ENAMETOOLONG;

	/* Temporarily assume session user euid/egid (preserving ruid=suid=0)
	 * so connect() SO_PEERCRED and AUTH EXTERNAL authenticate cleanly as
	 * the session owner without DAC_OVERRIDE or fork/exec. */
	if (setresgid(0, sess->gid, 0) < 0 || setresuid(0, sess->uid, 0) < 0) {
		int saved = errno;
		if (setresuid(0, 0, 0) < 0 || setresgid(0, 0, 0) < 0)
			_exit(1);
		return -saved;
	}

	if (stat(sess->bus_path, &st) < 0 || !S_ISSOCK(st.st_mode)) {
		r = -ENOENT;
		goto restore;
	}

	r = sd_bus_new(&bus);
	if (r < 0)
		goto restore;
	r = sd_bus_set_address(bus, addr);
	if (r < 0)
		goto restore;
	r = sd_bus_set_bus_client(bus, true);
	if (r < 0)
		goto restore;
	(void)sd_bus_set_method_call_timeout(bus, DBUS_TIMEOUT_USEC);
	r = sd_bus_start(bus);
	if (r < 0)
		goto restore;

	/* Complete SASL AUTH EXTERNAL + org.freedesktop.DBus.Hello while euid==uid */
	r = sd_bus_call_method(bus,
			       "org.freedesktop.DBus",
			       "/org/freedesktop/DBus",
			       "org.freedesktop.DBus.Peer",
			       "Ping", &err, NULL, "");
	sd_bus_error_free(&err);

restore:
	if (setresuid(0, 0, 0) < 0 || setresgid(0, 0, 0) < 0) {
		perror("liuqin-power-keyd: restore root euid");
		_exit(1);
	}
	if (r < 0) {
		if (bus)
			sd_bus_flush_close_unref(bus);
		return r;
	}
	ctx->user_bus = bus;
	ctx->user_bus_uid = sess->uid;
	return 0;
}

static bool bus_err_is_disconnect(int r)
{
	return r == -ENOTCONN || r == -ECONNRESET || r == -EPIPE ||
	       r == -EBADF || r == -ESHUTDOWN || r == -ECONNABORTED;
}

static int user_get_screensaver_active(struct native_ctx *ctx,
				       const struct session_info *sess,
				       bool *active_out)
{
	for (int attempt = 0; attempt < 2; attempt++) {
		sd_bus_error err = SD_BUS_ERROR_NULL;
		sd_bus_message *reply = NULL;
		int val = 0;
		int r;

		r = ensure_user_bus(ctx, sess);
		if (r < 0)
			return r;
		r = sd_bus_call_method(ctx->user_bus,
				       "org.gnome.ScreenSaver",
				       "/org/gnome/ScreenSaver",
				       "org.gnome.ScreenSaver",
				       "GetActive", &err, &reply, "");
		sd_bus_error_free(&err);
		if (r < 0) {
			if (bus_err_is_disconnect(r)) {
				native_drop_user_bus(ctx);
				continue;
			}
			return r;
		}
		r = sd_bus_message_read(reply, "b", &val);
		sd_bus_message_unref(reply);
		if (r < 0)
			return r;
		*active_out = (val != 0);
		return 0;
	}
	return -EIO;
}

static int __attribute__((unused)) user_set_screensaver_active(struct native_ctx *ctx,
				       const struct session_info *sess,
				       bool active)
{
	for (int attempt = 0; attempt < 2; attempt++) {
		sd_bus_error err = SD_BUS_ERROR_NULL;
		int r;

		r = ensure_user_bus(ctx, sess);
		if (r < 0)
			return r;
		r = sd_bus_call_method(ctx->user_bus,
				       "org.gnome.ScreenSaver",
				       "/org/gnome/ScreenSaver",
				       "org.gnome.ScreenSaver",
				       "SetActive", &err, NULL, "b", active ? 1 : 0);
		sd_bus_error_free(&err);
		if (r < 0 && bus_err_is_disconnect(r)) {
			native_drop_user_bus(ctx);
			continue;
		}
		return r;
	}
	return -EIO;
}

static int user_get_power_save_mode(struct native_ctx *ctx,
				    const struct session_info *sess,
				    int32_t *mode_out)
{
	for (int attempt = 0; attempt < 2; attempt++) {
		sd_bus_error err = SD_BUS_ERROR_NULL;
		int32_t mode = -1;
		int r;

		r = ensure_user_bus(ctx, sess);
		if (r < 0)
			return r;
		r = sd_bus_get_property_trivial(ctx->user_bus,
						"org.gnome.Mutter.DisplayConfig",
						"/org/gnome/Mutter/DisplayConfig",
						"org.gnome.Mutter.DisplayConfig",
						"PowerSaveMode",
						&err, 'i', &mode);
		sd_bus_error_free(&err);
		if (r < 0) {
			if (bus_err_is_disconnect(r)) {
				native_drop_user_bus(ctx);
				continue;
			}
			return r;
		}
		*mode_out = mode;
		return 0;
	}
	return -EIO;
}

static int __attribute__((unused)) user_set_power_save_mode(struct native_ctx *ctx,
				    const struct session_info *sess,
				    int32_t mode)
{
	for (int attempt = 0; attempt < 2; attempt++) {
		sd_bus_error err = SD_BUS_ERROR_NULL;
		int r;

		r = ensure_user_bus(ctx, sess);
		if (r < 0)
			return r;
		r = sd_bus_set_property(ctx->user_bus,
					"org.gnome.Mutter.DisplayConfig",
					"/org/gnome/Mutter/DisplayConfig",
					"org.gnome.Mutter.DisplayConfig",
					"PowerSaveMode",
					&err, "i", mode);
		sd_bus_error_free(&err);
		if (r < 0 && bus_err_is_disconnect(r)) {
			native_drop_user_bus(ctx);
			continue;
		}
		return r;
	}
	return -EIO;
}

static int user_set_power_save_mode_async(struct native_ctx *ctx,
					  const struct session_info *sess,
					  int32_t mode)
{
	for (int attempt = 0; attempt < 2; attempt++) {
		sd_bus_message *m = NULL;
		int r = ensure_user_bus(ctx, sess);
		if (r < 0)
			return r;
		while (sd_bus_process(ctx->user_bus, NULL) > 0) {}
		if (sd_bus_is_open(ctx->user_bus) <= 0) {
			native_drop_user_bus(ctx);
			continue;
		}
		r = sd_bus_message_new_method_call(ctx->user_bus, &m,
						   "org.gnome.Mutter.DisplayConfig",
						   "/org/gnome/Mutter/DisplayConfig",
						   "org.freedesktop.DBus.Properties",
						   "Set");
		if (r >= 0)
			r = sd_bus_message_append(m, "ssv",
						  "org.gnome.Mutter.DisplayConfig",
						  "PowerSaveMode", "i", mode);
		if (r >= 0) {
			(void)sd_bus_message_set_expect_reply(m, 0);
			r = sd_bus_send(ctx->user_bus, m, NULL);
		}
		sd_bus_message_unref(m);
		if (r >= 0) {
			(void)sd_bus_flush(ctx->user_bus);
			return 0;
		}
		if (bus_err_is_disconnect(r)) {
			native_drop_user_bus(ctx);
			continue;
		}
		return r;
	}
	return -EIO;
}

static int user_set_screensaver_active_async(struct native_ctx *ctx,
					     const struct session_info *sess,
					     bool active)
{
	for (int attempt = 0; attempt < 2; attempt++) {
		sd_bus_message *m = NULL;
		int r = ensure_user_bus(ctx, sess);
		if (r < 0)
			return r;
		while (sd_bus_process(ctx->user_bus, NULL) > 0) {}
		if (sd_bus_is_open(ctx->user_bus) <= 0) {
			native_drop_user_bus(ctx);
			continue;
		}
		r = sd_bus_message_new_method_call(ctx->user_bus, &m,
						   "org.gnome.ScreenSaver",
						   "/org/gnome/ScreenSaver",
						   "org.gnome.ScreenSaver",
						   "SetActive");
		if (r >= 0)
			r = sd_bus_message_append(m, "b", active ? 1 : 0);
		if (r >= 0) {
			(void)sd_bus_message_set_expect_reply(m, 0);
			r = sd_bus_send(ctx->user_bus, m, NULL);
		}
		sd_bus_message_unref(m);
		if (r >= 0) {
			(void)sd_bus_flush(ctx->user_bus);
			return 0;
		}
		if (bus_err_is_disconnect(r)) {
			native_drop_user_bus(ctx);
			continue;
		}
		return r;
	}
	return -EIO;
}

static int user_is_session_inhibited(struct native_ctx *ctx,
				     const struct session_info *sess,
				     uint32_t flags, bool *inhibited_out)
{
	for (int attempt = 0; attempt < 2; attempt++) {
		sd_bus_error err = SD_BUS_ERROR_NULL;
		sd_bus_message *reply = NULL;
		int val = 1;
		int r;

		r = ensure_user_bus(ctx, sess);
		if (r < 0)
			return r;
		r = sd_bus_call_method(ctx->user_bus,
				       "org.gnome.SessionManager",
				       "/org/gnome/SessionManager",
				       "org.gnome.SessionManager",
				       "IsInhibited", &err, &reply, "u", flags);
		sd_bus_error_free(&err);
		if (r < 0) {
			if (bus_err_is_disconnect(r)) {
				native_drop_user_bus(ctx);
				continue;
			}
			return r;
		}
		r = sd_bus_message_read(reply, "b", &val);
		sd_bus_message_unref(reply);
		if (r < 0)
			return r;
		*inhibited_out = (val != 0);
		return 0;
	}
	return -EIO;
}

static int user_get_idle_ms(struct native_ctx *ctx,
			    const struct session_info *sess,
			    uint64_t *idle_out)
{
	for (int attempt = 0; attempt < 2; attempt++) {
		sd_bus_error err = SD_BUS_ERROR_NULL;
		sd_bus_message *reply = NULL;
		uint64_t val = 0;
		int r;

		r = ensure_user_bus(ctx, sess);
		if (r < 0)
			return r;
		r = sd_bus_call_method(ctx->user_bus,
				       "org.gnome.Mutter.IdleMonitor",
				       "/org/gnome/Mutter/IdleMonitor/Core",
				       "org.gnome.Mutter.IdleMonitor",
				       "GetIdletime", &err, &reply, "");
		sd_bus_error_free(&err);
		if (r < 0) {
			if (bus_err_is_disconnect(r)) {
				native_drop_user_bus(ctx);
				continue;
			}
			return r;
		}
		r = sd_bus_message_read(reply, "t", &val);
		sd_bus_message_unref(reply);
		if (r < 0)
			return r;
		*idle_out = val;
		return 0;
	}
	return -EIO;
}

static int user_start_power_menu(struct native_ctx *ctx,
				 const struct session_info *sess)
{
	for (int attempt = 0; attempt < 2; attempt++) {
		sd_bus_error err = SD_BUS_ERROR_NULL;
		sd_bus_message *m = NULL;
		int r;

		r = ensure_user_bus(ctx, sess);
		if (r < 0)
			return r;

		r = sd_bus_message_new_method_call(ctx->user_bus, &m,
						   "org.freedesktop.systemd1",
						   "/org/freedesktop/systemd1",
						   "org.freedesktop.systemd1.Manager",
						   "StartTransientUnit");
		if (r < 0)
			return r;

		r = sd_bus_message_append(m, "ss", "liuqin-power-menu.service", "fail");
		if (r < 0)
			goto unref;
		r = sd_bus_message_open_container(m, 'a', "(sv)");
		if (r < 0)
			goto unref;

		/* CollectMode = "inactive-or-failed" (--collect) */
		r = sd_bus_message_append(m, "(sv)", "CollectMode", "s", "inactive-or-failed");
		if (r < 0)
			goto unref;

		/* ExecStart = [ (POWER_MENU_BIN, [POWER_MENU_BIN], false) ] */
		r = sd_bus_message_open_container(m, 'r', "sv");
		if (r < 0)
			goto unref;
		r = sd_bus_message_append(m, "s", "ExecStart");
		if (r < 0)
			goto unref;
		r = sd_bus_message_open_container(m, 'v', "a(sasb)");
		if (r < 0)
			goto unref;
		r = sd_bus_message_open_container(m, 'a', "(sasb)");
		if (r < 0)
			goto unref;
		r = sd_bus_message_open_container(m, 'r', "sasb");
		if (r < 0)
			goto unref;
		r = sd_bus_message_append(m, "s", POWER_MENU_BIN);
		if (r < 0)
			goto unref;
		r = sd_bus_message_open_container(m, 'a', "s");
		if (r < 0)
			goto unref;
		r = sd_bus_message_append(m, "s", POWER_MENU_BIN);
		if (r < 0)
			goto unref;
		r = sd_bus_message_close_container(m); /* as */
		if (r < 0)
			goto unref;
		r = sd_bus_message_append(m, "b", 0);
		if (r < 0)
			goto unref;
		r = sd_bus_message_close_container(m); /* (sasb) */
		if (r < 0)
			goto unref;
		r = sd_bus_message_close_container(m); /* a(sasb) */
		if (r < 0)
			goto unref;
		r = sd_bus_message_close_container(m); /* v */
		if (r < 0)
			goto unref;
		r = sd_bus_message_close_container(m); /* (sv) */
		if (r < 0)
			goto unref;

		r = sd_bus_message_close_container(m); /* a(sv) */
		if (r < 0)
			goto unref;

		/* Empty aux array a(sa(sv)) */
		r = sd_bus_message_open_container(m, 'a', "(sa(sv))");
		if (r < 0)
			goto unref;
		r = sd_bus_message_close_container(m);
		if (r < 0)
			goto unref;

		r = sd_bus_call(ctx->user_bus, m, DBUS_TIMEOUT_USEC, &err, NULL);
		sd_bus_message_unref(m);
		m = NULL;
		if (r < 0) {
			if (sd_bus_error_has_name(&err, "org.freedesktop.systemd1.UnitExists")) {
				sd_bus_error_free(&err);
				return 0;
			}
			sd_bus_error_free(&err);
			if (bus_err_is_disconnect(r)) {
				native_drop_user_bus(ctx);
				continue;
			}
			return r;
		}
		return 0;

unref:
		sd_bus_message_unref(m);
		return r;
	}
	return -EIO;
}

static int __attribute__((unused)) sys_lock_sessions(struct native_ctx *ctx)
{
	sd_bus_error err = SD_BUS_ERROR_NULL;
	int r;

	if (ensure_sys_bus(ctx) < 0)
		return -1;
	r = sd_bus_call_method(ctx->sys_bus,
			       "org.freedesktop.login1",
			       "/org/freedesktop/login1",
			       "org.freedesktop.login1.Manager",
			       "LockSessions", &err, NULL, "");
	sd_bus_error_free(&err);
	return r;
}

static int sys_lock_sessions_async(struct native_ctx *ctx)
{
	sd_bus_message *m = NULL;
	int r;

	if (ensure_sys_bus(ctx) < 0)
		return -1;
	while (sd_bus_process(ctx->sys_bus, NULL) > 0) {}
	r = sd_bus_message_new_method_call(ctx->sys_bus, &m,
					   "org.freedesktop.login1",
					   "/org/freedesktop/login1",
					   "org.freedesktop.login1.Manager",
					   "LockSessions");
	if (r >= 0) {
		(void)sd_bus_message_set_expect_reply(m, 0);
		r = sd_bus_send(ctx->sys_bus, m, NULL);
	}
	sd_bus_message_unref(m);
	if (r >= 0)
		(void)sd_bus_flush(ctx->sys_bus);
	return r;
}

static int sys_suspend(struct native_ctx *ctx)
{
	sd_bus_error err = SD_BUS_ERROR_NULL;
	int r;

	if (ensure_sys_bus(ctx) < 0)
		return -1;
	r = sd_bus_call_method(ctx->sys_bus,
			       "org.freedesktop.login1",
			       "/org/freedesktop/login1",
			       "org.freedesktop.login1.Manager",
			       "Suspend", &err, NULL, "b", 0);
	sd_bus_error_free(&err);
	return r;
}

static int sys_sleep_block_inhibited(struct native_ctx *ctx, bool *inhibited_out)
{
	sd_bus_error err = SD_BUS_ERROR_NULL;
	char *blocked = NULL;
	int r;

	if (ensure_sys_bus(ctx) < 0)
		return -1;
	r = sd_bus_get_property_string(ctx->sys_bus,
				       "org.freedesktop.login1",
				       "/org/freedesktop/login1",
				       "org.freedesktop.login1.Manager",
				       "BlockInhibited",
				       &err, &blocked);
	sd_bus_error_free(&err);
	if (r < 0)
		return r;
	*inhibited_out = (blocked && strstr(blocked, "sleep") != NULL);
	free(blocked);
	return 0;
}

static bool charger_wakeup_held(void)
{
	DIR *dir;
	struct dirent *ent;
	bool held = false;

	dir = opendir(WAKEUP_DIR);
	if (!dir)
		return false;
	while ((ent = readdir(dir)) != NULL) {
		char path[320], buf[64];

		if (ent->d_name[0] == '.')
			continue;
		if (snprintf(path, sizeof(path), "%s/%s/name",
			     WAKEUP_DIR, ent->d_name) >= (int)sizeof(path))
			continue;
		if (read_sysfs_token(path, buf, sizeof(buf)) != 0 ||
		    strcmp(buf, "qcom-battmgr-charge") != 0)
			continue;
		if (snprintf(path, sizeof(path), "%s/%s/active_time_ms",
			     WAKEUP_DIR, ent->d_name) >= (int)sizeof(path))
			continue;
		if (read_sysfs_token(path, buf, sizeof(buf)) == 0 &&
		    strtoll(buf, NULL, 10) > 0) {
			held = true;
			break;
		}
	}
	closedir(dir);
	return held;
}

/* Query io.github.liuqin.power short-press-action once, then cache by
 * (uid, ~/.config/dconf/user mtime) so normal presses do zero forks. */
static enum short_policy get_short_press_policy(struct native_ctx *ctx,
						const struct session_info *sess)
{
	char dconf_path[600];
	struct stat st;
	bool exists = false;
	int pipefd[2];
	pid_t pid;
	char out[64] = { 0 };
	ssize_t n;
	int status = 0;

	if (snprintf(dconf_path, sizeof(dconf_path), "%s/.config/dconf/user",
		     sess->home) < (int)sizeof(dconf_path)) {
		if (setresgid(0, sess->gid, 0) == 0 && setresuid(0, sess->uid, 0) == 0) {
			exists = (stat(dconf_path, &st) == 0);
			if (setresuid(0, 0, 0) < 0 || setresgid(0, 0, 0) < 0)
				_exit(1);
		} else {
			if (setresuid(0, 0, 0) < 0 || setresgid(0, 0, 0) < 0)
				_exit(1);
		}
	}

	if (ctx->policy_valid && ctx->policy_uid == sess->uid &&
	    ctx->policy_dconf_exists == exists &&
	    (!exists || (ctx->policy_dconf_mtime.tv_sec == st.st_mtim.tv_sec &&
			 ctx->policy_dconf_mtime.tv_nsec == st.st_mtim.tv_nsec))) {
		return ctx->policy;
	}

	/* Refresh once via gsettings under session uid/gid */
	if (pipe2(pipefd, O_CLOEXEC) < 0)
		return POLICY_BLANK;

	pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		return POLICY_BLANK;
	}
	if (pid == 0) {
		char runtime[64], bus_addr[128];

		close(pipefd[0]);
		dup2(pipefd[1], STDOUT_FILENO);
		close(pipefd[1]);

		if (setresgid(sess->gid, sess->gid, sess->gid) < 0 ||
		    setresuid(sess->uid, sess->uid, sess->uid) < 0)
			_exit(126);

		snprintf(runtime, sizeof(runtime), "/run/user/%u", sess->uid);
		snprintf(bus_addr, sizeof(bus_addr), "unix:path=%s/bus", runtime);

		clearenv();
		setenv("HOME", sess->home, 1);
		setenv("USER", sess->name, 1);
		setenv("LOGNAME", sess->name, 1);
		setenv("XDG_RUNTIME_DIR", runtime, 1);
		setenv("DBUS_SESSION_BUS_ADDRESS", bus_addr, 1);
		setenv("PATH", "/usr/bin:/bin", 1);
		setenv("GSETTINGS_SCHEMA_DIR", POWER_SCHEMA_DIR, 1);

		execl("/usr/bin/gsettings", "gsettings", "get",
		      "io.github.liuqin.power", "short-press-action", (char *)NULL);
		_exit(127);
	}

	close(pipefd[1]);
	n = read(pipefd[0], out, sizeof(out) - 1);
	close(pipefd[0]);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;

	enum short_policy parsed = POLICY_BLANK;
	if (n > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
		if (strstr(out, "'suspend'"))
			parsed = POLICY_SUSPEND;
		else if (strstr(out, "'nothing'"))
			parsed = POLICY_NOTHING;
		else if (strstr(out, "'blank'"))
			parsed = POLICY_BLANK;
	}

	ctx->policy_valid = true;
	ctx->policy_uid = sess->uid;
	ctx->policy_dconf_exists = exists;
	if (exists)
		ctx->policy_dconf_mtime = st.st_mtim;
	ctx->policy = parsed;
	return parsed;
}

static void native_prewarm(struct native_ctx *ctx)
{
	struct session_info sess;

	if (resolve_active_session(ctx, &sess) == 0) {
		(void)ensure_user_bus(ctx, &sess);
		(void)get_short_press_policy(ctx, &sess);
	}
}

static int run_native_action(struct native_ctx *ctx, const char *action, int pressed_dark)
{
	int64_t t0 = monotonic_us();
	struct session_info sess;

	if (resolve_active_session(ctx, &sess) < 0) {
		fprintf(stderr, "liuqin-power-keyd: no active user session on seat0; %s ignored\n",
			action);
		return 3;
	}

	if (!strcmp(action, "resuspend")) {
		bool ss_active = false, inhibited = true, sleep_blocked = true;
		int32_t dpms = 0;
		uint64_t idle_ms = 0;

		if (user_get_screensaver_active(ctx, &sess, &ss_active) < 0 || !ss_active)
			return 3;
		if (charger_wakeup_held())
			return 3;
		if (user_is_session_inhibited(ctx, &sess, 4, &inhibited) < 0 || inhibited)
			return 3;
		if (sys_sleep_block_inhibited(ctx, &sleep_blocked) < 0 || sleep_blocked)
			return 3;
		if (user_get_power_save_mode(ctx, &sess, &dpms) < 0 || dpms != 3)
			return HELPER_NOT_YET;
		if (user_get_idle_ms(ctx, &sess, &idle_ms) < 0)
			return 3;
		if (idle_ms < 20000)
			return HELPER_NOT_YET;
		if (write_state_file("suspend-requested") < 0)
			return 3;
		if (sys_suspend(ctx) < 0)
			return 1;
		fprintf(stderr, "liuqin-power-keyd: background wake, suspending again (%.2fms)\n",
			(monotonic_us() - t0) / 1000.0);
		return 0;
	}

	if (!strcmp(action, "short")) {
		enum short_policy policy = get_short_press_policy(ctx, &sess);
		bool turn_on;

		if (policy == POLICY_NOTHING)
			return 0;
		if (policy == POLICY_UNKNOWN)
			return 3;

		if (pressed_dark == 1) {
			turn_on = true;
		} else if (pressed_dark == 0) {
			turn_on = false;
		} else {
			char state[64] = { 0 };
			bool ss_active = false;
			int32_t dpms = 0;

			(void)read_sysfs_token(STATE_FILE, state, sizeof(state));
			(void)user_get_screensaver_active(ctx, &sess, &ss_active);
			(void)user_get_power_save_mode(ctx, &sess, &dpms);

			if (!strcmp(state, "suspend-requested"))
				turn_on = true;
			else if (!strcmp(state, "off") && ss_active)
				turn_on = true;
			else if (!strcmp(state, "on-locked") && ss_active)
				turn_on = false;
			else if (ss_active || dpms == 3)
				turn_on = true;
			else
				turn_on = false;
		}

		if (!turn_on) {
			const char *new_state = (policy == POLICY_SUSPEND) ?
						"suspend-requested" : "off";

			/* Blank panel FIRST (instant black!), then lock asynchronously (<5 ms total) */
			if (user_set_power_save_mode_async(ctx, &sess, 3) < 0)
				return 1;
			(void)sys_lock_sessions_async(ctx);
			(void)user_set_screensaver_active_async(ctx, &sess, true);
			if (write_state_file(new_state) < 0)
				return 3;
			ctx->last_target_dark = 1;
			ctx->last_target_ms = monotonic_ms();
			fprintf(stderr, "liuqin-power-keyd: display=off (pressed_dark=%d, dispatch=%.2fms)\n",
				pressed_dark, (monotonic_us() - t0) / 1000.0);
			if (policy == POLICY_SUSPEND) {
				if (sys_suspend(ctx) < 0)
					return 1;
				fprintf(stderr, "liuqin-power-keyd: suspend requested\n");
			}
		} else {
			if (user_set_power_save_mode_async(ctx, &sess, 0) < 0)
				return 1;
			if (write_state_file("on-locked") < 0)
				return 3;
			ctx->last_target_dark = 0;
			ctx->last_target_ms = monotonic_ms();
			fprintf(stderr, "liuqin-power-keyd: display=on (pressed_dark=%d, dispatch=%.2fms)\n",
				pressed_dark, (monotonic_us() - t0) / 1000.0);
		}
		return 0;
	}

	if (!strcmp(action, "long")) {
		if (user_start_power_menu(ctx, &sess) < 0)
			return 1;
		fprintf(stderr, "liuqin-power-keyd: power menu requested (dispatch=%.2fms)\n",
			(monotonic_us() - t0) / 1000.0);
		return 0;
	}

	return 64;
}

static int run_probe_native(void)
{
	struct native_ctx ctx = { .user_bus_uid = (uid_t)-1, .last_target_dark = -1 };
	struct session_info sess;
	bool ss_active = false, inhibited = false, sleep_blocked = false;
	int32_t dpms = -1;
	uint64_t idle_ms = 0;
	enum short_policy policy;
	int64_t t0, t1, t2;

	t0 = monotonic_us();
	if (resolve_active_session(&ctx, &sess) < 0) {
		fprintf(stderr, "probe-native: no active user session on seat0\n");
		native_cleanup(&ctx);
		return 3;
	}
	if (ensure_user_bus(&ctx, &sess) < 0) {
		fprintf(stderr, "probe-native: failed to connect user bus %s\n", sess.bus_path);
		native_cleanup(&ctx);
		return 1;
	}
	policy = get_short_press_policy(&ctx, &sess);
	t1 = monotonic_us();

	/* Now measure warm zero-fork dispatch latency across all read queries */
	if (resolve_active_session(&ctx, &sess) < 0 ||
	    get_short_press_policy(&ctx, &sess) != policy ||
	    user_get_screensaver_active(&ctx, &sess, &ss_active) < 0 ||
	    user_get_power_save_mode(&ctx, &sess, &dpms) < 0 ||
	    user_is_session_inhibited(&ctx, &sess, 4, &inhibited) < 0 ||
	    user_get_idle_ms(&ctx, &sess, &idle_ms) < 0 ||
	    sys_sleep_block_inhibited(&ctx, &sleep_blocked) < 0) {
		fprintf(stderr, "probe-native: D-Bus query failed\n");
		native_cleanup(&ctx);
		return 1;
	}
	t2 = monotonic_us();

	printf("probe-native OK: user=%s(%u:%u) policy=%d dark=%d ss_active=%d dpms=%d inhibited=%d sleep_blocked=%d idle_ms=%llu charger_held=%d cold=%.2fms warm_full_roundtrip=%.2fms\n",
	       sess.name, sess.uid, sess.gid, (int)policy, sample_display_dark(),
	       ss_active, dpms, inhibited, sleep_blocked,
	       (unsigned long long)idle_ms, charger_wakeup_held(),
	       (t1 - t0) / 1000.0, (t2 - t1) / 1000.0);
	native_cleanup(&ctx);
	return 0;
}

/* ==================== Input & Helper Fallback ==================== */

static bool bit_set(const unsigned long *bits, unsigned int bit)
{
	return bits[bit / BITS_PER_LONG] & (1UL << (bit % BITS_PER_LONG));
}

static bool is_exact_power_key(int fd)
{
	unsigned long event_bits[NBITS(EV_MAX + 1)] = { 0 };
	unsigned long key_bits[NBITS(KEY_MAX + 1)] = { 0 };
	char name[128] = { 0 };

	if (ioctl(fd, EVIOCGNAME(sizeof(name)), name) < 0 ||
	    strcmp(name, POWER_KEY_NAME))
		return false;
	if (ioctl(fd, EVIOCGBIT(0, sizeof(event_bits)), event_bits) < 0 ||
	    !bit_set(event_bits, EV_KEY))
		return false;
	if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0)
		return false;
	return bit_set(key_bits, KEY_POWER);
}

static int open_power_key(bool *currently_down)
{
	DIR *dir;
	struct dirent *entry;
	int result = -1;

	*currently_down = false;
	dir = opendir("/dev/input");
	if (!dir)
		return -1;

	while ((entry = readdir(dir)) != NULL) {
		unsigned long key_state[NBITS(KEY_MAX + 1)] = { 0 };
		char path[256];
		int clock_id = CLOCK_MONOTONIC;
		int fd;

		if (strncmp(entry->d_name, "event", 5))
			continue;
		if (snprintf(path, sizeof(path), "/dev/input/%s", entry->d_name) >=
		    (int)sizeof(path))
			continue;
		fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;
		if (!is_exact_power_key(fd)) {
			close(fd);
			continue;
		}

		(void)ioctl(fd, EVIOCSCLOCKID, &clock_id);
		if (ioctl(fd, EVIOCGKEY(sizeof(key_state)), key_state) == 0)
			*currently_down = bit_set(key_state, KEY_POWER);
		result = fd;
		fprintf(stderr, "liuqin-power-keyd: attached %s (%s)%s\n",
			path, POWER_KEY_NAME,
			*currently_down ? ", ignoring held key until release" : "");
		break;
	}
	closedir(dir);
	return result;
}

static int run_external_helper(const char *helper, const char *action, int pressed_dark)
{
	int64_t deadline;
	pid_t pid;
	int status;

	pid = fork();
	if (pid < 0) {
		perror("liuqin-power-keyd: fork action helper");
		return -1;
	}
	if (pid == 0) {
		(void)setpgid(0, 0);
		if (pressed_dark >= 0)
			(void)setenv("LIUQIN_PRESSED_DARK", pressed_dark ? "1" : "0", 1);
		else
			(void)unsetenv("LIUQIN_PRESSED_DARK");
		execl(helper, helper, action, (char *)NULL);
		perror("liuqin-power-keyd: exec action helper");
		_exit(127);
	}
	(void)setpgid(pid, pid);

	deadline = monotonic_ms();
	if (deadline < 0)
		deadline = 0;
	deadline += ACTION_TIMEOUT_MS;
	for (;;) {
		pid_t waited = waitpid(pid, &status, WNOHANG);
		struct timespec pause = { .tv_nsec = 20 * 1000 * 1000 };

		if (waited == pid)
			break;
		if (waited < 0 && errno != EINTR) {
			perror("liuqin-power-keyd: wait action helper");
			return -1;
		}
		if (stopping || monotonic_ms() >= deadline) {
			(void)kill(-pid, SIGKILL);
			(void)kill(pid, SIGKILL);
			do {
				waited = waitpid(pid, &status, 0);
			} while (waited < 0 && errno == EINTR);
			fprintf(stderr, "liuqin-power-keyd: %s action killed (%s)\n",
				action, stopping ? "service stopping" : "timeout");
			return -1;
		}
		(void)nanosleep(&pause, NULL);
	}

	if (!WIFEXITED(status)) {
		fprintf(stderr, "liuqin-power-keyd: %s action failed status=%d\n",
			action, status);
		return -1;
	}
	return WEXITSTATUS(status);
}

static int dispatch_action(struct native_ctx *ctx, const char *helper,
			   const char *action, int pressed_dark)
{
	if (helper)
		return run_external_helper(helper, action, pressed_dark);
	return run_native_action(ctx, action, pressed_dark);
}

static int run_action(struct native_ctx *ctx, const char *helper,
		      const char *action, int pressed_dark)
{
	int status = dispatch_action(ctx, helper, action, pressed_dark);

	if (status) {
		if (status > 0)
			fprintf(stderr, "liuqin-power-keyd: %s action failed status=%d\n",
				action, status);
		return -1;
	}
	fprintf(stderr, "liuqin-power-keyd: %s action complete\n", action);
	return 0;
}

static void background_resumed(struct background_wake *bg, int64_t now_ms)
{
	bg->armed = true;
	bg->next_ms = now_ms + RESUSPEND_FIRST_MS;
	bg->deadline_ms = now_ms + RESUSPEND_WINDOW_MS;
}

static void background_cancel(struct background_wake *bg, const char *why)
{
	if (!bg->armed)
		return;
	bg->armed = false;
	fprintf(stderr, "liuqin-power-keyd: background wake ended: %s\n", why);
}

static void background_advance(struct native_ctx *ctx, struct background_wake *bg,
			       int64_t now_ms, const char *helper)
{
	int status;

	if (!bg->armed || now_ms < bg->next_ms)
		return;
	status = dispatch_action(ctx, helper, "resuspend", -1);
	if (status == HELPER_NOT_YET && now_ms + RESUSPEND_RETRY_MS <= bg->deadline_ms) {
		bg->next_ms = now_ms + RESUSPEND_RETRY_MS;
		return;
	}
	background_cancel(bg, status == 0 ? "suspend requested" :
			  status == HELPER_NOT_YET ? "session stayed visible or active" :
			  "session not eligible");
}

static int background_timeout_ms(const struct background_wake *bg, int64_t now_ms)
{
	if (!bg->armed)
		return RECONNECT_MS;
	if (bg->next_ms <= now_ms)
		return 0;
	if (bg->next_ms - now_ms > RECONNECT_MS)
		return RECONNECT_MS;
	return (int)(bg->next_ms - now_ms);
}

static void fsm_reset(struct power_fsm *fsm, bool ignore_until_release)
{
	fsm->pressed = false;
	fsm->long_fired = false;
	fsm->woke_on_press = false;
	fsm->ignore_until_release = ignore_until_release;
	fsm->pressed_dark = -1;
	fsm->pressed_at_ms = 0;
}

static void fsm_advance(struct native_ctx *ctx, struct power_fsm *fsm,
			int64_t now_ms, const char *helper)
{
	if (!fsm->pressed || fsm->long_fired || fsm->ignore_until_release)
		return;
	if (now_ms - fsm->pressed_at_ms < LONG_PRESS_MS)
		return;

	fsm->long_fired = true;
	fprintf(stderr, "liuqin-power-keyd: long press >=%dms; requesting dialog\n",
		LONG_PRESS_MS);
	(void)run_action(ctx, helper, "long", -1);
}

static bool fsm_handle(struct native_ctx *ctx, struct power_fsm *fsm,
		       enum fsm_event event, int64_t now_ms, const char *helper)
{
	int64_t held_ms;

	if (event != FSM_STOP)
		fsm_advance(ctx, fsm, now_ms, helper);

	switch (event) {
	case FSM_PRESS:
		if (fsm->ignore_until_release || fsm->pressed)
			break;
		fsm->pressed = true;
		fsm->long_fired = false;
		fsm->woke_on_press = false;
		fsm->pressed_at_ms = now_ms;
		if (fsm->test_mode) {
			fsm->pressed_dark = -1;
		} else if (ctx->last_target_dark >= 0 &&
			   now_ms >= ctx->last_target_ms &&
			   now_ms <= ctx->last_target_ms + 900) {
			fsm->pressed_dark = ctx->last_target_dark;
		} else if (fsm->last_resume_ms > 0 &&
			   now_ms >= fsm->last_resume_ms - 500 &&
			   now_ms <= fsm->last_resume_ms + RESUME_WAKE_GRACE_MS) {
			fsm->pressed_dark = 1;
		} else {
			fsm->pressed_dark = sample_display_dark();
		}
		/* Android-style instant wake on press when screen is dark (cuts 150-250 ms wait!) */
		if (!fsm->test_mode && fsm->pressed_dark == 1) {
			fsm->woke_on_press = true;
			fprintf(stderr, "liuqin-power-keyd: instant wake on press (pressed_dark=1)\n");
			(void)run_action(ctx, helper, "short", 1);
		}
		break;
	case FSM_REPEAT:
		break;
	case FSM_RELEASE: {
		int pressed_dark;

		if (fsm->ignore_until_release) {
			fsm_reset(fsm, false);
			break;
		}
		if (!fsm->pressed)
			break;
		held_ms = now_ms - fsm->pressed_at_ms;
		pressed_dark = fsm->pressed_dark;
		if (fsm->long_fired || fsm->woke_on_press) {
			if (fsm->woke_on_press && !fsm->long_fired)
				fprintf(stderr, "liuqin-power-keyd: release after instant wake (%lldms)\n",
					(long long)held_ms);
			fsm_reset(fsm, false);
			break;
		}
		fsm_reset(fsm, false);
		if (held_ms < SHORT_PRESS_MIN_MS) {
			fprintf(stderr, "liuqin-power-keyd: ignored %lldms bounce\n",
				(long long)held_ms);
			break;
		}
		fprintf(stderr, "liuqin-power-keyd: short press %lldms (pressed_dark=%d)\n",
			(long long)held_ms, pressed_dark);
		(void)run_action(ctx, helper, "short", pressed_dark);
		break;
	}
	case FSM_SYNC_DROPPED:
	case FSM_RECONNECT_DOWN:
		fsm_reset(fsm, true);
		break;
	case FSM_DISCONNECT:
	case FSM_RECONNECT_UP:
		fsm_reset(fsm, false);
		break;
	case FSM_STOP:
		fsm_reset(fsm, false);
		return false;
	}
	return true;
}

static int poll_timeout_ms(const struct power_fsm *fsm, int64_t now_ms)
{
	int64_t remaining;

	if (!fsm->pressed || fsm->long_fired || fsm->ignore_until_release)
		return RECONNECT_MS;
	remaining = fsm->pressed_at_ms + LONG_PRESS_MS - now_ms;
	if (remaining <= 0)
		return 0;
	if (remaining > RECONNECT_MS)
		return RECONNECT_MS;
	return (int)remaining;
}

static int run_test_script(const char *path, const char *helper)
{
	struct native_ctx ctx = { .user_bus_uid = (uid_t)-1, .last_target_dark = -1 };
	struct power_fsm fsm = { .test_mode = true, .pressed_dark = -1 };
	struct background_wake bg = { 0 };
	char action[32];
	long long offset;
	long long previous = -1;
	FILE *stream;

	stream = fopen(path, "r");
	if (!stream) {
		perror("liuqin-power-keyd: open test script");
		return 1;
	}
	while (fscanf(stream, "%lld %31s", &offset, action) == 2) {
		enum fsm_event event;

		if (offset < previous || offset < 0) {
			fclose(stream);
			native_cleanup(&ctx);
			return 64;
		}
		previous = offset;
		if (!strcmp(action, "press"))
			event = FSM_PRESS;
		else if (!strcmp(action, "repeat"))
			event = FSM_REPEAT;
		else if (!strcmp(action, "release"))
			event = FSM_RELEASE;
		else if (!strcmp(action, "syn-dropped"))
			event = FSM_SYNC_DROPPED;
		else if (!strcmp(action, "disconnect"))
			event = FSM_DISCONNECT;
		else if (!strcmp(action, "reconnect-up"))
			event = FSM_RECONNECT_UP;
		else if (!strcmp(action, "reconnect-down"))
			event = FSM_RECONNECT_DOWN;
		else if (!strcmp(action, "signal"))
			event = FSM_STOP;
		else if (!strcmp(action, "resume")) {
			background_resumed(&bg, offset);
			continue;
		} else if (!strcmp(action, "tick")) {
			fsm_advance(&ctx, &fsm, offset, helper);
			background_advance(&ctx, &bg, offset, helper);
			continue;
		} else {
			fclose(stream);
			native_cleanup(&ctx);
			return 64;
		}
		if (event == FSM_PRESS)
			background_cancel(&bg, "power key");
		if (!fsm_handle(&ctx, &fsm, event, offset, helper))
			break;
	}
	if (ferror(stream)) {
		fclose(stream);
		native_cleanup(&ctx);
		return 1;
	}
	fclose(stream);
	native_cleanup(&ctx);
	return 0;
}

static int run_daemon(const char *helper)
{
	struct native_ctx ctx = { .user_bus_uid = (uid_t)-1, .last_target_dark = -1 };
	struct power_fsm fsm = { .pressed_dark = -1 };
	struct background_wake bg = { 0 };
	int64_t asleep_ms = suspended_ms();
	int fd = -1;

	if (!helper)
		native_prewarm(&ctx);

	while (!stopping) {
		struct pollfd poll_fd;
		bool currently_down;
		int64_t now_ms, slept_ms;
		int rc, timeout;

		if (fd < 0) {
			fd = open_power_key(&currently_down);
			if (fd < 0) {
				struct timespec pause = { .tv_sec = 1 };

				(void)nanosleep(&pause, NULL);
				continue;
			}
			fsm_reset(&fsm, currently_down);
		}

		now_ms = monotonic_ms();
		if (now_ms < 0) {
			native_cleanup(&ctx);
			return 1;
		}
		poll_fd.fd = fd;
		poll_fd.events = POLLIN;
		poll_fd.revents = 0;
		timeout = poll_timeout_ms(&fsm, now_ms);
		if (background_timeout_ms(&bg, now_ms) < timeout)
			timeout = background_timeout_ms(&bg, now_ms);
		rc = poll(&poll_fd, 1, timeout);
		if (rc < 0) {
			if (errno == EINTR)
				continue;
			perror("liuqin-power-keyd: poll");
			native_cleanup(&ctx);
			return 1;
		}
		now_ms = monotonic_ms();
		if (now_ms < 0) {
			native_cleanup(&ctx);
			return 1;
		}
		slept_ms = suspended_ms();
		if (slept_ms >= 0 && asleep_ms >= 0 &&
		    slept_ms - asleep_ms >= RESUME_MIN_SLEEP_MS) {
			fprintf(stderr, "liuqin-power-keyd: resumed after %lld ms asleep\n",
				(long long)(slept_ms - asleep_ms));
			fsm.last_resume_ms = now_ms;
			background_resumed(&bg, now_ms);
		}
		if (slept_ms >= 0)
			asleep_ms = slept_ms;
		if (rc == 0) {
			fsm_advance(&ctx, &fsm, now_ms, helper);
			background_advance(&ctx, &bg, now_ms, helper);
			continue;
		}
		if (poll_fd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
			fprintf(stderr, "liuqin-power-keyd: input device disappeared\n");
			close(fd);
			fd = -1;
			fsm_handle(&ctx, &fsm, FSM_DISCONNECT, now_ms, helper);
			continue;
		}
		if (poll_fd.revents & POLLIN) {
			struct input_event input_event;
			ssize_t got;

			while ((got = read(fd, &input_event, sizeof(input_event))) ==
			       (ssize_t)sizeof(input_event)) {
				enum fsm_event event;
				int64_t event_ms;

				if (stopping)
					break;
				now_ms = monotonic_ms();
				if (now_ms < 0) {
					native_cleanup(&ctx);
					return 1;
				}
				event_ms = input_event_ms(&input_event, now_ms);

				if (input_event.type == EV_SYN &&
				    input_event.code == SYN_DROPPED) {
					fsm_handle(&ctx, &fsm, FSM_SYNC_DROPPED,
						   event_ms, helper);
					continue;
				}
				if (input_event.type != EV_KEY ||
				    input_event.code != KEY_POWER)
					continue;
				if (input_event.value == 0)
					event = FSM_RELEASE;
				else if (input_event.value == 1) {
					event = FSM_PRESS;
					background_cancel(&bg, "power key");
				} else if (input_event.value == 2)
					event = FSM_REPEAT;
				else
					continue;
				fsm_handle(&ctx, &fsm, event, event_ms, helper);
				if (stopping)
					break;
			}
			if (got == 0 || (got < 0 && errno != EAGAIN && errno != EINTR)) {
				fprintf(stderr, "liuqin-power-keyd: input read failed: %s\n",
					got == 0 ? "end of file" : strerror(errno));
				close(fd);
				fd = -1;
				fsm_handle(&ctx, &fsm, FSM_DISCONNECT, now_ms, helper);
			}
		}
	}

	if (fd >= 0)
		close(fd);
	fsm_handle(&ctx, &fsm, FSM_STOP, 0, helper);
	native_cleanup(&ctx);
	fprintf(stderr, "liuqin-power-keyd: stopped without a power action\n");
	return 0;
}

int main(int argc, char **argv)
{
	const char *action_helper = NULL; /* NULL = native zero-fork sd-bus */
	const char *test_script = NULL;
	bool probe_native = false;
	struct sigaction action = { 0 };
	int i;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--action-helper") && i + 1 < argc)
			action_helper = argv[++i];
		else if (!strcmp(argv[i], "--test-script") && i + 1 < argc)
			test_script = argv[++i];
		else if (!strcmp(argv[i], "--probe-native"))
			probe_native = true;
		else {
			fprintf(stderr,
				"usage: %s [--action-helper PATH] [--test-script PATH] [--probe-native]\n",
				argv[0]);
			return 64;
		}
	}

	action.sa_handler = handle_signal;
	sigemptyset(&action.sa_mask);
	if (sigaction(SIGTERM, &action, NULL) < 0 ||
	    sigaction(SIGINT, &action, NULL) < 0) {
		perror("liuqin-power-keyd: sigaction");
		return 1;
	}
	if (probe_native)
		return run_probe_native();
	if (test_script)
		return run_test_script(test_script, action_helper);
	return run_daemon(action_helper);
}
