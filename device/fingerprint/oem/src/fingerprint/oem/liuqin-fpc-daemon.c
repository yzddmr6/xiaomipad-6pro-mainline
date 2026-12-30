// SPDX-License-Identifier: BSD-2-Clause
/*
 * liuqin-fpc-daemon v2: Persistent native C biometric daemon for Xiaomi Pad 6 Pro (liuqin).
 *
 * Architecture (100% native fpcliu TA multi-template design):
 * - Owns a single unified fpcliu TA database (/var/lib/liuqin-fingerprint/unified-ta.db)
 *   containing ALL enrolled fingers (up to TA max_templates), loaded ONCE at boot for
 *   0 ms DB load overhead and O(1) ~130-180 ms 1-touch multi-finger identification via
 *   native BIO_IDENTIFY (11/4) returning the exact matched uint32_t template_id.
 * - Automatic garbage collection of deleted fingers via native BIO_DELETE_TEMPLATE (11/9)
 *   verified against Xiaomi OS3.0.7.0 vendor_a/lib64/hw/fingerprint.fpc.so.
 * - Zero global firmware_class/parameters/path mutation (uses /lib/firmware/updates/fpcliu.*).
 * - Native logind PrepareForSleep delay inhibitor (keeps FPC1264 in ~20 uA IRQ-wait across s2idle).
 * - Rock-solid single-touch screen-off wake+unlock (both idle-blanked and s2idle) using exact
 *   bl_power + DRM DSI DPMS detection, 700 ms + finger-lift anti-reunlock guard, and native
 *   Mutter DisplayConfig PowerSaveMode=0 + ScreenSaver SimulateUserActivity + KEY_WAKEUP wake.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <linux/tee.h>
#include <linux/uinput.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-daemon.h>
#include <time.h>
#include <unistd.h>

#include <glib.h>
#include <libfprint-2/fprint.h>

#define QSEE_IMPL_ID            5u
#define APP_NAME                "fpcliu"
#define KEYMASTER_APP_NAME      "keymaster64"
#define REQUEST_SIZE            64u
#define RESPONSE_SIZE           64u
#define KEYMASTER_RESPONSE_SIZE 960u
#define PAYLOAD_SIZE            4096u
#define DB_PAYLOAD_SIZE         262144u /* 256 KiB -> ~21 ms per 772 KiB DB */
#define HAT_SIZE                69u
#define MAX_TEMPLATES           25
#define MAX_DB_BYTES            (16u * 1024u * 1024u)
#define DBUS_TIMEOUT_USEC       (3ULL * 1000000ULL)

#define RUN_DIR                 "/run/liuqin-fpc-daemon"
#define SOCK_PATH               "/run/liuqin-fpc-daemon/sock"
#define OEM_RUNTIME_DIR         "/usr/local/lib/liuqin-fpc-oem"
#define RPMB_SUPPLICANT_BIN     OEM_RUNTIME_DIR "/ufs-rpmb-provider/liuqin-rpmb-supplicant"
#define TA_STATE_DIR            "/run/liuqin-fpc-oem-runtime/ta-files"
#define FPRINT_BASE_DIR         "/var/lib/fprint"
#define UNIFIED_DB_DIR          "/var/lib/liuqin-fingerprint"
#define UNIFIED_DB_PATH         "/var/lib/liuqin-fingerprint/unified-ta.db"
#define POWER_STATE_DIR         "/run/liuqin-power-keyd"
#define POWER_STATE_FILE        "/run/liuqin-power-keyd/display-state"
#define WAKE_CACHE_TTL_MS       5000.0
#define DARK_ARM_DELAY_MS       250.0

static double now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* ==================== QSEECOM / fpcliu TA Layer ==================== */
struct shared {
	int id;
	void *address;
	size_t size;
};

enum query_kind {
	SENSOR_INIT,
	SENSOR_SLEEP,
	SENSOR_CHECK_FINGER_LOST,
	SENSOR_WAIT_FINGER_LOST,
	SENSOR_WAIT_FINGER_DOWN,
	SENSOR_CHECK_FINGER_STATE,
	BIO_INIT,
	BIO_SET_GID,
	BIO_SET_ACTIVE_GROUP,
	BIO_UPDATE_TEMPLATE,
	BIO_LOAD_INSTANCE_DATA,
	CAPTURE_ENROL
};

struct session_info {
	uid_t uid;
	gid_t gid;
	char name[64];
	char bus_path[128];
};

struct daemon_state {
	int power_fd;
	int loader_fd;
	int client_fd;
	uint32_t loader_session;
	uint32_t client_session;
	pid_t supplicant_pid;
	bool resident;
	bool paused_for_enrol;
	bool sleeping;
	bool sensor_armed_idle;
	bool unified_loaded;
	uint32_t max_templates;
	struct timespec loaded_db_mtime;
	off_t loaded_db_size;

	/* Screen-off dark transition tracking (prevents immediate re-unlock on power-button lock) */
	bool was_dark;
	double dark_since_ms;
	double last_nomatch_ms;

	/* One-shot TrustZone-verified screen-off wake match cache */
	bool wake_cache_valid;
	double wake_cache_ts_ms;
	uint32_t wake_cache_tid;

	/* Persistent uinput device for KEY_WAKEUP */
	int uinput_fd;

	/* sd-bus: system bus (PrepareForSleep + Seat0) and cached user bus (PowerSaveMode=0) */
	sd_bus *bus;
	sd_bus *user_bus;
	uid_t user_bus_uid;
	int inhibit_fd;
};

static int open_qsee_device(int privileged)
{
	struct tee_ioctl_version_data version;
	char path[32];
	for (int i = 0; i < 8; i++) {
		snprintf(path, sizeof(path), privileged ? "/dev/teepriv%d" : "/dev/tee%d", i);
		int fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		if (!ioctl(fd, TEE_IOC_VERSION, &version) && version.impl_id == QSEE_IMPL_ID)
			return fd;
		close(fd);
	}
	errno = ENODEV;
	return -1;
}

