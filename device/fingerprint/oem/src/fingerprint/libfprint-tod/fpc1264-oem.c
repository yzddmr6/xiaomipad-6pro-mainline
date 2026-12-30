/* SPDX-License-Identifier: LGPL-2.1-or-later
 * Native multi-finger TOD adapter v2 for Xiaomi Pad 6 Pro (liuqin) FPC1264 OEM TA.
 * Uses unified TA database owned by persistent liuqin-fpc-daemon over /run/liuqin-fpc-daemon/sock:
 * - Each FpPrint stores lightweight version=2 4-byte template_id (no 772 KiB disk staging).
 * - Single-touch O(1) ~130-180 ms 1:N identify via native BIO_IDENTIFY (11/4).
 * - Instant cancellation, adaptive template updates persisted directly by daemon,
 *   and automatic 11/9 garbage collection of deleted fingers.
 */
#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <gmodule.h>
#include <glib/gstdio.h>
#include <fpi-device.h>
#include <fpi-print.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define DAEMON_SOCK_PATH "/run/liuqin-fpc-daemon/sock"
#define MAX_PRINTS       25

typedef struct {
  FpDevice parent;

  /* Enrollment child */
  GSubprocess *child;
  GDataInputStream *enrol_output;
  GError *enrol_error;
  gchar *directory;
  gchar *database;
  FpPrint *enrolled_print;
  gint enrol_stages;
  gint enrol_completed;
  guint enrol_remaining;
  gboolean enrol_cleaned;
  gboolean enrol_succeeded;
  gboolean enrol_full;

  /* Persistent daemon socket verify / identify state */
  GSocketConnection *conn;
  GDataInputStream *sock_in;
  GCancellable *sock_cancel;
  gboolean is_identify;
  gboolean cancelled;
  GPtrArray *candidates; /* FpPrint* refs */
} FpiDeviceFpc1264Oem;

typedef struct { FpDeviceClass parent; } FpiDeviceFpc1264OemClass;
G_DEFINE_TYPE (FpiDeviceFpc1264Oem, fpi_device_fpc1264_oem, FP_TYPE_DEVICE)

static gboolean
daemon_simple_cmd (const char *cmd)
{
  int fd = socket (AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0)
    return FALSE;
  struct sockaddr_un addr = { .sun_family = AF_UNIX };
  g_strlcpy (addr.sun_path, DAEMON_SOCK_PATH, sizeof (addr.sun_path));
  struct timeval tv = { .tv_sec = 8, .tv_usec = 0 };
  setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof (tv));
  setsockopt (fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof (tv));
  if (connect (fd, (struct sockaddr *) &addr, sizeof (addr)) < 0) {
    close (fd);
    return FALSE;
  }
  size_t len = strlen (cmd);
  ssize_t w = send (fd, cmd, len, MSG_NOSIGNAL);
  char resp[128] = { 0 };
  ssize_t r = (w == (ssize_t) len) ? recv (fd, resp, sizeof (resp) - 1, 0) : -1;
  close (fd);
  return r > 0 && g_str_has_prefix (resp, "OK ");
}

static void
clear_operation (FpiDeviceFpc1264Oem *self)
{
  g_clear_object (&self->child);
  g_clear_object (&self->enrol_output);
  g_clear_error (&self->enrol_error);
  g_clear_object (&self->sock_cancel);
  g_clear_object (&self->sock_in);
  g_clear_object (&self->conn);
  g_clear_pointer (&self->candidates, g_ptr_array_unref);

  if (self->database)
    g_unlink (self->database);
  if (self->directory)
    g_rmdir (self->directory);
  g_clear_pointer (&self->database, g_free);
  g_clear_object (&self->enrolled_print);
  g_clear_pointer (&self->directory, g_free);

  self->enrol_stages = 0;
  self->enrol_completed = 0;
  self->enrol_remaining = 0;
  self->enrol_cleaned = FALSE;
  self->enrol_succeeded = FALSE;
  self->enrol_full = FALSE;
  self->is_identify = FALSE;
}

static void
probe (FpDevice *device)
{
  struct stat info;
  if (lstat ("/dev/fpc1020", &info) || !S_ISCHR (info.st_mode))
    fpi_device_probe_complete (device, NULL, NULL,
                               fpi_device_error_new_msg (FP_DEVICE_ERROR_NOT_SUPPORTED,
                                                         "FPC1264 device is unavailable"));
  else
    fpi_device_probe_complete (device, "liuqin-fpc1264-oem", "FPC1264 OEM on liuqin", NULL);
}

static void
open_device (FpDevice *device)
{
  fpi_device_open_complete (device, geteuid () == 0 ? NULL :
                            fpi_device_error_new_msg (FP_DEVICE_ERROR_GENERAL,
                                                      "The OEM runtime requires a privileged caller"));
}

static void
close_device (FpDevice *device)
{
  clear_operation ((FpiDeviceFpc1264Oem *) device);
  fpi_device_close_complete (device, NULL);
}

/* ==================== Enrollment ==================== */
static gboolean
load_enrolled_tid (FpiDeviceFpc1264Oem *self, GError **error)
{
  struct stat info;
  int fd = g_open (self->database, O_RDONLY | O_CLOEXEC | O_NOFOLLOW, 0);
  guint8 raw[4] = { 0 };
  g_autoptr(GVariant) data = NULL;
  gboolean ok = FALSE;

  if (fd < 0 || fstat (fd, &info) || !S_ISREG (info.st_mode) ||
      info.st_uid != 0 || info.st_gid != 0 || (info.st_mode & 0777) != 0600 ||
      info.st_size != 4)
    goto out;
  if (read (fd, raw, 4) != 4)
    goto out;
  uint32_t tid = 0;
  memcpy (&tid, raw, 4);
  if (tid == 0)
    goto out;

  data = g_variant_ref_sink (g_variant_new ("(u@ay)", 2u,
             g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, raw, 4, 1)));
  fpi_print_set_type (self->enrolled_print, FPI_PRINT_RAW);
  g_object_set (self->enrolled_print, "fpi-data", data, NULL);
  ok = TRUE;
out:
  if (fd >= 0)
    close (fd);
  if (!ok)
    g_set_error_literal (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_DATA_INVALID,
                         "The enrolled fingerprint template ID is invalid");
  return ok;
}

static void
enrol_finished (GObject *source, GAsyncResult *result, gpointer user_data)
{
  FpDevice *device = user_data;
  FpiDeviceFpc1264Oem *self = (FpiDeviceFpc1264Oem *) device;
  g_autoptr(GError) error = NULL;
  FpPrint *print = NULL;
  gboolean waited = g_subprocess_wait_finish (G_SUBPROCESS (source), result, &error);
  gboolean exited = waited && g_subprocess_get_if_exited (G_SUBPROCESS (source));
  gint status = exited ? g_subprocess_get_exit_status (G_SUBPROCESS (source)) : -1;
  gboolean cancelled = self->cancelled || fpi_device_action_is_cancelled (device);
  gboolean valid = exited && status == 0 && self->enrol_cleaned &&
                   self->enrol_succeeded && !self->enrol_error;

  if (cancelled && self->enrol_cleaned) {
    g_clear_error (&error);
    error = g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                 "Fingerprint enrollment cancelled after cleanup");
  } else if (self->enrol_full) {
    g_clear_error (&error);
    error = fpi_device_error_new_msg (FP_DEVICE_ERROR_DATA_FULL,
                                      "Hardware fingerprint storage is full");
  } else if (self->enrol_error) {
    g_clear_error (&error);
    error = g_steal_pointer (&self->enrol_error);
  } else if (!valid || cancelled) {
    g_clear_error (&error);
    error = fpi_device_error_new_msg (FP_DEVICE_ERROR_GENERAL,
                                      "OEM enrollment did not finish with confirmed cleanup");
  } else if (load_enrolled_tid (self, &error)) {
    print = g_steal_pointer (&self->enrolled_print);
  }
  clear_operation (self);
  fpi_device_report_finger_status (device, FP_FINGER_STATUS_NONE);
  /* Complete enroll FIRST so fprintd persists /var/lib/fprint/.../<slot> to disk before ENROL_RESUME! */
  fpi_device_enroll_complete (device, print, g_steal_pointer (&error));
  daemon_simple_cmd ("ENROL_RESUME\n");
  g_object_unref (device);
}