static int allocate_shared(int fd, size_t size, struct shared *memory)
{
	struct tee_ioctl_shm_alloc_data allocation = { .size = size };
	int shm_fd = ioctl(fd, TEE_IOC_SHM_ALLOC, &allocation);
	if (shm_fd < 0)
		return -1;
	memory->address = mmap(NULL, allocation.size, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
	close(shm_fd);
	if (memory->address == MAP_FAILED) {
		memory->address = NULL;
		return -1;
	}
	memory->id = allocation.id;
	memory->size = allocation.size;
	memset(memory->address, 0, memory->size);
	return 0;
}

static int open_named_session(int fd, const char *app_name, uint32_t *session_id)
{
	uint64_t storage[(sizeof(struct tee_ioctl_open_session_arg) +
			  sizeof(struct tee_ioctl_param) + 7) / 8] = {};
	struct tee_ioctl_open_session_arg *session = (void *)storage;
	struct tee_ioctl_param *param = session->params;
	struct tee_ioctl_buf_data data = { .buf_ptr = (uintptr_t)storage, .buf_len = sizeof(storage) };
	struct shared name = {};

	if (allocate_shared(fd, 64, &name))
		return -1;
	memcpy(name.address, app_name, strlen(app_name) + 1);
	session->num_params = 1;
	param[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INPUT;
	param[0].b = strlen(app_name) + 1;
	param[0].c = name.id;
	int result = ioctl(fd, TEE_IOC_OPEN_SESSION, &data);
	int saved = errno;
	munmap(name.address, name.size);
	if (result) {
		errno = saved;
		return -1;
	}
	if (session->ret) {
		errno = EPROTO;
		return -1;
	}
	*session_id = session->session;
	return 0;
}

static int invoke_payload(int fd, uint32_t session_id, const struct shared *payload)
{
	uint64_t storage[(sizeof(struct tee_ioctl_invoke_arg) +
			  4 * sizeof(struct tee_ioctl_param) + 7) / 8] = {};
	struct tee_ioctl_invoke_arg *invoke = (void *)storage;
	struct tee_ioctl_param *param = invoke->params;
	struct tee_ioctl_buf_data data = { .buf_ptr = (uintptr_t)storage, .buf_len = sizeof(storage) };
	struct shared request = {}, response = {};
	int result = -1;

	if (allocate_shared(fd, REQUEST_SIZE, &request) ||
	    allocate_shared(fd, RESPONSE_SIZE, &response))
		goto out;
	((uint32_t *)request.address)[0] = (uint32_t)payload->size;
	invoke->session = session_id;
	invoke->num_params = 4;
	param[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INPUT;
	param[0].b = REQUEST_SIZE;
	param[0].c = request.id;
	param[1].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_OUTPUT;
	param[1].b = RESPONSE_SIZE;
	param[1].c = response.id;
	param[2].attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_INPUT;
	param[2].a = 4;
	param[2].b = 4;
	param[3].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INOUT;
	param[3].b = payload->size;
	param[3].c = payload->id;
	if (ioctl(fd, TEE_IOC_INVOKE, &data))
		goto out;
	if (invoke->ret) {
		errno = EPROTO;
		goto out;
	}
	result = (int32_t)((uint32_t *)response.address)[0];
out:
	if (response.address)
		munmap(response.address, response.size);
	if (request.address)
		munmap(request.address, request.size);
	return result;
}

static int keymaster_request(uint32_t command, uint32_t argument, struct shared *response)
{
	uint64_t storage[(sizeof(struct tee_ioctl_invoke_arg) +
			  2 * sizeof(struct tee_ioctl_param) + 7) / 8] = {};
	struct tee_ioctl_invoke_arg *invoke = (void *)storage;
	struct tee_ioctl_param *param = invoke->params;
	struct tee_ioctl_buf_data data = { .buf_ptr = (uintptr_t)storage, .buf_len = sizeof(storage) };
	struct shared request = {};
	uint32_t km_session;
	int km_fd = open_qsee_device(0);
	int result = -1;

	if (km_fd < 0 || open_named_session(km_fd, KEYMASTER_APP_NAME, &km_session))
		goto out;
	if (allocate_shared(km_fd, REQUEST_SIZE, &request) ||
	    allocate_shared(km_fd, KEYMASTER_RESPONSE_SIZE, response))
		goto out;
	((uint32_t *)request.address)[0] = command;
	((uint32_t *)request.address)[1] = argument;
	invoke->session = km_session;
	invoke->num_params = 2;
	param[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INPUT;
	param[0].b = REQUEST_SIZE;
	param[0].c = request.id;
	param[1].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_OUTPUT;
	param[1].b = KEYMASTER_RESPONSE_SIZE;
	param[1].c = response->id;
	if (ioctl(km_fd, TEE_IOC_INVOKE, &data) || invoke->ret)
		goto out;
	result = (((int32_t *)response->address)[0] == 0) ? 0 : -1;
out:
	if (request.address)
		munmap(request.address, request.size);
	if (km_fd >= 0)
		close(km_fd);
	return result;
}

static int init_hw_auth(int fpc_fd, uint32_t fpc_session)
{
	struct shared response = {}, fpc_payload = {};
	int result = -1;

	if (keymaster_request(0x205, 2, &response))
		goto out;
	uint32_t *rsp_words = response.address;
	uint32_t offset = rsp_words[1], length = rsp_words[2];
	if (!length || offset > KEYMASTER_RESPONSE_SIZE ||
	    length > KEYMASTER_RESPONSE_SIZE - offset || length > PAYLOAD_SIZE - 16u)
		goto out;
	if (allocate_shared(fpc_fd, PAYLOAD_SIZE, &fpc_payload))
		goto out;
	uint32_t *w = fpc_payload.address;
	w[0] = 3;
	w[1] = 5;
	w[3] = length;
	memcpy((uint8_t *)fpc_payload.address + 16, (uint8_t *)response.address + offset, length);
	explicit_bzero(response.address, response.size);
	if (!invoke_payload(fpc_fd, fpc_session, &fpc_payload))
		result = 0;
out:
	if (fpc_payload.address) {
		explicit_bzero(fpc_payload.address, fpc_payload.size);
		munmap(fpc_payload.address, fpc_payload.size);
	}
	if (response.address) {
		explicit_bzero(response.address, response.size);
		munmap(response.address, response.size);
	}
	return result;
}

static uint32_t query_max_templates(int fd, uint32_t session)
{
	struct shared payload = {};
	uint32_t max_t = 5;
	if (allocate_shared(fd, PAYLOAD_SIZE, &payload))
		return max_t;
	uint32_t *w = payload.address;
	w[0] = 12;
	w[1] = 1;
	w[5] = 0x400;
	if (invoke_payload(fd, session, &payload) == 0 && w[4] > 0 && w[4] <= MAX_TEMPLATES)
		max_t = w[4];
	explicit_bzero(payload.address, payload.size);
	munmap(payload.address, payload.size);
	return max_t;
}

static int query_output(int fd, uint32_t session_id, enum query_kind kind, uint32_t *out_w2)
{
	struct shared payload = {};
	if (allocate_shared(fd, PAYLOAD_SIZE, &payload))
		return -1;
	uint32_t *w = payload.address;
	switch (kind) {
	case SENSOR_INIT:              w[0] = 10; w[1] = 0; break;
	case SENSOR_SLEEP:             w[0] = 10; w[1] = 5; break;
	case SENSOR_CHECK_FINGER_LOST: w[0] = 10; w[1] = 1; break;
	case SENSOR_WAIT_FINGER_LOST:  w[0] = 10; w[1] = 2; break;
	case SENSOR_WAIT_FINGER_DOWN:  w[0] = 10; w[1] = 3; break;
	case SENSOR_CHECK_FINGER_STATE:w[0] = 10; w[1] = 11; break;
	case CAPTURE_ENROL:            w[0] = 10; w[1] = 4; w[2] = 1; break;
	case BIO_INIT:                 w[0] = 11; w[1] = 0; break;
	case BIO_SET_GID:              w[0] = 11; w[1] = 20; w[2] = 0; break;
	case BIO_SET_ACTIVE_GROUP:     w[0] = 11; w[1] = 10; break;
	case BIO_UPDATE_TEMPLATE:      w[0] = 11; w[1] = 5; break;
	case BIO_LOAD_INSTANCE_DATA:   w[0] = 11; w[1] = 19; break;
	}
	int status = invoke_payload(fd, session_id, &payload);
	if (out_w2)
		*out_w2 = w[2];
	explicit_bzero(payload.address, payload.size);
	munmap(payload.address, payload.size);
	return status;
}

/* Native 11/8 fpc_tee_get_finger_ids (verified in vendor_a fingerprint.fpc.so @ 0x3b9b8) */
static int ta_get_finger_ids(int fd, uint32_t session, uint32_t max_slots,
			     uint32_t out_ids[MAX_TEMPLATES], uint32_t *out_count)
{
	struct shared payload = {};
	if (max_slots == 0 || max_slots > MAX_TEMPLATES)
		max_slots = MAX_TEMPLATES;
	if (allocate_shared(fd, 256, &payload))
		return -1;
	uint32_t *w = payload.address;
	w[0] = 11;
	w[1] = 8;
	w[2] = max_slots;
	int status = invoke_payload(fd, session, &payload);
	int ret = -1;
	if (status == 0 && w[0] == 11 && w[1] == 8 && w[2] <= max_slots) {
		*out_count = w[2];
		for (uint32_t i = 0; i < w[2]; i++)
			out_ids[i] = w[3 + i];
		ret = 0;
	}
	explicit_bzero(payload.address, payload.size);
	munmap(payload.address, payload.size);
	return ret;
}

/* Native 11/9 fpc_tee_delete_template (verified in vendor_a fingerprint.fpc.so @ 0x3badc) */
static int ta_delete_template(int fd, uint32_t session, uint32_t tid)
{
	struct shared payload = {};
	if (allocate_shared(fd, PAYLOAD_SIZE, &payload))
		return -1;
	uint32_t *w = payload.address;
	w[0] = 11;
	w[1] = 9;
	w[2] = tid;
	int status = invoke_payload(fd, session, &payload);
	explicit_bzero(payload.address, payload.size);
	munmap(payload.address, payload.size);
	return status;
}

static int db_command(int fd, uint32_t session, uint32_t cmd,
		      uint32_t w3, uint32_t w4, void *chunk, bool is_input, uint32_t *size_out)
{
	struct shared payload = {};
	size_t alloc_sz = (chunk && w3 > PAYLOAD_SIZE - 16u) ? DB_PAYLOAD_SIZE : PAYLOAD_SIZE;
	if (allocate_shared(fd, alloc_sz, &payload))
		return -1;
	uint32_t *w = payload.address;
	w[0] = 4;
	w[1] = cmd;
	w[3] = w3;
	w[4] = w4;
	if (is_input && chunk && w3)
		memcpy((uint8_t *)payload.address + 16, chunk, w3);
	int status = invoke_payload(fd, session, &payload);
	if (size_out)
		*size_out = w[3];
	if (status >= 0 && chunk && !is_input && w3)
		memcpy(chunk, (uint8_t *)payload.address + 16, w3);
	explicit_bzero(payload.address, payload.size);
	munmap(payload.address, payload.size);
	return status;
}

static int load_database_mem(int fd, uint32_t session, const uint8_t *buf, size_t len)
{
	if (!buf || len == 0 || len > MAX_DB_BYTES)
		return -1;
	const size_t max_chunk = DB_PAYLOAD_SIZE - 16u;
	uint32_t remaining = (uint32_t)len;
	size_t offset = 0;
	int result = -1;

	if (db_command(fd, session, 14, 1, remaining, NULL, false, NULL))
		return -1;
	while (remaining) {
		uint32_t count = (remaining < max_chunk) ? remaining : (uint32_t)max_chunk;
		int status = db_command(fd, session, 17, count, 0,
					(void *)(buf + offset), true, NULL);
		if (status < 0 || (uint32_t)status != remaining - count)
			goto finish;
		offset += count;
		remaining = (uint32_t)status;
	}
	result = 0;
finish:
	if (db_command(fd, session, 15, 0, 0, NULL, false, NULL))
		result = -1;
	return result;
}

static int export_database_mem(int fd, uint32_t session, uint8_t **out_buf, size_t *out_len)
{
	uint32_t total = 0;
	if (db_command(fd, session, 6, 0, 0, NULL, false, &total) || !total || total > MAX_DB_BYTES)
		return -1;
	uint8_t *buf = malloc(total);
	if (!buf)
		return -1;
	if (db_command(fd, session, 14, 0, total, NULL, false, NULL)) {
		free(buf);
		return -1;
	}
	const size_t max_chunk = DB_PAYLOAD_SIZE - 16u;
	uint32_t remaining = total;
	size_t offset = 0;
	int result = -1;
	while (remaining) {
		uint32_t count = (remaining < max_chunk) ? remaining : (uint32_t)max_chunk;
		int status = db_command(fd, session, 16, count, 0, buf + offset, false, NULL);
		if (status < 0 || (uint32_t)status != remaining - count)
			goto finish;
		offset += count;
		remaining = (uint32_t)status;
	}
	result = 0;
finish:
	if (db_command(fd, session, 15, 0, 0, NULL, false, NULL))
		result = -1;
	if (result) {
		explicit_bzero(buf, total);
		free(buf);
		return -1;
	}
	*out_buf = buf;
	*out_len = total;
	return 0;
}

static int set_auth_challenge(int fd, uint32_t session, uint64_t *challenge)
{
	struct shared payload = {};
	for (size_t off = 0; off < sizeof(*challenge);) {
		ssize_t r = getrandom((uint8_t *)challenge + off, sizeof(*challenge) - off, 0);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) return -1;
		off += (size_t)r;
	}
	if (!*challenge || allocate_shared(fd, PAYLOAD_SIZE, &payload))
		return -1;
	uint32_t *w = payload.address;
	w[0] = 3;
	w[1] = 1;
	memcpy((uint8_t *)payload.address + 8, challenge, sizeof(*challenge));
	int ret = invoke_payload(fd, session, &payload) ? -1 : 0;
	explicit_bzero(payload.address, payload.size);
	munmap(payload.address, payload.size);
	return ret;
}

/* Native 11/4 fpc_tee_identify: returns exact matched uint32_t template_id in w[2] (0 = nomatch) */
static int identify_finger_tid(int fd, uint32_t session, uint32_t *matched_tid)
{
	struct shared payload = {};
	*matched_tid = 0;
	if (allocate_shared(fd, PAYLOAD_SIZE, &payload))
		return -1;
	uint32_t *w = payload.address;
	w[0] = 11;
	w[1] = 4;
	int status = invoke_payload(fd, session, &payload);
	if (status == 0)
		*matched_tid = w[2];
	explicit_bzero(payload.address, payload.size);
	munmap(payload.address, payload.size);
	return status;
}

static int get_auth_result(int fd, uint32_t session, uint64_t challenge)
{
	struct shared payload = {};
	if (allocate_shared(fd, HAT_SIZE + 16u, &payload))
		return -1;
	uint32_t *w = payload.address;
	w[0] = 3;
	w[1] = 4;
	w[3] = HAT_SIZE;
	int ret = -1;
	if (!invoke_payload(fd, session, &payload)) {
		const uint8_t *hat = (uint8_t *)payload.address + 16;
		uint64_t ret_ch = 0;
		memcpy(&ret_ch, hat + 1, sizeof(ret_ch));
		if (hat[0] == 0 && ret_ch == challenge)
			ret = 0;
	}
	explicit_bzero(payload.address, payload.size);
	munmap(payload.address, payload.size);
	return ret;
}

static void drain_pending_irq(int power_fd)
{
	if (power_fd < 0)
		return;
	struct pollfd pfd = { .fd = power_fd, .events = POLLIN };
	(void)poll(&pfd, 1, 0);
}

/* ==================== File, Display-Dark & Native Mutter Wake Helpers ==================== */
static int read_sysfs_token(const char *path, char *buf, size_t size)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	ssize_t got = read(fd, buf, size - 1);
	close(fd);
	if (got <= 0)
		return -1;
	size_t len = (size_t)got;
	while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' ||
			   buf[len - 1] == ' ' || buf[len - 1] == '\t'))
		len--;
	buf[len] = '\0';
	return 0;
}

/* Exact proven display-dark detection from liuqin-power-keyd:
 * Checks ktz8866 bl_power != 0, actual_brightness == 0, and DRM DSI dpms/enabled. */
static bool is_display_off(void)
{
	char buf[64];
	DIR *dir = opendir("/sys/class/backlight");
	if (dir) {
		struct dirent *ent;
		while ((ent = readdir(dir)) != NULL) {
			char path[320];
			if (ent->d_name[0] == '.')
				continue;
			if (snprintf(path, sizeof(path), "/sys/class/backlight/%s/bl_power",
				     ent->d_name) < (int)sizeof(path)) {
				if (read_sysfs_token(path, buf, sizeof(buf)) == 0 &&
				    strcmp(buf, "0") != 0) {
					closedir(dir);
					return true;
				}
			}
			if (snprintf(path, sizeof(path), "/sys/class/backlight/%s/actual_brightness",
				     ent->d_name) < (int)sizeof(path)) {
				if (read_sysfs_token(path, buf, sizeof(buf)) == 0 &&
				    strcmp(buf, "0") == 0) {
					closedir(dir);
					return true;
				}
			}
		}
		closedir(dir);
	}

	dir = opendir("/sys/class/drm");
	if (dir) {
		struct dirent *ent;
		while ((ent = readdir(dir)) != NULL) {
			char path[320];
			if (!strstr(ent->d_name, "-DSI-"))
				continue;
			if (snprintf(path, sizeof(path), "/sys/class/drm/%s/dpms",
				     ent->d_name) < (int)sizeof(path)) {
				if (read_sysfs_token(path, buf, sizeof(buf)) == 0 &&
				    strcmp(buf, "On") != 0) {
					closedir(dir);
					return true;
				}
			}
			if (snprintf(path, sizeof(path), "/sys/class/drm/%s/enabled",
				     ent->d_name) < (int)sizeof(path)) {
				if (read_sysfs_token(path, buf, sizeof(buf)) == 0 &&
				    strcmp(buf, "enabled") != 0) {
					closedir(dir);
					return true;
				}
			}
		}
		closedir(dir);
	}
	return false;
}

static uint8_t *read_private_file(const char *path, size_t *out_len)
{
	struct stat st;
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return NULL;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != 0 ||
	    st.st_size <= 0 || (size_t)st.st_size > MAX_DB_BYTES) {
		close(fd);
		return NULL;
	}
	size_t len = (size_t)st.st_size;
	uint8_t *buf = malloc(len);
	if (!buf) {
		close(fd);
		return NULL;
	}
	for (size_t off = 0; off < len;) {
		ssize_t r = read(fd, buf + off, len - off);
		if (r < 0 && errno == EINTR) continue;
		if (r <= 0) {
			explicit_bzero(buf, len);
			free(buf);
			close(fd);
			return NULL;
		}
		off += (size_t)r;
	}
	close(fd);
	*out_len = len;
	return buf;
}

static int save_unified_db_atomic(struct daemon_state *ds, const uint8_t *buf, size_t len)
{
	char tmp[PATH_MAX];
	snprintf(tmp, sizeof(tmp), "%s/.unified-ta.db.%ld.tmp", UNIFIED_DB_DIR, (long)getpid());
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
		return -1;
	for (size_t off = 0; off < len;) {
		ssize_t w = write(fd, buf + off, len - off);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) {
			close(fd);
			unlink(tmp);
			return -1;
		}
		off += (size_t)w;
	}
	if (fsync(fd) || close(fd)) {
		unlink(tmp);
		return -1;
	}
	if (rename(tmp, UNIFIED_DB_PATH) < 0) {
		unlink(tmp);
		return -1;
	}
	int dfd = open(UNIFIED_DB_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dfd >= 0) {
		fsync(dfd);
		close(dfd);
	}
	struct stat st;
	if (stat(UNIFIED_DB_PATH, &st) == 0) {
		ds->loaded_db_mtime = st.st_mtim;
		ds->loaded_db_size = st.st_size;
	}
	return 0;
}

static void write_power_keyd_state(const char *state)
{
	struct stat st;
	char tmp[256];
	if (lstat(POWER_STATE_DIR, &st) < 0 || !S_ISDIR(st.st_mode))
		return;
	snprintf(tmp, sizeof(tmp), "%s/display-state.fpc.%ld", POWER_STATE_DIR, (long)getpid());
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0)
		return;
	size_t len = strlen(state);
	ssize_t w1 = write(fd, state, len);
	ssize_t w2 = write(fd, "\n", 1);
	if (close(fd) == 0 && w1 == (ssize_t)len && w2 == 1) {
		if (rename(tmp, POWER_STATE_FILE) < 0)
			unlink(tmp);
	} else {
		unlink(tmp);
	}
}