static void
enrol_retry (FpDevice *device, FpDeviceRetry retry)
{
  FpiDeviceFpc1264Oem *self = (FpiDeviceFpc1264Oem *) device;
  if (!self->cancelled)
    fpi_device_enroll_progress (device, self->enrol_completed, NULL,
                                fpi_device_retry_new (retry));
}

static void
enrol_status_line (FpDevice *device, const gchar *line)
{
  FpiDeviceFpc1264Oem *self = (FpiDeviceFpc1264Oem *) device;
  gint status;
  guint remaining;
  gchar extra;

  if (g_str_equal (line, "native_enrol_cleanup=OK"))
    self->enrol_cleaned = TRUE;
  else if (g_str_equal (line, "native_enrol=OK unified_template=1"))
    self->enrol_succeeded = self->enrol_cleaned;
  else if (g_str_equal (line, "native_enrol=FULL"))
    self->enrol_full = TRUE;
  else if (!self->cancelled &&
           sscanf (line, "enrol_progress_status=%d remaining=%u%c", &status, &remaining, &extra) == 2) {
    if (status < 0 || remaining >= 40) {
      enrol_retry (device, FP_DEVICE_RETRY_GENERAL);
      return;
    }
    if (!self->enrol_stages) {
      self->enrol_stages = remaining + 1;
      self->enrol_remaining = remaining + 1;
      fpi_device_set_nr_enroll_stages (device, self->enrol_stages);
    }
    if (remaining >= self->enrol_remaining) {
      enrol_retry (device, FP_DEVICE_RETRY_GENERAL);
      return;
    }
    self->enrol_remaining = remaining;
    gint completed = CLAMP (self->enrol_stages - (gint) remaining, 0, self->enrol_stages - 1);
    while (!self->cancelled && self->enrol_completed < completed)
      fpi_device_enroll_progress (device, ++self->enrol_completed, NULL, NULL);
  } else if (!self->cancelled && g_str_has_prefix (line, "capture_rejected=")) {
    enrol_retry (device, FP_DEVICE_RETRY_GENERAL);
  } else if (!self->cancelled && g_str_has_prefix (line, "READY lift finger")) {
    fpi_device_report_finger_status (device, FP_FINGER_STATUS_PRESENT);
  } else if (!self->cancelled && g_str_has_prefix (line, "READY enrol attempt=")) {
    fpi_device_report_finger_status (device, FP_FINGER_STATUS_NEEDED);
  }
}

static void enrol_read_line (GObject *source, GAsyncResult *result, gpointer user_data);

static void
enrol_read_next (FpDevice *device)
{
  FpiDeviceFpc1264Oem *self = (FpiDeviceFpc1264Oem *) device;
  g_data_input_stream_read_line_async (self->enrol_output, G_PRIORITY_DEFAULT, NULL,
                                       enrol_read_line, device);
}

static void
enrol_read_line (GObject *source, GAsyncResult *result, gpointer user_data)
{
  FpDevice *device = user_data;
  FpiDeviceFpc1264Oem *self = (FpiDeviceFpc1264Oem *) device;
  g_autoptr(GError) error = NULL;
  gsize length;
  g_autofree gchar *line = g_data_input_stream_read_line_finish_utf8 (G_DATA_INPUT_STREAM (source),
                                                                      result, &length, &error);
  if (line) {
    if (length <= 4096)
      enrol_status_line (device, line);
    enrol_read_next (device);
    return;
  }
  if (error) {
    self->enrol_error = g_steal_pointer (&error);
    g_subprocess_send_signal (self->child, SIGTERM);
  }
  g_subprocess_wait_async (self->child, NULL, enrol_finished, device);
}