static int init_uinput_wakeup(void)
{
	int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "liuqin-fpc-daemon: uinput open failed: %s\n", strerror(errno));
		return -1;
	}
	if (ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0 ||
	    ioctl(fd, UI_SET_KEYBIT, KEY_WAKEUP) < 0) {
		close(fd);
		return -1;
	}
	struct uinput_setup setup = { 0 };
	snprintf(setup.name, sizeof(setup.name), "liuqin-fpc-wake");
	setup.id.bustype = BUS_VIRTUAL;
	setup.id.vendor = 0x1050;
	setup.id.product = 0x1264;
	setup.id.version = 1;
	if (ioctl(fd, UI_DEV_SETUP, &setup) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static void emit_key_wakeup(struct daemon_state *ds)
{
	if (ds->uinput_fd < 0)
		return;
	struct input_event ev[4];
	memset(ev, 0, sizeof(ev));
	ev[0].type = EV_KEY; ev[0].code = KEY_WAKEUP; ev[0].value = 1;
	ev[1].type = EV_SYN; ev[1].code = SYN_REPORT; ev[1].value = 0;
	ev[2].type = EV_KEY; ev[2].code = KEY_WAKEUP; ev[2].value = 0;
	ev[3].type = EV_SYN; ev[3].code = SYN_REPORT; ev[3].value = 0;
	ssize_t _w = write(ds->uinput_fd, ev, sizeof(ev));
	(void)_w;
}

/* Native user-session D-Bus display wake (exact liuqin-power-keyd proven path!) */
static void drop_user_bus(struct daemon_state *ds)
{
	if (ds->user_bus) {
		sd_bus_flush_close_unref(ds->user_bus);
		ds->user_bus = NULL;
	}
	ds->user_bus_uid = (uid_t)-1;
}

static int resolve_active_session(struct daemon_state *ds, struct session_info *out)
{
	if (!ds->bus)
		return -1;
	sd_bus_error err = SD_BUS_ERROR_NULL;
	sd_bus_message *reply = NULL;
	const char *sid = NULL, *spath = NULL;
	char spath_copy[256];
	int active = 0;
	char *sclass = NULL;
	uint32_t uid = 0;
	const char *upath = NULL;

	memset(out, 0, sizeof(*out));
	int r = sd_bus_get_property(ds->bus, "org.freedesktop.login1",
				    "/org/freedesktop/login1/seat/seat0",
				    "org.freedesktop.login1.Seat", "ActiveSession",
				    &err, &reply, "(so)");
	sd_bus_error_free(&err);
	if (r < 0)
		return -1;
	r = sd_bus_message_read(reply, "(so)", &sid, &spath);
	if (r < 0 || !sid || !sid[0] || !strcmp(sid, "n/a") || !spath || !spath[0]) {
		sd_bus_message_unref(reply);
		return -1;
	}
	snprintf(spath_copy, sizeof(spath_copy), "%s", spath);
	sd_bus_message_unref(reply);

	r = sd_bus_get_property_trivial(ds->bus, "org.freedesktop.login1", spath_copy,
					"org.freedesktop.login1.Session", "Active",
					&err, 'b', &active);
	sd_bus_error_free(&err);
	if (r < 0 || !active)
		return -1;

	r = sd_bus_get_property_string(ds->bus, "org.freedesktop.login1", spath_copy,
				       "org.freedesktop.login1.Session", "Class",
				       &err, &sclass);
	sd_bus_error_free(&err);
	if (r < 0 || !sclass || strcmp(sclass, "user") != 0) {
		free(sclass);
		return -1;
	}
	free(sclass);

	r = sd_bus_get_property(ds->bus, "org.freedesktop.login1", spath_copy,
				"org.freedesktop.login1.Session", "User",
				&err, &reply, "(uo)");
	sd_bus_error_free(&err);
	if (r < 0)
		return -1;
	r = sd_bus_message_read(reply, "(uo)", &uid, &upath);
	sd_bus_message_unref(reply);
	if (r < 0 || uid < 1000)
		return -1;

	struct passwd *pw = getpwuid((uid_t)uid);
	if (!pw)
		return -1;
	out->uid = (uid_t)uid;
	out->gid = pw->pw_gid;
	snprintf(out->name, sizeof(out->name), "%s", pw->pw_name);
	snprintf(out->bus_path, sizeof(out->bus_path), "/run/user/%u/bus", uid);
	return 0;
}

static int ensure_user_bus(struct daemon_state *ds, const struct session_info *sess)
{
	if (ds->user_bus && ds->user_bus_uid == sess->uid && sd_bus_is_open(ds->user_bus) > 0)
		return 0;
	drop_user_bus(ds);

	char addr[192];
	snprintf(addr, sizeof(addr), "unix:path=%s", sess->bus_path);
	sd_bus *bus = NULL;
	sd_bus_error err = SD_BUS_ERROR_NULL;
	struct stat st;
	int r = -1;

	if (setresgid(0, sess->gid, 0) < 0 || setresuid(0, sess->uid, 0) < 0) {
		if (setresuid(0, 0, 0) < 0 || setresgid(0, 0, 0) < 0) _exit(1);
		return -EPERM;
	}
	if (stat(sess->bus_path, &st) < 0 || !S_ISSOCK(st.st_mode)) {
		r = -ENOENT;
		goto restore;
	}
	if ((r = sd_bus_new(&bus)) < 0 ||
	    (r = sd_bus_set_address(bus, addr)) < 0 ||
	    (r = sd_bus_set_bus_client(bus, true)) < 0)
		goto restore;
	(void)sd_bus_set_method_call_timeout(bus, DBUS_TIMEOUT_USEC);
	if ((r = sd_bus_start(bus)) < 0)
		goto restore;
	r = sd_bus_call_method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
			       "org.freedesktop.DBus.Peer", "Ping", &err, NULL, "");
	sd_bus_error_free(&err);
restore:
	if (setresuid(0, 0, 0) < 0 || setresgid(0, 0, 0) < 0)
		_exit(1);
	if (r < 0) {
		if (bus) sd_bus_flush_close_unref(bus);
		return r;
	}
	ds->user_bus = bus;
	ds->user_bus_uid = sess->uid;
	return 0;
}

static void wake_display_native(struct daemon_state *ds)
{
	struct session_info sess;
	bool woke_dbus = false;

	if (resolve_active_session(ds, &sess) == 0) {
		for (int attempt = 0; attempt < 2; attempt++) {
			if (ensure_user_bus(ds, &sess) < 0)
				break;
			while (sd_bus_process(ds->user_bus, NULL) > 0) {}
			if (sd_bus_is_open(ds->user_bus) <= 0) {
				drop_user_bus(ds);
				continue;
			}
			sd_bus_message *m_psm = NULL;
			int r = sd_bus_message_new_method_call(ds->user_bus, &m_psm,
							       "org.gnome.Mutter.DisplayConfig",
							       "/org/gnome/Mutter/DisplayConfig",
							       "org.freedesktop.DBus.Properties",
							       "Set");
			if (r >= 0) {
				r = sd_bus_message_append(m_psm, "ssv",
							  "org.gnome.Mutter.DisplayConfig",
							  "PowerSaveMode", "i", (int32_t)0);
			}
			if (r >= 0) {
				(void)sd_bus_message_set_expect_reply(m_psm, 0);
				r = sd_bus_send(ds->user_bus, m_psm, NULL);
			}
			sd_bus_message_unref(m_psm);
			if (r >= 0) {
				sd_bus_message *m_act = NULL;
				if (sd_bus_message_new_method_call(ds->user_bus, &m_act,
								   "org.gnome.ScreenSaver",
								   "/org/gnome/ScreenSaver",
								   "org.gnome.ScreenSaver",
								   "SimulateUserActivity") >= 0) {
					(void)sd_bus_message_set_expect_reply(m_act, 0);
					(void)sd_bus_send(ds->user_bus, m_act, NULL);
				}
				sd_bus_message_unref(m_act);
				(void)sd_bus_flush(ds->user_bus);
				woke_dbus = true;
				write_power_keyd_state("on-locked");
				break;
			}
			drop_user_bus(ds);
		}
	}
	/* Also emit KEY_WAKEUP for GDM greeter / belt-and-suspenders Mutter wakeup */
	emit_key_wakeup(ds);
	fprintf(stderr, "liuqin-fpc-daemon: wake_display_native (dbus_power_save_0=%d + KEY_WAKEUP)\n",
		woke_dbus ? 1 : 0);
}

/* ==================== Enrolled v2 TID Scanner & TA Garbage Collector ==================== */
static size_t collect_live_v2_tids(uint32_t out_tids[MAX_TEMPLATES])
{
	size_t n = 0;
	DIR *ud = opendir(FPRINT_BASE_DIR);
	if (!ud)
		return 0;
	struct dirent *ue;
	while ((ue = readdir(ud)) != NULL && n < MAX_TEMPLATES) {
		if (ue->d_name[0] == '.')
			continue;
		char dirpath[PATH_MAX];
		snprintf(dirpath, sizeof(dirpath), "%s/%s/fpc1264_oem/liuqin-fpc1264-oem",
			 FPRINT_BASE_DIR, ue->d_name);
		DIR *pd = opendir(dirpath);
		if (!pd)
			continue;
		struct dirent *pe;
		while ((pe = readdir(pd)) != NULL && n < MAX_TEMPLATES) {
			if (strlen(pe->d_name) != 1 || !isxdigit((unsigned char)pe->d_name[0]))
				continue;
			char fpath[PATH_MAX + 8];
			if (snprintf(fpath, sizeof(fpath), "%s/%c", dirpath, pe->d_name[0]) >= (int)sizeof(fpath))
				continue;
			size_t flen = 0;
			uint8_t *fbytes = read_private_file(fpath, &flen);
			if (!fbytes)
				continue;
			g_autoptr(GError) gerr = NULL;
			g_autoptr(FpPrint) pr = fp_print_deserialize(fbytes, flen, &gerr);
			explicit_bzero(fbytes, flen);
			free(fbytes);
			if (!pr)
				continue;
			g_autoptr(GVariant) fpi_data = NULL;
			g_object_get(pr, "fpi-data", &fpi_data, NULL);
			if (!fpi_data || !g_variant_is_of_type(fpi_data, G_VARIANT_TYPE("(uay)")))
				continue;
			guint32 ver = 0;
			g_autoptr(GVariant) arr = NULL;
			g_variant_get(fpi_data, "(u@ay)", &ver, &arr);
			gsize dlen = 0;
			const guint8 *dptr = g_variant_get_fixed_array(arr, &dlen, 1);
			if (ver == 2 && dptr && dlen == 4) {
				uint32_t tid = 0;
				memcpy(&tid, dptr, 4);
				if (tid != 0)
					out_tids[n++] = tid;
			}
		}
		closedir(pd);
	}
	closedir(ud);
	return n;
}

static bool tid_in_list(uint32_t tid, const uint32_t *list, size_t n)
{
	for (size_t i = 0; i < n; i++)
		if (list[i] == tid)
			return true;
	return false;
}

/* ==================== Resident TEE Lifecycle ==================== */
static void stop_supplicant(struct daemon_state *ds)
{
	if (ds->supplicant_pid <= 0)
		return;
	kill(ds->supplicant_pid, SIGTERM);
	for (int i = 0; i < 40; i++) {
		int status = 0;
		pid_t r = waitpid(ds->supplicant_pid, &status, WNOHANG);
		if (r == ds->supplicant_pid || (r < 0 && errno == ECHILD)) {
			ds->supplicant_pid = -1;
			return;
		}
		usleep(25000);
	}
	kill(ds->supplicant_pid, SIGKILL);
	waitpid(ds->supplicant_pid, NULL, 0);
	ds->supplicant_pid = -1;
}

static int start_supplicant(struct daemon_state *ds)
{
	if (ds->supplicant_pid > 0) {
		if (waitpid(ds->supplicant_pid, NULL, WNOHANG) == 0)
			return 0;
		ds->supplicant_pid = -1;
	}
	mkdir("/run/liuqin-fpc-oem-runtime", 0700);
	chmod("/run/liuqin-fpc-oem-runtime", 0700);
	mkdir(TA_STATE_DIR, 0700);
	chmod(TA_STATE_DIR, 0700);

	int pipefd[2];
	if (pipe2(pipefd, O_CLOEXEC) < 0)
		return -1;
	pid_t pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		return -1;
	}
	if (pid == 0) {
		dup2(pipefd[1], STDOUT_FILENO);
		dup2(pipefd[1], STDERR_FILENO);
		close(pipefd[0]);
		close(pipefd[1]);
		execl(RPMB_SUPPLICANT_BIN, "liuqin-rpmb-supplicant",
		      "--serve-authenticated", "--state-dir", TA_STATE_DIR, (char *)NULL);
		_exit(127);
	}
	close(pipefd[1]);
	ds->supplicant_pid = pid;

	char buf[4096];
	size_t used = 0;
	double deadline = now_ms() + 4000.0;
	bool ready = false;
	while (now_ms() < deadline) {
		struct pollfd pfd = { .fd = pipefd[0], .events = POLLIN };
		int rem = (int)(deadline - now_ms());
		if (rem < 10) rem = 10;
		int pr = poll(&pfd, 1, rem);
		if (pr > 0 && (pfd.revents & POLLIN)) {
			ssize_t r = read(pipefd[0], buf + used, sizeof(buf) - 1 - used);
			if (r <= 0) break;
			used += (size_t)r;
			buf[used] = '\0';
			if (strstr(buf, "event=liuqin_rpmb_listeners_ready")) {
				ready = true;
				break;
			}
			if (used >= sizeof(buf) - 64) {
				memmove(buf, buf + used - 512, 512);
				used = 512;
			}
		} else if (pr > 0 && (pfd.revents & (POLLHUP | POLLERR))) {
			break;
		}
	}
	close(pipefd[0]);
	if (!ready) {
		fprintf(stderr, "liuqin-fpc-daemon: rpmb supplicant failed to become ready\n");
		stop_supplicant(ds);
		return -1;
	}
	fprintf(stderr, "liuqin-fpc-daemon: rpmb supplicant ready (pid=%d)\n", (int)pid);
	return 0;
}

static void teardown_resident(struct daemon_state *ds)
{
	if (ds->resident && ds->client_fd >= 0)
		(void)query_output(ds->client_fd, ds->client_session, SENSOR_SLEEP, NULL);
	if (ds->client_fd >= 0) { close(ds->client_fd); ds->client_fd = -1; }
	if (ds->loader_fd >= 0) { close(ds->loader_fd); ds->loader_fd = -1; }
	if (ds->power_fd >= 0)  { close(ds->power_fd);  ds->power_fd = -1; }
	ds->resident = false;
	ds->sensor_armed_idle = false;
	ds->unified_loaded = false;
	stop_supplicant(ds);
}

static int ensure_unified_db_loaded(struct daemon_state *ds);

static void gc_unified_db(struct daemon_state *ds)
{
	if (!ds->resident || !ds->unified_loaded)
		return;
	uint32_t ta_ids[MAX_TEMPLATES] = { 0 };
	uint32_t ta_cnt = 0;
	if (ta_get_finger_ids(ds->client_fd, ds->client_session, ds->max_templates, ta_ids, &ta_cnt) < 0)
		return;
	if (ta_cnt == 0)
		return;

	uint32_t live_ids[MAX_TEMPLATES] = { 0 };
	size_t live_cnt = collect_live_v2_tids(live_ids);

	/* Safety: if there are zero v2 prints on disk AND legacy v1 prints exist, do NOT prune! */
	if (live_cnt == 0) {
		/* Check if any print files at all exist under /var/lib/fprint */
		DIR *ud = opendir(FPRINT_BASE_DIR);
		bool any_file = false;
		if (ud) {
			struct dirent *ue;
			while ((ue = readdir(ud)) != NULL && !any_file) {
				if (ue->d_name[0] == '.') continue;
				char dp[PATH_MAX];
				snprintf(dp, sizeof(dp), "%s/%s/fpc1264_oem/liuqin-fpc1264-oem",
					 FPRINT_BASE_DIR, ue->d_name);
				DIR *pd = opendir(dp);
				if (!pd) continue;
				struct dirent *pe;
				while ((pe = readdir(pd)) != NULL) {
					if (strlen(pe->d_name) == 1 && isxdigit((unsigned char)pe->d_name[0])) {
						any_file = true;
						break;
					}
				}
				closedir(pd);
			}
			closedir(ud);
		}
		if (any_file)
			return; /* Legacy prints exist; skip GC until migrated */
	}

	uint32_t deleted = 0;
	for (uint32_t i = 0; i < ta_cnt; i++) {
		if (!tid_in_list(ta_ids[i], live_ids, live_cnt)) {
			int st = ta_delete_template(ds->client_fd, ds->client_session, ta_ids[i]);
			fprintf(stderr, "liuqin-fpc-daemon: GC deleted orphan template #%u (status=%d)\n",
				i, st);
			if (st == 0)
				deleted++;
		}
	}
	if (deleted > 0) {
		uint32_t rem_ids[MAX_TEMPLATES] = { 0 };
		uint32_t rem_cnt = 0;
		if (ta_get_finger_ids(ds->client_fd, ds->client_session, ds->max_templates, rem_ids, &rem_cnt) == 0 &&
		    rem_cnt == 0) {
			unlink(UNIFIED_DB_PATH);
			ds->unified_loaded = false;
			fprintf(stderr, "liuqin-fpc-daemon: GC removed empty unified-ta.db\n");
		} else {
			uint8_t *exp = NULL;
			size_t exp_len = 0;
			if (export_database_mem(ds->client_fd, ds->client_session, &exp, &exp_len) == 0) {
				save_unified_db_atomic(ds, exp, exp_len);
				explicit_bzero(exp, exp_len);
				free(exp);
				fprintf(stderr, "liuqin-fpc-daemon: GC persisted unified-ta.db (%u templates left)\n",
					rem_cnt);
			}
		}
	}
}

static int ensure_unified_db_loaded(struct daemon_state *ds)
{
	struct stat st;
	if (stat(UNIFIED_DB_PATH, &st) < 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
		ds->unified_loaded = false;
		return -1;
	}
	if (ds->unified_loaded &&
	    st.st_size == ds->loaded_db_size &&
	    st.st_mtim.tv_sec == ds->loaded_db_mtime.tv_sec &&
	    st.st_mtim.tv_nsec == ds->loaded_db_mtime.tv_nsec)
		return 0;

	size_t len = 0;
	uint8_t *buf = read_private_file(UNIFIED_DB_PATH, &len);
	if (!buf) {
		ds->unified_loaded = false;
		return -1;
	}
	double t0 = now_ms();
	int rc = (load_database_mem(ds->client_fd, ds->client_session, buf, len) ||
		  query_output(ds->client_fd, ds->client_session, BIO_SET_ACTIVE_GROUP, NULL) ||
		  query_output(ds->client_fd, ds->client_session, BIO_LOAD_INSTANCE_DATA, NULL)) ? -1 : 0;
	explicit_bzero(buf, len);
	free(buf);
	if (rc < 0) {
		ds->unified_loaded = false;
		fprintf(stderr, "liuqin-fpc-daemon: failed to load unified-ta.db\n");
		return -1;
	}
	ds->unified_loaded = true;
	ds->loaded_db_size = st.st_size;
	ds->loaded_db_mtime = st.st_mtim;

	uint32_t ids[MAX_TEMPLATES] = { 0 };
	uint32_t cnt = 0;
	if (ta_get_finger_ids(ds->client_fd, ds->client_session, ds->max_templates, ids, &cnt) == 0) {
		fprintf(stderr, "liuqin-fpc-daemon: loaded unified-ta.db (%zu bytes, %u/%u templates) in %.1f ms\n",
			len, cnt, ds->max_templates, now_ms() - t0);
	}
	return 0;
}