static void
enrol (FpDevice *device)
{
  FpiDeviceFpc1264Oem *self = (FpiDeviceFpc1264Oem *) device;
  FpPrint *print;
  const gchar *bundle = g_getenv ("LIUQIN_FPC_OEM_RUNTIME");
  const gchar *username;
  struct stat info;
  g_autofree gchar *provider = NULL;
  g_autoptr(GError) error = NULL;
  g_autoptr(GSubprocessLauncher) launcher = NULL;

  fpi_device_get_enroll_data (device, &print);
  username = fp_print_get_username (print);
  if (!username || !*username || !FP_FINGER_IS_VALID (fp_print_get_finger (print))) {
    error = fpi_device_error_new (FP_DEVICE_ERROR_DATA_INVALID);
    goto failed;
  }
  if (!bundle || !g_path_is_absolute (bundle) || lstat (bundle, &info) ||
      !S_ISDIR (info.st_mode) || info.st_uid != 0 || (info.st_mode & 0022)) {
    error = fpi_device_error_new_msg (FP_DEVICE_ERROR_GENERAL, "Supply a trusted OEM runtime directory");
    goto failed;
  }
  provider = g_build_filename (bundle, "native_enrol.py", NULL);
  if (lstat (provider, &info) || !S_ISREG (info.st_mode) || info.st_uid != 0 || (info.st_mode & 0022)) {
    error = fpi_device_error_new_msg (FP_DEVICE_ERROR_GENERAL, "Native enrollment provider is missing");
    goto failed;
  }

  /* Pause resident TA daemon (also triggers native 11/9 GC of any deleted fingers!) */
  daemon_simple_cmd ("ENROL_PAUSE\n");

  self->directory = g_dir_make_tmp ("liuqin-fpc-enrol-XXXXXX", &error);
  if (!self->directory)
    goto failed;
  self->database = g_build_filename (self->directory, "enrolled.tid", NULL);
  self->cancelled = FALSE;
  self->enrolled_print = g_object_ref (print);
  fpi_device_set_nr_enroll_stages (device, 20);
  launcher = g_subprocess_launcher_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE);
  g_subprocess_launcher_setenv (launcher, "PYTHONUNBUFFERED", "1", TRUE);
  self->child = g_subprocess_launcher_spawn (launcher, &error, "/usr/bin/python3", provider,
                                             "--enrol", username, self->database, NULL);
  if (!self->child)
    goto failed;
  self->enrol_output = g_data_input_stream_new (g_subprocess_get_stdout_pipe (self->child));
  fpi_device_report_finger_status (device, FP_FINGER_STATUS_NEEDED);
  enrol_read_next (g_object_ref (device));
  return;
failed:
  clear_operation (self);
  daemon_simple_cmd ("ENROL_RESUME\n");
  fpi_device_enroll_complete (device, NULL, g_steal_pointer (&error));
}

/* ==================== Async Persistent Daemon Verify / Identify ==================== */
static void
complete_match_op (FpDevice *device, gboolean is_identify, GError *error)
{
  fpi_device_report_finger_status (device, FP_FINGER_STATUS_NONE);
  if (is_identify)
    fpi_device_identify_complete (device, error);
  else
    fpi_device_verify_complete (device, error);
}

static void sock_read_line (GObject *source, GAsyncResult *result, gpointer user_data);

static void
sock_read_next (FpDevice *device)
{
  FpiDeviceFpc1264Oem *self = (FpiDeviceFpc1264Oem *) device;
  g_data_input_stream_read_line_async (self->sock_in, G_PRIORITY_DEFAULT, self->sock_cancel,
                                       sock_read_line, device);
}