static int ensure_resident(struct daemon_state *ds)
{
	if (ds->resident) {
		if (ds->supplicant_pid > 0 && waitpid(ds->supplicant_pid, NULL, WNOHANG) == 0) {
			(void)ensure_unified_db_loaded(ds);
			return 0;
		}
		fprintf(stderr, "liuqin-fpc-daemon: supplicant exited, re-initializing TEE\n");
		teardown_resident(ds);
	}
	double t0 = now_ms();
	if (start_supplicant(ds) < 0)
		return -1;
	ds->power_fd = open("/dev/fpc1020", O_RDWR | O_CLOEXEC);
	if (ds->power_fd < 0) {
		fprintf(stderr, "liuqin-fpc-daemon: open /dev/fpc1020 failed: %s\n", strerror(errno));
		goto fail;
	}
	ds->loader_fd = open_qsee_device(1);
	if (ds->loader_fd < 0 || open_named_session(ds->loader_fd, APP_NAME, &ds->loader_session)) {
		fprintf(stderr, "liuqin-fpc-daemon: load fpcliu TA failed: %s\n", strerror(errno));
		goto fail;
	}
	ds->client_fd = open_qsee_device(0);
	if (ds->client_fd < 0 || open_named_session(ds->client_fd, APP_NAME, &ds->client_session)) {
		fprintf(stderr, "liuqin-fpc-daemon: attach fpcliu TA failed: %s\n", strerror(errno));
		goto fail;
	}
	ds->max_templates = query_max_templates(ds->client_fd, ds->client_session);
	if (query_output(ds->client_fd, ds->client_session, SENSOR_INIT, NULL) ||
	    query_output(ds->client_fd, ds->client_session, BIO_INIT, NULL) ||
	    init_hw_auth(ds->client_fd, ds->client_session) ||
	    query_output(ds->client_fd, ds->client_session, BIO_SET_GID, NULL)) {
		fprintf(stderr, "liuqin-fpc-daemon: fpcliu TA init sequence failed\n");
		goto fail;
	}
	ds->resident = true;
	ds->unified_loaded = false;
	ds->sensor_armed_idle = false;
	fprintf(stderr, "liuqin-fpc-daemon: fpcliu TA resident (max_templates=%u) ready in %.1f ms\n",
		ds->max_templates, now_ms() - t0);
	(void)ensure_unified_db_loaded(ds);
	return 0;
fail:
	teardown_resident(ds);
	return -1;
}

/* ==================== Core Single-Shot Multi-Template Identify ==================== */
/* Returns: 1 = matched (*matched_tid_out set), 0 = nomatch, 2 = retry, -1 = error */
static int capture_and_identify_unified(struct daemon_state *ds,
					const uint32_t *allowed_tids, size_t allowed_cnt,
					uint32_t *matched_tid_out, size_t *matched_idx_out,
					double *elapsed_ms)
{
	double t0 = now_ms();
	*matched_tid_out = 0;

	if (ensure_unified_db_loaded(ds) < 0)
		return -1;

	uint64_t challenge = 0;
	if (set_auth_challenge(ds->client_fd, ds->client_session, &challenge))
		return -1;

	int cap = query_output(ds->client_fd, ds->client_session, CAPTURE_ENROL, NULL);
	if (cap == 1 || cap == 3 || cap == 4) {
		*elapsed_ms = now_ms() - t0;
		return 2; /* RETRY */
	}
	if (cap != 0) {
		fprintf(stderr, "liuqin-fpc-daemon: capture failed status=%d\n", cap);
		return -1;
	}

	uint32_t matched_tid = 0;
	int ist = identify_finger_tid(ds->client_fd, ds->client_session, &matched_tid);
	fprintf(stderr, "liuqin-fpc-daemon: unified identify status=%d matched=%d (%.1f ms)\n",
		ist, matched_tid != 0 ? 1 : 0, now_ms() - t0);
	if (ist == 4 || ist == 12) {
		/* Per OEM HAL: status 4/12 can require DB export */
		uint8_t *exp = NULL;
		size_t exp_len = 0;
		if (export_database_mem(ds->client_fd, ds->client_session, &exp, &exp_len) == 0) {
			save_unified_db_atomic(ds, exp, exp_len);
			explicit_bzero(exp, exp_len);
			free(exp);
		}
		*elapsed_ms = now_ms() - t0;
		return 2; /* RETRY */
	}
	if (ist != 0)
		return -1;

	/* Verify TrustZone HAT when TA matched a template */
	bool auth_ok = false;
	if (matched_tid != 0)
		auth_ok = (get_auth_result(ds->client_fd, ds->client_session, challenge) == 0);

	/* Per OEM HAL spec: BIO_UPDATE_TEMPLATE runs on status==0 (both hit and miss) */
	uint32_t changed = 0;
	if (query_output(ds->client_fd, ds->client_session, BIO_UPDATE_TEMPLATE, &changed) == 0 && changed) {
		uint8_t *exp = NULL;
		size_t exp_len = 0;
		if (export_database_mem(ds->client_fd, ds->client_session, &exp, &exp_len) == 0) {
			save_unified_db_atomic(ds, exp, exp_len);
			explicit_bzero(exp, exp_len);
			free(exp);
		}
	}

	*elapsed_ms = now_ms() - t0;
	if (matched_tid == 0)
		return 0; /* NOMATCH */
	if (!auth_ok) {
		fprintf(stderr, "liuqin-fpc-daemon: HAT auth verification failed\n");
		return -1;
	}

	/* Verify matched_tid belongs to caller's allowed candidate set */
	for (size_t i = 0; i < allowed_cnt; i++) {
		if (allowed_tids[i] == matched_tid) {
			*matched_tid_out = matched_tid;
			if (matched_idx_out)
				*matched_idx_out = i;
			return 1;
		}
	}
	/* Matched another enrolled finger that wasn't in caller's verify filter -> clean NOMATCH */
	return 0;
}

/* ==================== logind PrepareForSleep Inhibitor ==================== */
static void acquire_sleep_inhibitor(struct daemon_state *ds)
{
	if (!ds->bus || ds->inhibit_fd >= 0)
		return;
	sd_bus_message *reply = NULL;
	sd_bus_error err = SD_BUS_ERROR_NULL;
	int r = sd_bus_call_method(ds->bus,
				   "org.freedesktop.login1",
				   "/org/freedesktop/login1",
				   "org.freedesktop.login1.Manager",
				   "Inhibit",
				   &err, &reply, "ssss",
				   "sleep", "liuqin-fpc-daemon",
				   "Park FPC1264 cleanly before suspend", "delay");
	if (r >= 0) {
		int fd = -1;
		if (sd_bus_message_read(reply, "h", &fd) >= 0 && fd >= 0)
			ds->inhibit_fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
	} else {
		fprintf(stderr, "liuqin-fpc-daemon: Inhibit failed: %s\n",
			err.message ? err.message : strerror(-r));
	}
	sd_bus_error_free(&err);
	sd_bus_message_unref(reply);
}

static void release_sleep_inhibitor(struct daemon_state *ds)
{
	if (ds->inhibit_fd >= 0) {
		close(ds->inhibit_fd);
		ds->inhibit_fd = -1;
	}
}

static void arm_sensor_idle_wake(struct daemon_state *ds, bool ignore_finger_check)
{
	if (ds->paused_for_enrol || ds->sensor_armed_idle)
		return;
	if (ensure_resident(ds) < 0 || !ds->unified_loaded)
		return;
	if (!ignore_finger_check) {
		/* Avoid immediate re-unlock if user's finger is still lifting off power button */
		int lost = query_output(ds->client_fd, ds->client_session, SENSOR_CHECK_FINGER_LOST, NULL);
		if (lost == 0)
			return;
	}
	drain_pending_irq(ds->power_fd);
	if (query_output(ds->client_fd, ds->client_session, SENSOR_WAIT_FINGER_DOWN, NULL) == 0) {
		drain_pending_irq(ds->power_fd);
		ds->sensor_armed_idle = true;
		fprintf(stderr, "liuqin-fpc-daemon: sensor armed for screen-off wake-on-touch\n");
	}
}

static void disarm_sensor_idle(struct daemon_state *ds)
{
	if (!ds->sensor_armed_idle)
		return;
	if (ds->resident && ds->client_fd >= 0)
		(void)query_output(ds->client_fd, ds->client_session, SENSOR_SLEEP, NULL);
	ds->sensor_armed_idle = false;
}

static int on_prepare_for_sleep(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
	(void)ret_error;
	struct daemon_state *ds = userdata;
	int start = 0;
	if (sd_bus_message_read(m, "b", &start) < 0)
		return 0;
	if (start) {
		fprintf(stderr, "liuqin-fpc-daemon: PrepareForSleep(true) -> arming wake-on-touch & releasing inhibitor\n");
		ds->sleeping = true;
		ds->wake_cache_valid = false;
		if (!ds->paused_for_enrol)
			arm_sensor_idle_wake(ds, true);
		release_sleep_inhibitor(ds);
	} else {
		fprintf(stderr, "liuqin-fpc-daemon: PrepareForSleep(false) -> resumed\n");
		ds->sleeping = false;
		acquire_sleep_inhibitor(ds);
		if (!ds->paused_for_enrol && !ds->resident)
			(void)ensure_resident(ds);
	}
	return 0;
}

/* ==================== Screen-Off Touch Handler ==================== */
static void handle_idle_touch_irq(struct daemon_state *ds)
{
	ds->sensor_armed_idle = false;
	if (ds->paused_for_enrol || !ds->resident)
		return;
	if (!is_display_off()) {
		(void)query_output(ds->client_fd, ds->client_session, SENSOR_SLEEP, NULL);
		return;
	}
	uint32_t live_tids[MAX_TEMPLATES] = { 0 };
	size_t live_cnt = collect_live_v2_tids(live_tids);
	if (live_cnt == 0) {
		(void)query_output(ds->client_fd, ds->client_session, SENSOR_SLEEP, NULL);
		return;
	}
	uint32_t matched_tid = 0;
	size_t match_idx = 0;
	double elapsed = 0;
	int res = capture_and_identify_unified(ds, live_tids, live_cnt,
					       &matched_tid, &match_idx, &elapsed);
	(void)query_output(ds->client_fd, ds->client_session, SENSOR_SLEEP, NULL);

	if (res == 1) {
		ds->wake_cache_tid = matched_tid;
		ds->wake_cache_ts_ms = now_ms();
		ds->wake_cache_valid = true;
		fprintf(stderr, "liuqin-fpc-daemon: screen-off touch MATCHED finger#%zu in %.1f ms -> waking screen!\n",
			match_idx, elapsed);
		wake_display_native(ds);
		/* Give DSI panel + GNOME Lock Screen + fprintd 2.7s to light up & consume wake_cache */
		ds->dark_since_ms = now_ms() + 2000.0;
	} else {
		fprintf(stderr, "liuqin-fpc-daemon: screen-off touch did not match (res=%d, %.1f ms)\n",
			res, elapsed);
		/* Non-blocking 350 ms cooldown so sfd/PrepareForSleep stay 0 ms responsive */
		ds->dark_since_ms = now_ms() - DARK_ARM_DELAY_MS + 350.0;
	}
}

/* ==================== Socket Client Protocol ==================== */
static void send_line(int fd, const char *line)
{
	size_t len = strlen(line);
	for (size_t off = 0; off < len;) {
		ssize_t w = send(fd, line + off, len - off, MSG_NOSIGNAL);
		if (w < 0 && errno == EINTR) continue;
		if (w <= 0) break;
		off += (size_t)w;
	}
}

static ssize_t read_line(int fd, char *buf, size_t max_len, int timeout_ms)
{
	size_t used = 0;
	double deadline = now_ms() + timeout_ms;
	while (used + 1 < max_len) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int rem = (int)(deadline - now_ms());
		if (rem <= 0)
			return -1;
		int pr = poll(&pfd, 1, rem);
		if (pr < 0 && errno == EINTR) continue;
		if (pr <= 0) return -1;
		char ch;
		ssize_t r = recv(fd, &ch, 1, 0);
		if (r <= 0)
			return (used > 0) ? (ssize_t)used : -1;
		if (ch == '\n')
			break;
		if (ch != '\r')
			buf[used++] = ch;
	}
	buf[used] = '\0';
	return (ssize_t)used;
}

static void handle_identify_tids_cmd(struct daemon_state *ds, int cfd, int sig_fd, char *args)
{
	char *saveptr = NULL;
	char *tok = strtok_r(args, " \t", &saveptr);
	if (!tok) { send_line(cfd, "ERROR bad_args\n"); return; }
	long count = strtol(tok, NULL, 10);
	if (count < 1 || count > MAX_TEMPLATES) {
		send_line(cfd, "ERROR bad_count\n");
		return;
	}
	uint32_t tids[MAX_TEMPLATES];
	for (long i = 0; i < count; i++) {
		tok = strtok_r(NULL, " \t", &saveptr);
		if (!tok) { send_line(cfd, "ERROR missing_tid\n"); return; }
		unsigned long v = strtoul(tok, NULL, 10);
		if (v == 0 || v > UINT32_MAX) { send_line(cfd, "ERROR bad_tid\n"); return; }
		tids[i] = (uint32_t)v;
	}

	/* 1. Fast path: consume fresh one-shot screen-off wake match (0 ms!) */
	if (ds->wake_cache_valid && (now_ms() - ds->wake_cache_ts_ms) <= WAKE_CACHE_TTL_MS) {
		for (long i = 0; i < count; i++) {
			if (ds->wake_cache_tid == tids[i]) {
				ds->wake_cache_valid = false;
				char resp[128];
				snprintf(resp, sizeof(resp), "MATCH %ld updated=0 ms=0\n", i);
				send_line(cfd, resp);
				fprintf(stderr, "liuqin-fpc-daemon: consumed screen-off wake match idx=%ld\n", i);
				return;
			}
		}
		ds->wake_cache_valid = false;
	}

	disarm_sensor_idle(ds);
	if (ds->paused_for_enrol || ensure_resident(ds) < 0 || !ds->unified_loaded) {
		send_line(cfd, "ERROR ta_unavailable\n");
		return;
	}

	int bus_fd = ds->bus ? sd_bus_get_fd(ds->bus) : -1;
	if (ds->bus) {
		while (sd_bus_process(ds->bus, NULL) > 0) {}
		if (ds->sleeping) {
			send_line(cfd, "CANCELLED\n");
			return;
		}
	}

	/* If previous attempt just missed, wait briefly for finger lift while staying <1 ms cancellable */
	if (ds->last_nomatch_ms > 0 && (now_ms() - ds->last_nomatch_ms) < 800.0) {
		for (int w = 0; w < 8; w++) {
			if (query_output(ds->client_fd, ds->client_session, SENSOR_CHECK_FINGER_LOST, NULL) != 0)
				break;
			struct pollfd wp[3] = {
				{ .fd = cfd,    .events = POLLIN | POLLHUP },
				{ .fd = bus_fd, .events = (bus_fd >= 0) ? POLLIN : 0 },
				{ .fd = sig_fd, .events = POLLIN },
			};
			int wpr = poll(wp, 3, 50);
			if (wpr > 0) {
				if ((wp[2].revents & POLLIN) || (wp[0].revents & (POLLIN | POLLHUP | POLLERR))) {
					char cbuf[64] = { 0 };
					(void)recv(cfd, cbuf, sizeof(cbuf) - 1, MSG_DONTWAIT);
					(void)query_output(ds->client_fd, ds->client_session, SENSOR_SLEEP, NULL);
					send_line(cfd, "CANCELLED\n");
					return;
				}
				if (bus_fd >= 0 && (wp[1].revents & POLLIN)) {
					while (sd_bus_process(ds->bus, NULL) > 0) {}
					if (ds->sleeping) {
						send_line(cfd, "CANCELLED\n");
						return;
					}
				}
			}
		}
		ds->last_nomatch_ms = 0;
	}

	drain_pending_irq(ds->power_fd);
	if (query_output(ds->client_fd, ds->client_session, SENSOR_WAIT_FINGER_DOWN, NULL)) {
		send_line(cfd, "ERROR arm_irq\n");
		return;
	}
	drain_pending_irq(ds->power_fd);
	send_line(cfd, "READY\n");

	/* Wait indefinitely for touch, CANCEL/disconnect, PrepareForSleep, or shutdown (never self-timeout!) */
	bool got_touch = false;
	while (!got_touch) {
		if (ds->bus) {
			while (sd_bus_process(ds->bus, NULL) > 0) {}
			if (ds->sleeping) {
				send_line(cfd, "CANCELLED\n");
				return;
			}
		}
		struct pollfd pfds[4] = {
			{ .fd = ds->power_fd, .events = POLLIN },
			{ .fd = cfd,          .events = POLLIN | POLLHUP },
			{ .fd = bus_fd,       .events = (bus_fd >= 0) ? POLLIN : 0 },
			{ .fd = sig_fd,       .events = POLLIN },
		};
		int pr = poll(pfds, 4, -1);
		if (pr < 0 && errno == EINTR) continue;
		if (pr < 0 || (pfds[3].revents & POLLIN)) {
			(void)query_output(ds->client_fd, ds->client_session, SENSOR_SLEEP, NULL);
			send_line(cfd, "CANCELLED\n");
			return;
		}
		if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
			char cbuf[64] = { 0 };
			(void)recv(cfd, cbuf, sizeof(cbuf) - 1, MSG_DONTWAIT);
			(void)query_output(ds->client_fd, ds->client_session, SENSOR_SLEEP, NULL);
			send_line(cfd, "CANCELLED\n");
			return;
		}
		if (bus_fd >= 0 && (pfds[2].revents & POLLIN)) {
			while (sd_bus_process(ds->bus, NULL) > 0) {}
			if (ds->sleeping) {
				send_line(cfd, "CANCELLED\n");
				return;
			}
		}
		if (pfds[0].revents & POLLIN)
			got_touch = true;
	}

	uint32_t matched_tid = 0;
	size_t match_idx = 0;
	double elapsed = 0;
	int res = capture_and_identify_unified(ds, tids, (size_t)count,
					       &matched_tid, &match_idx, &elapsed);
	(void)query_output(ds->client_fd, ds->client_session, SENSOR_SLEEP, NULL);

	char resp[128];
	if (res == 1) {
		ds->last_nomatch_ms = 0;
		snprintf(resp, sizeof(resp), "MATCH %zu updated=0 ms=%.0f\n", match_idx, elapsed);
		send_line(cfd, resp);
		/* If screen happened to be dark while fprintd was waiting, wake it too! */
		if (is_display_off())
			wake_display_native(ds);
	} else if (res == 2) {
		ds->last_nomatch_ms = now_ms();
		snprintf(resp, sizeof(resp), "RETRY ms=%.0f\n", elapsed);
		send_line(cfd, resp);
	} else if (res == 0) {
		ds->last_nomatch_ms = now_ms();
		snprintf(resp, sizeof(resp), "NOMATCH ms=%.0f\n", elapsed);
		send_line(cfd, resp);
	} else {
		send_line(cfd, "ERROR identify_failed\n");
		teardown_resident(ds);
	}
}