static void
sock_read_line (GObject *source, GAsyncResult *result, gpointer user_data)
{
  FpDevice *device = user_data;
  FpiDeviceFpc1264Oem *self = (FpiDeviceFpc1264Oem *) device;
  gboolean is_identify = self->is_identify;
  g_autoptr(GError) error = NULL;
  gsize length = 0;
  g_autofree gchar *line = g_data_input_stream_read_line_finish_utf8 (G_DATA_INPUT_STREAM (source),
                                                                      result, &length, &error);
  if (line && g_str_equal (line, "READY")) {
    fpi_device_report_finger_status (device, FP_FINGER_STATUS_NEEDED);
    sock_read_next (device);
    return;
  }

  gboolean cancelled = self->cancelled || fpi_device_action_is_cancelled (device) ||
                       (line && g_str_equal (line, "CANCELLED"));

  if (cancelled) {
    clear_operation (self);
    complete_match_op (device, is_identify,
                       g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                            "Fingerprint operation cancelled"));
    g_object_unref (device);
    return;
  }

  if (!line) {
    clear_operation (self);
    complete_match_op (device, is_identify,
                       error ? g_steal_pointer (&error) :
                       fpi_device_error_new_msg (FP_DEVICE_ERROR_GENERAL,
                                                 "Persistent FPC daemon closed connection"));
    g_object_unref (device);
    return;
  }

  if (g_str_has_prefix (line, "MATCH ")) {
    guint idx = 0;
    if (sscanf (line, "MATCH %u", &idx) == 1 &&
        self->candidates && idx < self->candidates->len) {
      g_autoptr(FpPrint) matched = g_object_ref (g_ptr_array_index (self->candidates, idx));
      clear_operation (self);
      g_message ("OEM %s result=matched idx=%u", is_identify ? "identify" : "verify", idx);
      if (is_identify)
        fpi_device_identify_report (device, matched, NULL, NULL);
      else
        fpi_device_verify_report (device, FPI_MATCH_SUCCESS, NULL, NULL);
      complete_match_op (device, is_identify, NULL);
      g_object_unref (device);
      return;
    }
  } else if (g_str_has_prefix (line, "NOMATCH")) {
    clear_operation (self);
    g_message ("OEM %s result=not_matched", is_identify ? "identify" : "verify");
    if (is_identify)
      fpi_device_identify_report (device, NULL, NULL, NULL);
    else
      fpi_device_verify_report (device, FPI_MATCH_FAIL, NULL, NULL);
    complete_match_op (device, is_identify, NULL);
    g_object_unref (device);
    return;
  } else if (g_str_has_prefix (line, "RETRY")) {
    clear_operation (self);
    g_message ("OEM %s result=retry_scan", is_identify ? "identify" : "verify");
    GError *rerr = fpi_device_retry_new (FP_DEVICE_RETRY_GENERAL);
    if (is_identify)
      fpi_device_identify_report (device, NULL, NULL, rerr);
    else
      fpi_device_verify_report (device, FPI_MATCH_ERROR, NULL, rerr);
    complete_match_op (device, is_identify, NULL);
    g_object_unref (device);
    return;
  }

  g_warning ("OEM %s daemon error: %s", is_identify ? "identify" : "verify", line);
  clear_operation (self);
  complete_match_op (device, is_identify,
                     fpi_device_error_new_msg (FP_DEVICE_ERROR_GENERAL,
                                               "OEM daemon failed: %s", line));
  g_object_unref (device);
}

static gboolean
extract_print_tid (FpPrint *print, uint32_t *tid_out)
{
  g_autoptr(GVariant) data = NULL;
  g_autoptr(GVariant) bytes = NULL;
  guint32 version = 0;
  gsize length = 0;
  const guint8 *raw = NULL;

  g_object_get (print, "fpi-data", &data, NULL);
  if (!data || !g_variant_is_of_type (data, G_VARIANT_TYPE ("(uay)")))
    return FALSE;
  g_variant_get (data, "(u@ay)", &version, &bytes);
  raw = g_variant_get_fixed_array (bytes, &length, 1);
  if (version != 2 || !raw || length != 4)
    return FALSE;
  uint32_t tid = 0;
  memcpy (&tid, raw, 4);
  if (tid == 0)
    return FALSE;
  *tid_out = tid;
  return TRUE;
}