static void handle_client(struct daemon_state *ds, int cfd, int sig_fd)
{
	struct ucred cred;
	socklen_t clen = sizeof(cred);
	if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) < 0 || cred.uid != 0) {
		send_line(cfd, "ERROR unauthorized\n");
		return;
	}
	char line[8192];
	if (read_line(cfd, line, sizeof(line), 5000) < 0)
		return;
	if (strcmp(line, "PING") == 0) {
		uint32_t ids[MAX_TEMPLATES] = { 0 };
		uint32_t cnt = 0;
		if (ds->resident && ds->unified_loaded)
			(void)ta_get_finger_ids(ds->client_fd, ds->client_session,
						ds->max_templates, ids, &cnt);
		char resp[192];
		snprintf(resp, sizeof(resp),
			 "OK PONG resident=%d paused=%d unified=%d templates=%u/%u dark=%d armed=%d wake_cache=%d\n",
			 ds->resident ? 1 : 0, ds->paused_for_enrol ? 1 : 0,
			 ds->unified_loaded ? 1 : 0, cnt, ds->max_templates,
			 is_display_off() ? 1 : 0, ds->sensor_armed_idle ? 1 : 0,
			 ds->wake_cache_valid ? 1 : 0);
		send_line(cfd, resp);
	} else if (strcmp(line, "LIST_TIDS") == 0) {
		if (!ds->resident || ensure_unified_db_loaded(ds) < 0) {
			send_line(cfd, "OK TIDS 0\n");
			return;
		}
		uint32_t ids[MAX_TEMPLATES] = { 0 };
		uint32_t cnt = 0;
		if (ta_get_finger_ids(ds->client_fd, ds->client_session,
				      ds->max_templates, ids, &cnt) < 0) {
			send_line(cfd, "ERROR get_tids\n");
			return;
		}
		char resp[512];
		int pos = snprintf(resp, sizeof(resp), "OK TIDS %u", cnt);
		for (uint32_t i = 0; i < cnt && pos < (int)sizeof(resp) - 16; i++)
			pos += snprintf(resp + pos, sizeof(resp) - (size_t)pos, " %u", ids[i]);
		snprintf(resp + pos, sizeof(resp) - (size_t)pos, "\n");
		send_line(cfd, resp);
	} else if (strcmp(line, "GC") == 0) {
		if (ds->resident && ensure_unified_db_loaded(ds) == 0)
			gc_unified_db(ds);
		send_line(cfd, "OK GC\n");
	} else if (strncmp(line, "IDENTIFY_TIDS ", 14) == 0) {
		handle_identify_tids_cmd(ds, cfd, sig_fd, line + 14);
	} else if (strcmp(line, "ENROL_PAUSE") == 0) {
		ds->wake_cache_valid = false;
		/* Reclaim any deleted finger slots in unified-ta.db BEFORE releasing TA! */
		if (ds->resident && ensure_unified_db_loaded(ds) == 0)
			gc_unified_db(ds);
		ds->paused_for_enrol = true;
		teardown_resident(ds);
		send_line(cfd, "OK PAUSED\n");
	} else if (strcmp(line, "ENROL_RESUME") == 0) {
		ds->paused_for_enrol = false;
		(void)ensure_resident(ds);
		send_line(cfd, "OK RESUMED\n");
	} else {
		send_line(cfd, "ERROR unknown_cmd\n");
	}
}

int main(void)
{
	setvbuf(stderr, NULL, _IOLBF, 0);
	signal(SIGPIPE, SIG_IGN);

	sigset_t mask;
	sigemptyset(&mask);
	sigaddset(&mask, SIGTERM);
	sigaddset(&mask, SIGINT);
	sigprocmask(SIG_BLOCK, &mask, NULL);
	int sig_fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);

	mkdir(RUN_DIR, 0700);
	chmod(RUN_DIR, 0700);
	unlink(SOCK_PATH);

	int sfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (sfd < 0) {
		perror("socket");
		return 1;
	}
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", SOCK_PATH);
	umask(0077);
	if (bind(sfd, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
	    chmod(SOCK_PATH, 0600) < 0 || listen(sfd, 8) < 0) {
		perror("bind/listen");
		return 1;
	}

	struct daemon_state ds = {
		.power_fd = -1, .loader_fd = -1, .client_fd = -1,
		.supplicant_pid = -1, .uinput_fd = -1, .inhibit_fd = -1,
		.user_bus_uid = (uid_t)-1, .max_templates = 5,
	};
	ds.uinput_fd = init_uinput_wakeup();

	if (sd_bus_open_system(&ds.bus) >= 0) {
		sd_bus_match_signal(ds.bus, NULL,
				    "org.freedesktop.login1",
				    "/org/freedesktop/login1",
				    "org.freedesktop.login1.Manager",
				    "PrepareForSleep",
				    on_prepare_for_sleep, &ds);
		acquire_sleep_inhibitor(&ds);
	}

	/* Pre-warm fpcliu TA + unified-ta.db immediately at startup, and GC any stale prints once */
	if (ensure_resident(&ds) == 0) {
		gc_unified_db(&ds);
		(void)query_output(ds.client_fd, ds.client_session, SENSOR_SLEEP, NULL);
	}
	sd_notify(0, "READY=1\nSTATUS=FPC1264 unified multi-finger TA daemon active");

	bool running = true;
	while (running) {
		/* Manage screen-off wake-on-touch arming while idle */
		if (!ds.paused_for_enrol && !ds.sleeping) {
			bool dark = is_display_off();
			if (dark) {
				if (!ds.was_dark) {
					ds.was_dark = true;
					ds.dark_since_ms = now_ms();
				}
				if (!ds.sensor_armed_idle &&
				    (now_ms() - ds.dark_since_ms) >= DARK_ARM_DELAY_MS) {
					arm_sensor_idle_wake(&ds, false);
				}
			} else {
				ds.was_dark = false;
				if (ds.sensor_armed_idle)
					disarm_sensor_idle(&ds);
			}
		}

		int bus_fd = ds.bus ? sd_bus_get_fd(ds.bus) : -1;
		int watch_power = (ds.sensor_armed_idle && ds.power_fd >= 0) ? ds.power_fd : -1;
		struct pollfd pfds[4] = {
			{ .fd = sfd,         .events = POLLIN },
			{ .fd = bus_fd,      .events = (bus_fd >= 0) ? POLLIN : 0 },
			{ .fd = watch_power, .events = (watch_power >= 0) ? POLLIN : 0 },
			{ .fd = sig_fd,      .events = POLLIN },
		};
		if (ds.user_bus) {
			while (sd_bus_process(ds.user_bus, NULL) > 0) {}
		}
		/* 80 ms during dark-arm countdown, 200 ms steady-state (~0% CPU, 0 wakeups in s2idle) */
		int idle_poll_ms = (ds.was_dark && !ds.sensor_armed_idle) ? 80 : 200;
		int pr = poll(pfds, 4, idle_poll_ms);
		if (pr < 0 && errno == EINTR)
			continue;
		if (pfds[3].revents & POLLIN) {
			running = false;
			break;
		}
		if (bus_fd >= 0 && (pfds[1].revents & POLLIN)) {
			while (sd_bus_process(ds.bus, NULL) > 0) {}
		}
		if (watch_power >= 0 && (pfds[2].revents & POLLIN)) {
			handle_idle_touch_irq(&ds);
		}
		if (pfds[0].revents & POLLIN) {
			int cfd = accept4(sfd, NULL, NULL, SOCK_CLOEXEC);
			if (cfd >= 0) {
				handle_client(&ds, cfd, sig_fd);
				close(cfd);
			}
		}
	}

	sd_notify(0, "STOPPING=1");
	teardown_resident(&ds);
	release_sleep_inhibitor(&ds);
	drop_user_bus(&ds);
	if (ds.bus) sd_bus_unref(ds.bus);
	if (ds.uinput_fd >= 0) { ioctl(ds.uinput_fd, UI_DEV_DESTROY); close(ds.uinput_fd); }
	close(sfd);
	unlink(SOCK_PATH);
	close(sig_fd);
	return 0;
}