static void
start_daemon_match (FpDevice *device, GPtrArray *prints, gboolean is_identify)
{
  FpiDeviceFpc1264Oem *self = (FpiDeviceFpc1264Oem *) device;
  g_autoptr(GError) error = NULL;
  g_autoptr(GSocketClient) client = NULL;
  g_autoptr(GSocketAddress) addr = NULL;
  g_autoptr(GString) cmd = NULL;
  uint32_t tids[MAX_PRINTS];
  guint valid_count = 0;

  self->is_identify = is_identify;
  self->cancelled = FALSE;
  self->candidates = g_ptr_array_new_with_free_func (g_object_unref);

  guint limit = MIN (prints->len, (guint) MAX_PRINTS);
  for (guint i = 0; i < limit; i++) {
    FpPrint *p = g_ptr_array_index (prints, i);
    uint32_t tid = 0;
    if (extract_print_tid (p, &tid)) {
      g_object_set_data (G_OBJECT (p), "liuqin-fpc-oem-original", NULL);
      g_ptr_array_add (self->candidates, g_object_ref (p));
      tids[valid_count++] = tid;
    }
  }
  if (valid_count == 0) {
    error = fpi_device_error_new_msg (FP_DEVICE_ERROR_DATA_NOT_FOUND,
                                      "No enrolled v2 unified templates found");
    goto failed;
  }

  client = g_socket_client_new ();
  g_socket_client_set_timeout (client, 5);
  addr = g_unix_socket_address_new (DAEMON_SOCK_PATH);
  self->conn = g_socket_client_connect (client, G_SOCKET_CONNECTABLE (addr), NULL, &error);
  if (!self->conn)
    goto failed;

  cmd = g_string_new (NULL);
  g_string_append_printf (cmd, "IDENTIFY_TIDS %u", valid_count);
  for (guint i = 0; i < valid_count; i++)
    g_string_append_printf (cmd, " %u", tids[i]);
  g_string_append_c (cmd, '\n');

  GOutputStream *out = g_io_stream_get_output_stream (G_IO_STREAM (self->conn));
  if (!g_output_stream_write_all (out, cmd->str, cmd->len, NULL, NULL, &error))
    goto failed;

  self->sock_cancel = g_cancellable_new ();
  self->sock_in = g_data_input_stream_new (g_io_stream_get_input_stream (G_IO_STREAM (self->conn)));
  sock_read_next (g_object_ref (device));
  return;

failed:
  clear_operation (self);
  complete_match_op (device, is_identify, g_steal_pointer (&error));
}

static void
verify (FpDevice *device)
{
  FpPrint *print = NULL;
  fpi_device_get_verify_data (device, &print);
  g_autoptr(GPtrArray) arr = g_ptr_array_new ();
  if (print)
    g_ptr_array_add (arr, print);
  start_daemon_match (device, arr, FALSE);
}

static void
identify (FpDevice *device)
{
  GPtrArray *prints = NULL;
  fpi_device_get_identify_data (device, &prints);
  start_daemon_match (device, prints, TRUE);
}

static void
cancel (FpDevice *device)
{
  FpiDeviceFpc1264Oem *self = (FpiDeviceFpc1264Oem *) device;
  self->cancelled = TRUE;
  if (self->child)
    g_subprocess_send_signal (self->child, SIGTERM);
  if (self->conn) {
    GSocket *sock = g_socket_connection_get_socket (self->conn);
    if (sock) {
      g_socket_set_blocking (sock, FALSE);
      (void) g_socket_send (sock, "CANCEL\n", 7, NULL, NULL);
      (void) g_socket_shutdown (sock, FALSE, TRUE, NULL);
    }
  }
  if (self->sock_cancel)
    g_cancellable_cancel (self->sock_cancel);
}

static void
fpi_device_fpc1264_oem_init (FpiDeviceFpc1264Oem *self)
{
  (void) self;
}

static void
fpi_device_fpc1264_oem_class_init (FpiDeviceFpc1264OemClass *klass)
{
  static const FpIdEntry devices[] = {
    { .virtual_envvar = "FP_LIUQIN_FPC1264_OEM_ENABLE" }, { .pid = 0 }
  };
  FpDeviceClass *device = FP_DEVICE_CLASS (klass);
  device->id = "fpc1264_oem";
  device->full_name = "FPC1264 OEM on liuqin";
  device->type = FP_DEVICE_TYPE_VIRTUAL;
  device->scan_type = FP_SCAN_TYPE_PRESS;
  device->id_table = devices;
  device->temp_hot_seconds = -1;
  device->nr_enroll_stages = 20;
  device->probe = probe;
  device->open = open_device;
  device->close = close_device;
  device->enroll = enrol;
  device->verify = verify;
  device->identify = identify;
  device->cancel = cancel;
  fpi_device_class_auto_initialize_features (device);
}

G_MODULE_EXPORT GType
fpi_tod_shared_driver_get_type (void)
{
  return fpi_device_fpc1264_oem_get_type ();
}
