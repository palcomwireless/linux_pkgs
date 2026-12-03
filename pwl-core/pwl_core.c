/*
 * Copyright (C) 2024 Palcom International Corporation
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or (at
 * your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <http://www.gnu.org/licenses>.
 */

#include <stdio.h>
#include <time.h>
#include <sys/msg.h>

#include "common.h"
#include "dbus_common.h"
#include "log.h"
#include "pwl_mm.h"
#include "pwl_core.h"

extern gchar* pcieid_info[];

#define AUTOSUSPEND_DELAY_NODE_PATH     "/sys/bus/pci/devices/%s/power/autosuspend_delay_ms"
#define AUTOSUSPEND_DELAY_VALUE         "5000"

static gpointer mbim_device_thread(gpointer data);

static GMainLoop *gp_loop;
static pwlCore *gp_skeleton = NULL;

static MbimDevice *g_device;
static GCancellable *g_cancellable;
static MbimDevice *g_pci_device;
static GCancellable *g_pci_cancellable;

static gboolean gb_recoverying = FALSE;

// For GPIO reset
// int g_check_fastboot_retry_count;
// int g_wait_modem_port_retry_count;
// int g_wait_at_port_retry_count;
int g_fw_update_retry_count;
int g_do_hw_reset_count;
int g_need_retry_fw_update;

// For PCI hw reset
mbim_device_ready_callback g_ready_cb;
pthread_mutex_t g_device_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t g_device_cond = PTHREAD_COND_INITIALIZER;
int g_mode = 0;
int g_rescan_failure_count = 0;
gboolean g_device_cap_check_pass = FALSE;
gboolean g_hw_reset_check = FALSE;
int g_bootup_failure_count;
int g_bootup_failure_limit;

int do_shell_cmd(char *cmd, char *response) {
    FILE *fp = NULL;
    char buffer[SHELL_CMD_RSP_LENGTH];

    fp = popen(cmd, "r");
    if (fp == NULL)
        return RET_FAILED;
    if (DEBUG) PWL_LOG_DEBUG("cmd: %s", cmd);
    memset(buffer, 0, sizeof(buffer));
    char *ret = fgets(buffer, sizeof(buffer), fp);
    strcpy(response, buffer);
    pclose(fp);
    return RET_OK;
}

int get_full_path(char *full_path) {
    char command[SHELL_CMD_RSP_LENGTH];
    char rsp[SHELL_CMD_RSP_LENGTH];
    memset(rsp, 0, sizeof(rsp));
    sprintf(command, "find /sys/ -name %s", DEVICE_MODE_NAME);
    do_shell_cmd(command, rsp);
    if (strlen(rsp) > 0) {
        strcpy(full_path, rsp);
        return RET_OK;
    } else {
        return RET_FAILED;
    }
}
int get_device_node_path(char *full_path, char *device_node_path) {
    int full_patch_size = strlen(full_path);
    char temp[full_patch_size + 1];
    memset(temp, 0, sizeof(temp));
    strcpy(temp, full_path);
    char *token = strtok(temp, "/");
    while (token != NULL) {
        if (strstr(token, DEVICE_MODE_NAME)) {
            strcat(device_node_path, "/");
            break;
        }
        strcat(device_node_path, "/");
        strcat(device_node_path, token);
        token = strtok(NULL, "/");
    }
    return RET_OK;
}

int get_device_mode(char *device_node_path, char *mode) {
    char buffer[DEVICE_MODE_LENGTH];
    char file_name[SHELL_CMD_RSP_LENGTH];
    // device_node_path is itself SHELL_CMD_RSP_LENGTH, so appending the node
    // name can exceed the buffer. With -D_FORTIFY_SOURCE that aborts the
    // process, and this sits on the PCIe hardware reset path.
    if (snprintf(file_name, sizeof(file_name), "%s%s",
                 device_node_path, DEVICE_MODE_NAME) >= (int)sizeof(file_name)) {
        PWL_LOG_ERR("Device node path too long: %s", device_node_path);
        return RET_FAILED;
    }

    PWL_LOG_DEBUG("Get mode from: %s", file_name);

    FILE *fp = fopen(file_name, "rb");
    if (fp) {
        // fread neither terminates the buffer nor touches it when the file is
        // empty, so a full read left mode[] without a NUL and strcpy ran off
        // the end of both buffers. Leave room for the terminator and write it.
        size_t read_bytes = fread(buffer, 1, sizeof(buffer) - 1, fp);
        fclose(fp);
        buffer[read_bytes] = '\0';
        // The caller's buffer is the same size, and buffer is now a string no
        // longer than it.
        strcpy(mode, buffer);
        return RET_OK;
    } else {
        PWL_LOG_ERR("File open fail!");
    }
    return RET_FAILED;
}

int set_device_mode(char *device_node_path, char *node, char *value) {
    // echo "reset" > ${device_path}t7xx_mode
    char file_name[SHELL_CMD_RSP_LENGTH];
    if (snprintf(file_name, sizeof(file_name), "%s%s",
                 device_node_path, node) >= (int)sizeof(file_name)) {
        PWL_LOG_ERR("Device node path too long: %s", device_node_path);
        return RET_FAILED;
    }

    FILE *fp = fopen(file_name, "w");
    if (fp) {
        PWL_LOG_DEBUG("Set %s to %s", value, file_name);
        fprintf(fp, "%s", value);
        fclose(fp);
        return RET_OK;
    } else {
        PWL_LOG_ERR("File open fail!");
    }
    return RET_FAILED;
}

int do_pci_hw_reset(int reset_mode) {
    //full_path
    char full_path[SHELL_CMD_RSP_LENGTH];
    memset(full_path, 0, sizeof(full_path));
    if (get_full_path(full_path) == RET_OK)
        PWL_LOG_DEBUG("Full path: %s", full_path);
    else {
        PWL_LOG_ERR("Get full path error!");
        return RET_FAILED;
    }

    //device node path
    char device_node_path[SHELL_CMD_RSP_LENGTH];
    memset(device_node_path, 0, sizeof(device_node_path));
    if (get_device_node_path(full_path, device_node_path) == RET_OK) {
        PWL_LOG_DEBUG("Device node: %s", device_node_path);
    } else {
        PWL_LOG_ERR("Get device node path error!");
        return RET_FAILED;
    }

    // Get device mode
    char device_mode[DEVICE_MODE_LENGTH];
    memset(device_mode, 0, sizeof(device_mode));
    if (get_device_mode(device_node_path, device_mode) == RET_OK) {
        PWL_LOG_DEBUG("Device mode: %s", device_mode);
    } else {
        PWL_LOG_ERR("Get Device mode error!");
        return RET_FAILED;
    }

    //Write reset to t7xx_mode
    if (reset_mode == DEVICE_HW_RESET) {
        set_device_mode(device_node_path, DEVICE_MODE_NAME, "reset");
        PWL_LOG_DEBUG("Sleep %d secs", DEVICE_REMOVE_DELAY);
        for (int i = 0; i < DEVICE_REMOVE_DELAY; i++) {
            if (DEBUG) PWL_LOG_DEBUG("Sleep %i", i);
            sleep(1);
        }
        memset(device_mode, 0, sizeof(device_mode));
        if (get_device_mode(device_node_path, device_mode) == RET_OK) {
            PWL_LOG_DEBUG("Device mode: %s", device_mode);
        } else {
            PWL_LOG_ERR("Get Device mode error!");
            return RET_FAILED;
        }
    }

    //Remove device
    PWL_LOG_INFO("Remove device from pci");
    set_device_mode(device_node_path, DEVICE_REMOVE_NAME, "1");
    PWL_LOG_DEBUG("Sleep %d secs", DEVICE_RESCAN_DELAY);
    for (int i = 0; i < DEVICE_RESCAN_DELAY; i++) {
        if (DEBUG) PWL_LOG_DEBUG("Sleep %i", i);
        sleep(1);
    }

    //Rescan device
    PWL_LOG_INFO("Rescan pci");
    set_device_mode("/sys/bus/pci/", DEVICE_RESCAN_NAME, "1");
    PWL_LOG_DEBUG("Sleep 30 secs");
    for (int i = 0; i < 30; i++) {
        if (DEBUG) PWL_LOG_DEBUG("Sleep %i", i);
        sleep(1);
    }
    PWL_LOG_INFO("Rescan done");

    memset(device_mode, 0, sizeof(device_mode));
    if (get_device_mode(device_node_path, device_mode) == RET_OK) {
        PWL_LOG_DEBUG("Device mode: %s", device_mode);
    } else {
        PWL_LOG_ERR("Get Device mode error!");
        return RET_FAILED;
    }
    return RET_OK;
}

static void pci_mbim_device_close_cb(MbimDevice *dev, GAsyncResult *res) {
    PWL_LOG_INFO("MBIM Device close cb");
    GError *error = NULL;

    if (!mbim_device_close_finish(dev, res, &error))
        g_error_free(error);

    pthread_cond_signal(&g_device_cond);
}

static void pci_device_close() {
    PWL_LOG_INFO("MBIM Device close");

    mbim_device_close(g_pci_device, PWL_CLOSE_MBIM_TIMEOUT_SEC, NULL,
                     (GAsyncReadyCallback) pci_mbim_device_close_cb, NULL);

    g_clear_object(&g_pci_device);
}

static void pci_device_open_cb(MbimDevice *dev, GAsyncResult *res) {
    PWL_LOG_INFO("MBIM Device open");
    g_autoptr(GError) error = NULL;

    if (!mbim_device_open_finish(dev, res, &error)) {
        PWL_LOG_ERR("Couldn't open Mbim Device: %s\n", error->message);
        return;
    }

    PWL_LOG_DEBUG("MBIM Device %s opened.", mbim_device_get_path_display(dev));

    // PWL_LOG_DEBUG("Is open: %d", mbim_device_is_open(dev));
    if (g_ready_cb != NULL) {
        g_ready_cb();
    }
}

static void pci_device_new_cb(GObject *unused, GAsyncResult *res) {
    // pthread_mutex_unlock(&g_device_mutex);
    PWL_LOG_DEBUG("== MBIM Device ready ==");

    g_autoptr(GError) error = NULL;

    g_pci_device = mbim_device_new_finish(res, &error);
    if (!g_pci_device) {
        PWL_LOG_ERR("Couldn't create MbimDevice object: %s\n", error->message);
        return;
    }

    mbim_device_open_full(g_pci_device, MBIM_DEVICE_OPEN_FLAGS_PROXY,
                          (TIMEOUT_SEC - 1), g_pci_cancellable,
                          (GAsyncReadyCallback) pci_device_open_cb, NULL);
}

gboolean find_mbim_port(gchar *port_buff_ptr, guint32 port_buff_size) {
    FILE *fp = popen("find /dev/ -name wwan0mbim*", "r");

    if (fp == NULL) {
        PWL_LOG_ERR("find port cmd error!!!");
        return RET_FAILED;
    }

    char buffer[50];
    memset(buffer, 0, sizeof(buffer));
    char *ret = fgets(buffer, sizeof(buffer), fp);
    pclose(fp);

    buffer[strcspn(buffer, "\n")] = 0;

    if ((strlen(buffer) + 1) > port_buff_size) {
        PWL_LOG_ERR("port buffer size %d not enough!!!", port_buff_size);
        return RET_FAILED;
    }

    if (strlen(buffer) <= 0)
        return RET_FAILED;

    strncpy(port_buff_ptr, buffer, strlen(buffer));

    return RET_OK;
}

gboolean find_abnormal_port(gchar *port_buff_ptr, guint32 port_buff_size) {
    FILE *fp = popen("find /dev/ -name wwan0fastboot*", "r");

    if (fp == NULL) {
        PWL_LOG_ERR("find port cmd error!!!");
        return RET_FAILED;
    }

    char buffer[50];
    memset(buffer, 0, sizeof(buffer));
    char *ret = fgets(buffer, sizeof(buffer), fp);
    pclose(fp);

    buffer[strcspn(buffer, "\n")] = 0;

    if ((strlen(buffer) + 1) > port_buff_size) {
        PWL_LOG_ERR("port buffer size %d not enough!!!", port_buff_size);
        return RET_FAILED;
    }

    if (strlen(buffer) <= 0)
        return RET_FAILED;

    strncpy(port_buff_ptr, buffer, strlen(buffer));
    PWL_LOG_DEBUG("Found abnormal port: %s", port_buff_ptr);
    return RET_OK;
}

gboolean pci_mbim_device_init(mbim_device_ready_callback cb) {
    // pthread_mutex_lock(&g_device_mutex);
    PWL_LOG_DEBUG("== MBIM Device init ==");

    g_autoptr(GFile) file = NULL;
    gchar port [20];
    memset(port, 0, sizeof(port));
    //Check if mbim port exist
    if (RET_FAILED == find_mbim_port(port, sizeof(port))) {
        PWL_LOG_ERR("Find mbim port fail!");
        return RET_FAILED;
    }
    PWL_LOG_DEBUG("mbim port: %s", port);

    file = g_file_new_for_path(port);
    g_pci_cancellable = g_cancellable_new();

    mbim_device_new(file, g_pci_cancellable,
                   (GAsyncReadyCallback) pci_device_new_cb, NULL);
    g_ready_cb = cb;

    return RET_OK;
}

void pci_mbim_device_deinit(void) {
    PWL_LOG_ERR("MBIM Device deinit");

    pci_device_close();
    if (!cond_wait(&g_device_mutex, &g_device_cond, PWL_CLOSE_MBIM_TIMEOUT_SEC)) {
        if (DEBUG) PWL_LOG_ERR("timed out or error during mbim deinit");
    }

    if (g_pci_cancellable)
        g_object_unref(g_pci_cancellable);
    if (g_pci_device)
        g_object_unref(g_pci_device);

    g_pci_cancellable = NULL;
    g_pci_device = NULL;
    // g_ready_cb = NULL;
}

// The caps check: check_module_info_v2() asks, device_caps_cb() answers on
// the main loop. The check waits for that answer (g_caps_answered) instead
// of a fixed 3 s: a healthy module answers in a fraction of a second, and a
// slow one is not judged before it had its time. Each check has a number,
// and an answer that belongs to an earlier check (it can still arrive after
// that check gave up and closed the device) is ignored.
#define PWL_CAPS_WAIT_SEC 10
static pthread_mutex_t g_caps_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_caps_cond = PTHREAD_COND_INITIALIZER;
static gboolean g_caps_answered = FALSE;
static guint g_caps_check_no = 0;

static void device_caps_cb(MbimDevice *dev, GAsyncResult *res, gpointer user_data) {
    PWL_LOG_DEBUG("== Device Caps CB ===");
    g_autoptr(MbimMessage) response = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *out_device_id = NULL;
    g_autofree gchar *out_firmware_info = NULL;
    g_autofree gchar *out_hardware_info = NULL;
    gboolean pass = FALSE;

    response = mbim_device_command_finish(dev, res, &error);
    // No response at all (timeout, device closed) or an error status: there
    // is nothing to parse.
    if (response == NULL ||
        !mbim_message_response_get_result(response, MBIM_MESSAGE_TYPE_COMMAND_DONE, &error) ||
        !mbim_message_device_caps_response_parse(response, NULL, NULL, NULL, NULL,
                                                 NULL, NULL, NULL, NULL, NULL,
                                                 &out_device_id, &out_firmware_info,
                                                 &out_hardware_info, &error)) {
        PWL_LOG_ERR("Device caps query failed: %s", error ? error->message : "no response");
    } else {
        if (DEBUG) PWL_LOG_DEBUG("[device_id]: %s", out_device_id);
        if (DEBUG) PWL_LOG_DEBUG("[firmware_info]: %s", out_firmware_info);
        if (DEBUG) PWL_LOG_DEBUG("[hardware_info]: %s", out_hardware_info);
        //Check device info correct
        if (out_firmware_info != NULL && out_hardware_info != NULL &&
            strlen(out_firmware_info) > 0 && strlen(out_hardware_info) > 0)
            pass = TRUE;
    }

    pthread_mutex_lock(&g_caps_mutex);
    if (GPOINTER_TO_UINT(user_data) == g_caps_check_no) {
        g_device_cap_check_pass = pass;
        g_caps_answered = TRUE;
        if (pass)
            PWL_LOG_INFO("Device cap info responsed");
        pthread_cond_signal(&g_caps_cond);
    } else {
        PWL_LOG_DEBUG("Device caps answer of an earlier check, ignored");
    }
    pthread_mutex_unlock(&g_caps_mutex);
}

static void pci_mbim_device_ready_cb() {
    PWL_LOG_DEBUG("== Ready CB ==");
    g_autoptr(MbimMessage) message = NULL;
    g_autoptr(GError) error = NULL;

    switch (g_mode) {
        case MODE_DEVICE_CAP:
            PWL_LOG_DEBUG("Mode: get device caps");
            message = mbim_message_device_caps_query_new(&error);
            mbim_device_command(g_pci_device, message, 10, NULL,
                               (GAsyncReadyCallback)device_caps_cb,
                               GUINT_TO_POINTER(g_caps_check_no));
            break;

        default:
            break;
    }
}

int check_module_info_v2() {
    int check_result;
    struct timespec deadline;
    g_mode = MODE_DEVICE_CAP;
    pthread_mutex_lock(&g_caps_mutex);
    g_caps_check_no++;
    g_caps_answered = FALSE;
    g_device_cap_check_pass = FALSE;
    pthread_mutex_unlock(&g_caps_mutex);
    if (RET_FAILED == pci_mbim_device_init(pci_mbim_device_ready_cb)) {
        PWL_LOG_ERR("Module cap info check fail!");
        pci_mbim_device_deinit();
        return RET_FAILED;
    }
    // Until the answer is there, PWL_CAPS_WAIT_SEC at most.
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += PWL_CAPS_WAIT_SEC;
    pthread_mutex_lock(&g_caps_mutex);
    while (!g_caps_answered) {
        if (pthread_cond_timedwait(&g_caps_cond, &g_caps_mutex, &deadline) == ETIMEDOUT)
            break;
    }
    if (!g_caps_answered)
        PWL_LOG_ERR("No device caps answer in %d s", PWL_CAPS_WAIT_SEC);
    g_caps_check_no++;   // an answer from here on is too late for this check
    pthread_mutex_unlock(&g_caps_mutex);
    // Check module cap info
    if (g_device_cap_check_pass) {
        PWL_LOG_DEBUG("Check module cap pass");
        check_result = RET_OK;
    } else {
        PWL_LOG_ERR("Check module cap fail");
        check_result = RET_FAILED;
    }
    pci_mbim_device_deinit();
    return check_result;
}

void send_message_queue(uint32_t cid) {
    pwl_mq_t mq;
    // Closed after the send; see send_message_reply() in common.c for what
    // leaking one descriptor per message costs.
    mq = pwl_mq_open(CID_DESTINATION(cid), 0);
    if (mq == (pwl_mq_t) -1) {
        PWL_LOG_ERR("mq_open %s failed: %s", CID_DESTINATION(cid), strerror(errno));
        return;
    }

    // message to be sent
    msg_buffer_t message;
    message.pwl_cid = cid;
    message.status = PWL_CID_STATUS_NONE;
    message.sender_id = PWL_MQ_ID_CORE;

    // msgsnd to send message
    if (pwl_mq_send(mq, &message, sizeof(message), 0) != 0)
        PWL_LOG_ERR("request cid %s not sent: %s", cid_name[cid], strerror(errno));
    pwl_mq_close(mq);
}

/*
 * ModemManager runs the FCC unlock hook once, with a budget of a few seconds,
 * and if it fails it parks the modem: disabled, low power, answering no AT --
 * and never tries again on its own. Right after an enumeration, above all the
 * first boot on new firmware, the module is not ready inside that budget, so a
 * good module ends up with no radio (WCL, 2026-09-23: after a successful flash
 * to 50.50 the modem sat parked for good).
 *
 * pwl_unlock leaves its verdict in FCC_UNLOCK_STATUS_FILE. When madpt reports
 * the module reachable -- so the AT channel is up now -- and the last verdict
 * was transient, and ModemManager shows the modem parked, ask it to enable
 * again: the hook runs a second time against a ready module. A real mismatch
 * is never retried, and a WWAN the user switched off (rfkill) is left alone.
 */
#define FCC_UNLOCK_STATUS_FILE  "/run/pwl/fcc-unlock.status"
#define MM_REENABLE_POLL_SEC    15    // how often the status file is looked at
#define MM_REENABLE_WAIT_SEC    30    // how long to give ModemManager after asking
#define MM_REENABLE_LIMIT       3     // asks per parked episode
#define MM_REENABLE_STALE_SEC   60    // a "running" older than this never finished
static int    g_mm_reenable_attempts = 0;
static time_t g_mm_reenable_last_ask = 0;
static char   g_mm_reenable_seen[64] = "";   // status file contents already acted on

static gboolean read_unlock_status(char *buf, size_t len) {
    FILE *fp = fopen(FCC_UNLOCK_STATUS_FILE, "r");
    if (fp == NULL)
        return FALSE;
    gboolean ok = (fscanf(fp, "%63s", buf) == 1);
    fclose(fp);
    return ok;
}

static gboolean wwan_soft_blocked(void) {
    for (int i = 0; i < 16; i++) {
        char path[64], val[16] = {0};
        FILE *fp;
        snprintf(path, sizeof path, "/sys/class/rfkill/rfkill%d/type", i);
        fp = fopen(path, "r");
        if (fp == NULL)
            continue;
        if (fgets(val, sizeof val, fp) == NULL) { fclose(fp); continue; }
        fclose(fp);
        if (strncmp(val, "wwan", 4) != 0)
            continue;
        snprintf(path, sizeof path, "/sys/class/rfkill/rfkill%d/soft", i);
        fp = fopen(path, "r");
        if (fp == NULL)
            continue;
        val[0] = 0;
        if (fgets(val, sizeof val, fp) && val[0] == '1') { fclose(fp); return TRUE; }
        fclose(fp);
    }
    return FALSE;
}

// disabled + low power is how ModemManager leaves a modem whose enable failed
static gboolean mm_modem_parked(void) {
    gboolean disabled = FALSE, low = FALSE;
    char line[256];
    FILE *fp = popen("mmcli -m any -K 2>/dev/null", "r");
    if (fp == NULL)
        return FALSE;
    while (fgets(line, sizeof line, fp)) {
        if (strstr(line, "modem.generic.state ") && strstr(line, "disabled"))
            disabled = TRUE;
        if (strstr(line, "modem.generic.power-state") && strstr(line, "low"))
            low = TRUE;
    }
    pclose(fp);
    return disabled && low;
}

// Periodic: the status file is cheap to read, mmcli is only run once it says
// the last hook run failed for a transient reason. Polling rather than being
// triggered by madpt, because after a flash the module can stay unopenable
// for our own daemons for minutes while ModemManager has already parked it
// (WCL 2026-09-23 14:05: madpt never got "opened", so a trigger tied to it
// never fired and the modem stayed parked).
static gboolean mm_reenable_poll(gpointer data) {
    char status[64] = {0};
    char stamp[64] = {0};
    FILE *fp = fopen(FCC_UNLOCK_STATUS_FILE, "r");
    if (fp == NULL)
        return G_SOURCE_CONTINUE;                     // hook never ran on this host
    if (fscanf(fp, "%63s %63s", status, stamp) < 1) { fclose(fp); return G_SOURCE_CONTINUE; }
    fclose(fp);

    char key[64];
    snprintf(key, sizeof key, "%s/%s", status, stamp);
    // Worth another hook run: the module could not be read or opened, it
    // refused the challenge (WCL 2026-09-23 15:33: a module ModemManager had
    // just parked answered the unlock with an error, and passed on the next
    // enumeration), a hook that passed yet ModemManager still parked the
    // modem, or a hook that never wrote its verdict (killed by the
    // dispatcher). A host/module mismatch is final and never retried.
    gboolean retryable = strcmp(status, "unreadable") == 0 || strcmp(status, "mbim") == 0 ||
                         strcmp(status, "challenge") == 0  || strcmp(status, "ok") == 0;
    if (strcmp(status, "running") == 0) {
        long started = atol(stamp);
        retryable = (started > 0 && time(NULL) - started > MM_REENABLE_STALE_SEC);
    }
    if (!retryable) {
        // a final verdict, or a hook still running: nothing to do, and a
        // new episode starts from zero attempts
        if (strcmp(key, g_mm_reenable_seen) != 0) { g_mm_reenable_attempts = 0; g_mm_reenable_last_ask = 0; }
        strncpy(g_mm_reenable_seen, key, sizeof g_mm_reenable_seen - 1);
        return G_SOURCE_CONTINUE;
    }
    if (time(NULL) - g_mm_reenable_last_ask < MM_REENABLE_WAIT_SEC)
        return G_SOURCE_CONTINUE;                     // gave ModemManager a chance already, wait for the outcome
    if (!mm_modem_parked())
        return G_SOURCE_CONTINUE;                     // ModemManager is still trying by itself; look again later
    if (wwan_soft_blocked()) {
        if (strcmp(key, g_mm_reenable_seen) != 0)
            PWL_LOG_DEBUG("FCC unlock was aborted (%s) but WWAN is rfkill-blocked; leaving the modem alone", status);
        strncpy(g_mm_reenable_seen, key, sizeof g_mm_reenable_seen - 1);
        return G_SOURCE_CONTINUE;
    }
    if (g_mm_reenable_attempts >= MM_REENABLE_LIMIT) {
        if (strcmp(key, g_mm_reenable_seen) != 0)
            PWL_LOG_ERR("FCC unlock still not done after %d re-enables; giving up until the next enumeration", MM_REENABLE_LIMIT);
        strncpy(g_mm_reenable_seen, key, sizeof g_mm_reenable_seen - 1);
        return G_SOURCE_CONTINUE;
    }
    g_mm_reenable_attempts++;
    g_mm_reenable_last_ask = time(NULL);
    strncpy(g_mm_reenable_seen, key, sizeof g_mm_reenable_seen - 1);
    PWL_LOG_INFO("FCC unlock did not stick (%s) and ModemManager parked the modem; asking it to enable again (%d/%d)",
                 status, g_mm_reenable_attempts, MM_REENABLE_LIMIT);
    fp = popen("mmcli -m any -e 2>&1", "r");
    if (fp) {
        char line[256];
        while (fgets(line, sizeof line, fp)) { line[strcspn(line, "\n")] = 0; PWL_LOG_DEBUG("  mmcli: %s", line); }
        pclose(fp);
    }
    return G_SOURCE_CONTINUE;
}

static void start_mm_reenable_poll(void) {
    if (pwl_get_device_type() != PWL_DEVICE_TYPE_USB)
        return;
    g_timeout_add_seconds(MM_REENABLE_POLL_SEC, mm_reenable_poll, NULL);
}

static gboolean madpt_ready_method(pwlCore     *object,
                           GDBusMethodInvocation *invocation) {

    PWL_LOG_DEBUG("Madpt ready, send signal to get FW version!");
    pwl_core_emit_get_fw_version_signal(gp_skeleton);
    pwl_core_complete_madpt_ready_method(object, invocation);
    return TRUE;

}

// The PCIe monitor thread wakes 60 s after start and takes a fastboot port
// for a module stuck in fastboot (a bootup failure). When pwl_core itself
// has already told fwupdate to update on this boot (madpt came up, the
// versions were read, NoticeModuleRecoveryFinish went out), that port is
// fwupdate's own flash: counting it reached MAX_BOOTUP_FAILURE (then 1) at once,
// so the next genuine failure went idle without recovery, and pref and
// fwupdate were told to start over on top of the running flash (ZM16 L5-2,
// 2026-10-27 11:44). The flag is set when the signal goes out and cleared
// when fwupdate reports its flash done; a stale flag is ignored after
// FW_FLOW_STALE_SEC.
#define FW_FLOW_STALE_SEC 1800
static gboolean g_fw_flow_started = FALSE;
static time_t g_fw_flow_started_at = 0;
static void fw_flow_mark_started(void) { g_fw_flow_started = TRUE; g_fw_flow_started_at = time(NULL); }
static void fw_flow_clear(void) { g_fw_flow_started = FALSE; }
static gboolean fw_flow_in_progress(void) {
    return g_fw_flow_started && (time(NULL) - g_fw_flow_started_at) < FW_FLOW_STALE_SEC;
}

static gboolean request_update_fw_version(pwlCore     *object,
                           GDBusMethodInvocation *invocation) {

    PWL_LOG_DEBUG("Received request, send signal to get FW version!");
    fw_flow_clear();   // fwupdate asks for this once its flash is done
    pwl_core_emit_get_fw_version_signal(gp_skeleton);
    pwl_core_complete_request_update_fw_version_method(object, invocation);
    return TRUE;
}

/*
 * "Refresh the versions, then check for an update" used to be two signals
 * sent back to back: GetFwVersionSignal to pref and NoticeModuleRecoveryFinish
 * to fwupdate. fwupdate then slept ten seconds and hoped pref was done. After
 * a SIM swap ModemManager re-probes the modem and pref can take 40 s to get an
 * answer, so fwupdate checked against the old carrier and an empty version
 * and recorded "no update needed" (ZM16, 2026-09-21).
 *
 * Now the second signal waits for pref: pref reports FwVersionUpdatedMethod
 * when its query is over, and only then does fwupdate get told. A timer
 * covers a pref that never answers, so the worst case is the old behaviour.
 */
#define FW_VERSION_WAIT_SEC 180
static gint g_pending_recovery_type = -1;
static guint g_pending_recovery_timer = 0;

static gboolean pending_recovery_timeout(gpointer data) {
    g_pending_recovery_timer = 0;
    if (g_pending_recovery_type >= 0) {
        PWL_LOG_ERR("pref did not report the fw version within %d s, notifying fwupdate anyway", FW_VERSION_WAIT_SEC);
        gint type = g_pending_recovery_type;
        g_pending_recovery_type = -1;
        fw_flow_mark_started();
        pwl_core_emit_notice_module_recovery_finish(gp_skeleton, type);
    }
    return G_SOURCE_REMOVE;
}

// Flash data for a recovery: the folders an update unpacked, or the .flz
// files the firmware package ships. fwupdate unpacks the flz files itself
// when the folders are gone (a pwl-firmware reinstall removes
// /opt/pwl/firmware first), so a module stuck in fastboot can still be
// recovered (2026-11-02).
static gboolean flash_data_available(void) {
    return access(UPDATE_FW_FOLDER_FILE, F_OK) == 0 ||
           access(UPDATE_DEV_FOLDER_FILE, F_OK) == 0 ||
           access(UPDATE_FW_FLZ_FILE, F_OK) == 0 ||
           access(UPDATE_DEV_FLZ_FILE, F_OK) == 0;
}

static void refresh_versions_then_notify(gint type) {
    if (g_pending_recovery_timer != 0) {
        g_source_remove(g_pending_recovery_timer);
        g_pending_recovery_timer = 0;
    }
    g_pending_recovery_type = type;
    pwl_core_emit_get_fw_version_signal(gp_skeleton);
    g_pending_recovery_timer = g_timeout_add_seconds(FW_VERSION_WAIT_SEC, pending_recovery_timeout, NULL);
}

static gboolean fw_version_updated_method(pwlCore     *object,
                           GDBusMethodInvocation *invocation) {

    pwl_core_complete_fw_version_updated_method(object, invocation);
    if (g_pending_recovery_type < 0) {
        // A refresh nobody was waiting on (e.g. after a successful flash).
        return TRUE;
    }
    PWL_LOG_DEBUG("pref reported fw version updated, notify fwupdate to check for update");
    if (g_pending_recovery_timer != 0) {
        g_source_remove(g_pending_recovery_timer);
        g_pending_recovery_timer = 0;
    }
    gint type = g_pending_recovery_type;
    g_pending_recovery_type = -1;
    fw_flow_mark_started();
    pwl_core_emit_notice_module_recovery_finish(gp_skeleton, type);
    return TRUE;
}

static gboolean request_fw_update_check(pwlCore     *object,
                           GDBusMethodInvocation *invocation) {

    PWL_LOG_DEBUG("Received request, send signal do fw update check");
    if (!gb_recoverying) {
        refresh_versions_then_notify(PCIE_UPDATE_BASE_FLZ);
    } else {
        PWL_LOG_DEBUG("Recovery under going, skip fw update check request");
    }
    pwl_core_complete_request_fw_update_check_method(object, invocation);
    return TRUE;
}

static gboolean ready_to_fcc_unlock_method(pwlCore     *object,
                           GDBusMethodInvocation *invocation) {

    PWL_LOG_DEBUG("FW update done, ready to fcc unlock");

    pwl_core_complete_ready_to_fcc_unlock_method(object, invocation);
    return TRUE;

}

// Relay dialog content from the other PWL daemons (e.g. pwl-fwupdate) to the
// per-user pwl-dialog agent, which renders it inside the user session.
static gboolean notify_dialog_method(pwlCore     *object,
                           GDBusMethodInvocation *invocation,
                           const gchar *dialog_type,
                           const gchar *message,
                           gint         percent) {
    pwl_core_emit_notify_dialog_signal(gp_skeleton, dialog_type, message, percent);
    pwl_core_complete_notify_dialog_method(object, invocation);
    return TRUE;
}

static gboolean gpio_reset_method(pwlCore     *object,
                           GDBusMethodInvocation *invocation) {
    get_fw_update_status_value(DO_HW_RESET_COUNT, &g_do_hw_reset_count);
    if (g_do_hw_reset_count <= HW_RESET_RETRY_TH) {
        g_do_hw_reset_count++;
        set_fw_update_status_value(DO_HW_RESET_COUNT, g_do_hw_reset_count);
        hw_reset();
    } else {
        PWL_LOG_ERR("Reached HW reset retry limit!!! (%d,%d)", g_fw_update_retry_count, g_do_hw_reset_count);
    }
    pwl_core_complete_gpio_reset_method(object, invocation);
    return TRUE;
}

//static gboolean request_retry_fw_update_method(pwlCore     *object,
//                           GDBusMethodInvocation *invocation) {
//    // Check fw update retry count
//    if (g_fw_update_retry_count <= FW_UPDATE_RETRY_TH) {
//        PWL_LOG_DEBUG("Send retry fw update request signal.");
//        g_fw_update_retry_count++;
//        set_fw_update_status_value(FW_UPDATE_RETRY_COUNT, g_fw_update_retry_count);
//        set_fw_update_status_value(NEED_RETRY_FW_UPDATE, 0);
//        pwl_core_emit_request_retry_fw_update_signal(gp_skeleton);
//    } else {
//        PWL_LOG_ERR("Reach fw update retry limit (3 times), abort update!");
//    }
//    return TRUE;
//}

int show_gpio_reset_failed() {
    // The dialog is rendered by the per-user pwl-dialog agent listening for
    // NotifyDialogSignal; a root daemon must not reach into user sessions.
    if (gp_skeleton == NULL) {
        PWL_LOG_ERR("skeleton not ready, can't notify reset failed dialog");
        return -1;
    }
    pwl_core_emit_notify_dialog_signal(gp_skeleton, "error", "Reset failed.", 0);
    return 0;
}

static gboolean hw_reset() {
    PWL_LOG_DEBUG("!!=== Do GPIO reset ===!!");
    int ret = 0;
    FILE *fp = NULL;
    char system_cmd[128];
    char SKU_id[16];
    int search_array_len = sizeof(g_skuid_to_gpio) / sizeof(s_skuid_to_gpio);
    int i = 0;
    int gpio;

    // Check gpio export exist
    if(0 == access("/sys/class/gpio/export", F_OK)) {
        PWL_LOG_DEBUG("/sys/class/gpio/export exists");
    } else {
        PWL_LOG_DEBUG("/sys/class/gpio/export does not exist");
        return -1;
    }

    // Get SKU ID (sysfs DMI node is world-readable; dmidecode needs root)
    fp = fopen("/sys/class/dmi/id/product_sku", "r");
    if (fp == NULL) {
        PWL_LOG_ERR("[GPIO] gpio reset read product_sku error");
        return -1;
    }

    while (fgets(SKU_id, sizeof(SKU_id), fp) != NULL) {
        SKU_id[strcspn(SKU_id, "\n")] = 0;
        PWL_LOG_DEBUG("[GPIO] gpio reset SKU_id: %s", SKU_id);
    }
    fclose(fp);
    fp = NULL;

    for (i = 0; i < search_array_len; ++i){
        if(strstr(SKU_id, g_skuid_to_gpio[i].skuid) == NULL){
            continue;
        }else{
            gpio = g_skuid_to_gpio[i].gpio;
            break;
        }
    }

    if(i == search_array_len){
        PWL_LOG_ERR("[GPIO] gpio reset don't find skuid form table");
        return -1;
    }

    if (gpio == -1) {
        PWL_LOG_ERR("[GPIO] GPIO not support yet, abort!");
        show_gpio_reset_failed();
        return -1;
    }

    // Disable gpio
    if (set_gpio_status(0, gpio) != 0) {
        PWL_LOG_ERR("[GPIO] Disable GPIO error");
        return -1;
    }
    sleep(1);

    // Enable gpio
    if (set_gpio_status(1, gpio) != 0) {
        PWL_LOG_ERR("[GPIO] Enable GPIO error");
        return -1;
    }

    // restart madpt for module port init
    sleep(5);
    send_message_queue(PWL_CID_MADPT_RESTART);

    return TRUE;
}

int set_gpio_status(int enable, int gpio) {
    FILE *fp = NULL;
    char gpio_cmd[64] = {0};

    if (enable == 1 || enable == 0) {
        sprintf(gpio_cmd, "echo %d > /sys/class/gpio/gpio%d/value", enable, gpio);
    } else {
        PWL_LOG_ERR("gpio incorrect value %d", enable);
        return -1;
    }

    if (DEBUG) PWL_LOG_DEBUG("[GPIO] gpio_cmd: %s", gpio_cmd);
    fp = popen(gpio_cmd, "w");
    if (fp == NULL) {
        PWL_LOG_DEBUG("gpio cmd error");
        return -1;
    }

    pclose(fp);
    fp = NULL;
    return 0;
}

int gpio_init() {
    FILE *fp = NULL;
    char system_cmd[64] = {0};
    char SKU_id[16];
    char gpio_path[64] = {0};
    int search_array_len = sizeof(g_skuid_to_gpio) / sizeof(s_skuid_to_gpio);
    int i, gpio = -1;
    int ret = -1;

    // Check gpio export exist
    if (0 == access("/sys/class/gpio/export", F_OK)) {
        PWL_LOG_ERR("/sys/class/gpio/export exists");
    } else {
        PWL_LOG_ERR("/sys/class/gpio/export does not exist");
        return -1;
    }

    // Get SKU ID (sysfs DMI node is world-readable; dmidecode needs root)
    fp = fopen("/sys/class/dmi/id/product_sku", "r");
    if (fp == NULL) {
        PWL_LOG_ERR("[GPIO] gpio init read product_sku error");
        return -1;
    }

    while (fgets(SKU_id, sizeof(SKU_id), fp) != NULL) {
        SKU_id[strcspn(SKU_id, "\n")] = 0;
        PWL_LOG_DEBUG("[GPIO] gpio init SKU_id: %s", SKU_id);
    }
    fclose(fp);
    fp = NULL;

    for (i = 0; i < search_array_len; ++i) {
        if (strstr(SKU_id, g_skuid_to_gpio[i].skuid) == NULL) {
            continue;
        } else {
            gpio = g_skuid_to_gpio[i].gpio;
            break;
        }
    }

    if (i == search_array_len) {
        PWL_LOG_ERR("[GPIO] gpio init don't find skuid form table");
        return -1;
    }

    if (gpio == -1) {
        PWL_LOG_ERR("[GPIO] gpio not support yet, abort!");
        return -1;
    }

    if (DEBUG) PWL_LOG_DEBUG("[GPIO] SKU ID: %s, GPIO: %d", SKU_id, gpio);

    // Export gpio and enable
    memset(gpio_path, 0, sizeof(gpio_path));
    sprintf(gpio_path, "/sys/class/gpio/gpio%d", gpio);

    if (0 == access(gpio_path, F_OK)) {
        PWL_LOG_DEBUG("[GPIO] GPIO already export, continue init process.");
    } else {
        PWL_LOG_DEBUG("[GPIO] GPIO not export yet, start export %d", gpio);
        sprintf(system_cmd, "echo %d > /sys/class/gpio/export", gpio);
        fp = popen(system_cmd, "w");
        if (fp == NULL) {
            PWL_LOG_ERR("[GPIO] gpio init system_cmd gpio export error");
            return -1;
        }
        pclose(fp);
        fp = NULL;
    }

    sprintf(system_cmd, "echo out > /sys/class/gpio/gpio%d/direction", gpio);
    if (DEBUG) PWL_LOG_DEBUG("[GPIO] system_cmd: %s", system_cmd);
    fp = popen(system_cmd, "w");
    if (fp == NULL) {
        PWL_LOG_ERR("[GPIO] gpio init system_cmd set gpio direction error");
        return -1;
    }
    pclose(fp);
    fp = NULL;

    // Enable GPIO
    if (set_gpio_status(1, gpio) != 0) {
        PWL_LOG_ERR("[GPIO] gpio init system_cmd gpio value error");
        return -1;
    }
    return 0;
}

static void bus_acquired_hdl(GDBusConnection *connection,
                             const gchar     *bus_name,
                             gpointer         user_data) {
    g_autoptr(GError) pError = NULL;

    /** Second step: Try to get a connection to the given bus. */
    gp_skeleton = pwl_core_skeleton_new();

    /** Third step: Attach to dbus signals. */
    (void) g_signal_connect(gp_skeleton, "handle-madpt-ready-method", G_CALLBACK(madpt_ready_method), NULL);
    (void) g_signal_connect(gp_skeleton, "handle-request-update-fw-version-method", G_CALLBACK(request_update_fw_version), NULL);
    (void) g_signal_connect(gp_skeleton, "handle-request-fw-update-check-method", G_CALLBACK(request_fw_update_check), NULL);
    (void) g_signal_connect(gp_skeleton, "handle-fw-version-updated-method", G_CALLBACK(fw_version_updated_method), NULL);
    (void) g_signal_connect(gp_skeleton, "handle-ready-to-fcc-unlock-method", G_CALLBACK(ready_to_fcc_unlock_method), NULL);
    (void) g_signal_connect(gp_skeleton, "handle-gpio-reset-method", G_CALLBACK(gpio_reset_method), NULL);
    (void) g_signal_connect(gp_skeleton, "handle-notify-dialog-method", G_CALLBACK(notify_dialog_method), NULL);
    //(void) g_signal_connect(gp_skeleton, "handle-request-retry-fw-update-method", G_CALLBACK(request_retry_fw_update_method), NULL);

    /** Fourth step: Export interface skeleton. */
    (void) g_dbus_interface_skeleton_export(G_DBUS_INTERFACE_SKELETON(gp_skeleton),
                                            connection,
                                            PWL_GDBUS_OBJ_PATH,
                                            &pError);
    if(pError != NULL) {
        PWL_LOG_ERR("Failed to export object. Reason: %s.", pError->message);
        g_main_loop_quit(gp_loop);
        return;
    }
}

static void name_acquired_hdl(GDBusConnection *connection,
                              const gchar     *bus_name,
                              gpointer         user_data) {
    PWL_LOG_INFO("Acquired bus name: %s", PWL_GDBUS_NAME);
}

static void name_lost_hdl(GDBusConnection *connection,
                          const gchar     *bus_name,
                          gpointer         user_data) {
    if(connection == NULL) {
        PWL_LOG_ERR("Failed to connect to dbus");
    } else {
        PWL_LOG_ERR("Failed to obtain bus name %s", PWL_GDBUS_NAME);
    }

    g_main_loop_quit(gp_loop);
}

/*
 * Is this INITIALIZED a SIM insert? The module sends INITIALIZED whenever
 * the SIM finishes init: on a real insert, but also when the module comes
 * back (after a flash, CXP reboot, recovery, resume) and at host boot, if
 * the SIM is not ready yet when the MBIM port is opened. Those look the same
 * (NOT_INITIALIZED -> INITIALIZED). A real insert is the only one where the
 * module said SIM_NOT_INSERTED first, so the card state seen last decides:
 *   ABSENT  -> INITIALIZED: insert.
 *   UNKNOWN -> INITIALIZED: the first card seen since host boot counts once
 *                           (boot with a card in); after that it is the
 *                           module coming back, not an insert, unless the
 *                           card's ICCID differs from the one seen last
 *                           (a card swapped while the module was away).
 *   PRESENT -> INITIALIZED: not an insert.
 * A PRESENT state becomes UNKNOWN after each MBIM open and is asked for at
 * once, so a card pulled while the module was away is seen as ABSENT; an
 * ABSENT state stays, so a card put in while it was away is an insert. The "Sim eject"
 * pwl_core sends when the port goes away is not the module's word on the
 * card and leaves the state UNKNOWN. ZM16 0E1C, 2026-11-12.
 *
 * An insert leaves a mark for whoever acts on it (both modules, 2026-11-13):
 *   ZM16: Sim_insert_pending in fw_update_status, which gives a machine
 *         blocked by failed flashes one more update check (pwl_fwupdate
 *         reads and clears it).
 *   ZXL2: SIM_INSERT_MARKER_FILE; pwl-pref runs its carrier check only when
 *         the file is there, and removes it.
 */
typedef enum {
    CARD_UNKNOWN,
    CARD_ABSENT,
    CARD_PRESENT,
} card_state_t;
static card_state_t g_card_state = CARD_UNKNOWN;

// Gone at host boot (/run is tmpfs), kept across pwl_core restarts. Holds
// two lines: a SHA-256 of the ICCID and a SHA-256 of the IMSI of the card
// seen last (never the numbers themselves); a line is empty while that
// number was not reported. Both are kept because test SIMs can share an
// ICCID (the Telstra and SoftBank test cards do) and differ in the IMSI.
#define CARD_SEEN_SINCE_BOOT_FILE "/run/pwl/card-seen-since-boot"

// Also kept in the process: if the file cannot be written, every later
// return of the module would look like the first card of this boot, and
// that counts as a SIM insert (the update check then runs again each time).
static gboolean g_card_seen_in_process = FALSE;

static gboolean card_seen_since_boot(void) {
    return g_card_seen_in_process ||
           g_file_test(CARD_SEEN_SINCE_BOOT_FILE, G_FILE_TEST_EXISTS);
}

// What the module gives for the ICCID and the IMSI is only used when it
// looks like one: while ModemManager holds the module the answer can be
// empty or a stray byte (an IMSI of "\x04" after a pwl_core restart,
// test-9 ZXL2, 2026-11-16), and hashing that would make the next real
// answer look like another card.
static gboolean id_looks_valid(const char *id, size_t min_len, size_t max_len,
                               const char *chars) {
    if (id == NULL)
        return FALSE;
    size_t n = strlen(id);
    return n >= min_len && n <= max_len && strspn(id, chars) == n;
}

static const char *valid_iccid(const char *iccid) {
    return id_looks_valid(iccid, 18, 22, "0123456789Ff") ? iccid : NULL;
}

static const char *valid_imsi(const char *imsi) {
    return id_looks_valid(imsi, 6, 15, "0123456789") ? imsi : NULL;
}

// A SHA-256 of an ICCID or IMSI in hex, or NULL when id is empty. Caller frees.
static gchar *id_hash(const char *id) {
    if (id == NULL || *id == '\0')
        return NULL;
    return g_compute_checksum_for_string(G_CHECKSUM_SHA256, id, -1);
}

static gboolean is_sha256_hex(const char *s) {
    return strlen(s) == 64 && strspn(s, "0123456789abcdef") == 64;
}

// The ICCID and IMSI hashes recorded last; each NULL when not recorded.
// Anything but a SHA-256 in hex (an empty line, or what an earlier build
// wrote) counts as no record. Caller frees both.
static void card_seen_hashes(gchar **iccid_hash, gchar **imsi_hash) {
    *iccid_hash = NULL;
    *imsi_hash = NULL;
    g_autofree gchar *s = NULL;
    if (!g_file_get_contents(CARD_SEEN_SINCE_BOOT_FILE, &s, NULL, NULL))
        return;
    g_auto(GStrv) lines = g_strsplit(s, "\n", 3);
    if (lines[0] == NULL)
        return;
    if (is_sha256_hex(g_strstrip(lines[0])))
        *iccid_hash = g_strdup(lines[0]);
    if (lines[1] != NULL && is_sha256_hex(g_strstrip(lines[1])))
        *imsi_hash = g_strdup(lines[1]);
}

// Records that a card state was seen since host boot, and the card's ICCID
// and IMSI hashes. A number the module did not give keeps its earlier
// hash, except the IMSI of a card whose ICCID changed.
static void mark_card_seen_since_boot(const char *iccid, const char *imsi) {
    g_autofree gchar *iccid_h = id_hash(iccid);
    g_autofree gchar *imsi_h = id_hash(imsi);
    if (iccid_h == NULL && imsi_h == NULL && card_seen_since_boot())
        return;
    g_card_seen_in_process = TRUE;
    g_autofree gchar *old_iccid_h = NULL;
    g_autofree gchar *old_imsi_h = NULL;
    card_seen_hashes(&old_iccid_h, &old_imsi_h);
    gboolean new_card = (iccid_h != NULL && old_iccid_h != NULL &&
                         strcmp(iccid_h, old_iccid_h) != 0);
    const char *keep_iccid = iccid_h ? iccid_h : old_iccid_h;
    const char *keep_imsi = imsi_h ? imsi_h : (new_card ? NULL : old_imsi_h);
    g_autofree gchar *content = g_strdup_printf("%s\n%s\n", keep_iccid ? keep_iccid : "",
                                                keep_imsi ? keep_imsi : "");
    g_mkdir_with_parents("/run/pwl", 0755);
    // 0600 as well, though only hashes are kept.
    if (!g_file_set_contents_full(CARD_SEEN_SINCE_BOOT_FILE, content, -1,
                                  G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL))
        PWL_LOG_ERR("Can't write %s", CARD_SEEN_SINCE_BOOT_FILE);
}

// The last 4 digits of an ICCID or IMSI, enough to tell cards apart in a log.
static const char *id_tail(const char *id) {
    size_t n = id ? strlen(id) : 0;
    return n == 0 ? "?" : (n > 4 ? id + n - 4 : id);
}

// Returns TRUE when ready_state is a SIM insert by the rules above. iccid
// and imsi are the card's ICCID and IMSI from the same message, or NULL.
static gboolean track_card_state(MbimSubscriberReadyState ready_state, const char *iccid,
                                 const char *imsi, const char *from) {
    card_state_t prev = g_card_state;
    gboolean insert = FALSE;
    gboolean other_card = FALSE;

    iccid = valid_iccid(iccid);
    imsi = valid_imsi(imsi);

    switch (ready_state) {
    case MBIM_SUBSCRIBER_READY_STATE_SIM_NOT_INSERTED:
        g_card_state = CARD_ABSENT;
        mark_card_seen_since_boot(NULL, NULL);
        break;
    case MBIM_SUBSCRIBER_READY_STATE_INITIALIZED:
        if (prev == CARD_ABSENT) {
            insert = TRUE;
        } else if (prev == CARD_UNKNOWN) {
            if (!card_seen_since_boot()) {
                insert = TRUE;
            } else {
                // Swapped while the module was away: no SIM_NOT_INSERTED
                // was seen, only the card tells. Another ICCID or another
                // IMSI is another card; a number not given is not compared.
                g_autofree gchar *last_iccid_h = NULL;
                g_autofree gchar *last_imsi_h = NULL;
                card_seen_hashes(&last_iccid_h, &last_imsi_h);
                g_autofree gchar *iccid_h = id_hash(iccid);
                g_autofree gchar *imsi_h = id_hash(imsi);
                if ((iccid_h && last_iccid_h && strcmp(iccid_h, last_iccid_h) != 0) ||
                    (imsi_h && last_imsi_h && strcmp(imsi_h, last_imsi_h) != 0))
                    insert = other_card = TRUE;
            }
        }
        g_card_state = CARD_PRESENT;
        mark_card_seen_since_boot(iccid, imsi);
        break;
    default:
        // NOT_INITIALIZED comes both on an insert and when the module comes
        // back; the others do not say whether a card went in.
        return FALSE;
    }

    if (prev != g_card_state || insert)
        PWL_LOG_INFO("SIM card %s -> %s (%s, ICCID ...%s, IMSI ...%s)%s",
                     prev == CARD_ABSENT ? "absent" : prev == CARD_PRESENT ? "present" : "unknown",
                     g_card_state == CARD_ABSENT ? "absent" : "present", from,
                     id_tail(iccid), id_tail(imsi),
                     !insert ? "" : other_card ? ": SIM insert (another card)" : ": SIM insert");
    if (insert) {
        if (pwl_get_device_type() == PWL_DEVICE_TYPE_PCIE) {
            set_fw_update_status_value(SIM_INSERT_PENDING, 1);
        } else {
            g_mkdir_with_parents("/run/pwl", 0755);
            if (!g_file_set_contents(SIM_INSERT_MARKER_FILE, "1\n", -1, NULL))
                PWL_LOG_ERR("Can't write %s", SIM_INSERT_MARKER_FILE);
        }
    }
    return insert;
}

static void subscriber_ready_status_query_cb(MbimDevice *dev, GAsyncResult *res, gpointer user_data) {
    g_autoptr(GError) error = NULL;
    g_autoptr(MbimMessage) response = NULL;
    MbimSubscriberReadyState ready_state;
    g_autofree gchar *iccid = NULL;
    g_autofree gchar *imsi = NULL;
    gboolean success;

    response = mbim_device_command_finish(dev, res, &error);
    if (!response ||
        !mbim_message_response_get_result(response, MBIM_MESSAGE_TYPE_COMMAND_DONE, &error)) {
        PWL_LOG_ERR("SIM state query failed: %s", error ? error->message : "no response");
        return;
    }

    // Right after the module comes back it may still answer in the MBIMEx
    // v1 layout while the device says v3 (seen on ZM16 0E1C: "76 < 80"), so
    // the other layout is tried when the expected one does not parse.
    gboolean v3 = mbim_device_check_ms_mbimex_version(dev, 3, 0);
    for (int i = 0; i < 2; i++, v3 = !v3) {
        g_clear_error(&error);
        g_clear_pointer(&iccid, g_free);
        g_clear_pointer(&imsi, g_free);
        if (v3)
            success = mbim_message_ms_basic_connect_v3_subscriber_ready_status_response_parse(
                      response, &ready_state, NULL, &imsi, &iccid, NULL, NULL, NULL, &error);
        else
            success = mbim_message_subscriber_ready_status_response_parse(
                      response, &ready_state, &imsi, &iccid, NULL, NULL, NULL, &error);
        if (success)
            break;
    }
    if (!success) {
        PWL_LOG_ERR("SIM state query parse failed: %s", error ? error->message : "");
        return;
    }

    PWL_LOG_DEBUG("SIM state query: %s", mbim_subscriber_ready_state_get_string(ready_state));
    // An insert found by the query goes out like the module's own
    // INITIALIZED would; anything else is not sent, so a query alone never
    // starts an update check.
    if (track_card_state(ready_state, iccid, imsi, "query"))
        pwl_core_emit_subscriber_ready_state_change(gp_skeleton, PWL_SIM_STATE_INITIALIZED);
}

static void query_card_state(MbimDevice *dev) {
    g_autoptr(MbimMessage) message = mbim_message_subscriber_ready_status_query_new(NULL);
    mbim_device_command(dev, message, 10, NULL,
                        (GAsyncReadyCallback) subscriber_ready_status_query_cb, NULL);
}

static void subscriber_ready_status_update(MbimDevice *dev, MbimMessage *message) {
    MbimSubscriberReadyState ready_state;
    g_autofree gchar *iccid = NULL;
    g_autofree gchar *imsi = NULL;
    gboolean success = FALSE;

    // Like the query answer: right after the module comes back it may send
    // the v1 layout while the device says v3, so the other layout is tried
    // when the expected one does not parse.
    gboolean v3 = mbim_device_check_ms_mbimex_version(dev, 3, 0);
    for (int i = 0; i < 2 && !success; i++, v3 = !v3) {
        g_clear_pointer(&iccid, g_free);
        g_clear_pointer(&imsi, g_free);
        if (v3)
            success = mbim_message_ms_basic_connect_v3_subscriber_ready_status_notification_parse(
                      message, &ready_state, NULL, &imsi, &iccid, NULL, NULL, NULL, NULL);
        else
            success = mbim_message_subscriber_ready_status_notification_parse(
                      message, &ready_state, &imsi, &iccid, NULL, NULL, NULL, NULL);
    }
    if (!success) {
        PWL_LOG_ERR("SIM state notification parse failed");
        return;
    }

    pwl_sim_state_t state = PWL_SIM_STATE_UNKNOWN;

    switch (ready_state) {
    case MBIM_SUBSCRIBER_READY_STATE_NOT_INITIALIZED:
        PWL_LOG_DEBUG("MBIM_SUBSCRIBER_READY_STATE_NOT_INITIALIZED");
        break;
    case MBIM_SUBSCRIBER_READY_STATE_INITIALIZED:
        state = PWL_SIM_STATE_INITIALIZED;
        PWL_LOG_DEBUG("MBIM_SUBSCRIBER_READY_STATE_INITIALIZED");
        break;
    case MBIM_SUBSCRIBER_READY_STATE_SIM_NOT_INSERTED:
        state = PWL_SIM_STATE_NOT_INSERTED;
        PWL_LOG_DEBUG("MBIM_SUBSCRIBER_READY_STATE_SIM_NOT_INSERTED");
        break;
    case MBIM_SUBSCRIBER_READY_STATE_BAD_SIM:
        PWL_LOG_DEBUG("MBIM_SUBSCRIBER_READY_STATE_BAD_SIM");
        break;
    case MBIM_SUBSCRIBER_READY_STATE_FAILURE:
        PWL_LOG_DEBUG("MBIM_SUBSCRIBER_READY_STATE_FAILURE");
        break;
    case MBIM_SUBSCRIBER_READY_STATE_NOT_ACTIVATED:
        PWL_LOG_DEBUG("MBIM_SUBSCRIBER_READY_STATE_NOT_ACTIVATED");
        break;
    case MBIM_SUBSCRIBER_READY_STATE_DEVICE_LOCKED:
        PWL_LOG_DEBUG("MBIM_SUBSCRIBER_READY_STATE_DEVICE_LOCKED");
        break;
    case MBIM_SUBSCRIBER_READY_STATE_NO_ESIM_PROFILE:
        PWL_LOG_DEBUG("MBIM_SUBSCRIBER_READY_STATE_NO_ESIM_PROFILE");
        break;
    default:
        PWL_LOG_ERR("ready state unknown");
        break;
    }

    track_card_state(ready_state, iccid, imsi, "module");
    pwl_core_emit_subscriber_ready_state_change(gp_skeleton, state);
}

static void register_state_update(MbimDevice *dev, MbimMessage *message) {
    MbimRegisterState register_state = MBIM_REGISTER_STATE_UNKNOWN;
    g_autofree gchar *provider_id = NULL;
    g_autofree gchar *provider_name = NULL;
    gboolean success = FALSE;

    gboolean status_indicate_b = (mbim_message_get_message_type(message) == MBIM_MESSAGE_TYPE_INDICATE_STATUS);

    if (mbim_device_check_ms_mbimex_version(dev, 2, 0)) {
        if (status_indicate_b) {
            success = mbim_message_ms_basic_connect_v2_register_state_notification_parse(
                      message, NULL, &register_state, NULL, NULL, NULL, &provider_id,
                      &provider_name, NULL, NULL, NULL, NULL);
            if (!success) return;
        } else {
            success = mbim_message_ms_basic_connect_v2_register_state_response_parse(
                      message, NULL, &register_state, NULL, NULL,  NULL,  &provider_id,
                      &provider_name, NULL, NULL, NULL, NULL);
            if (!success) return;
        }
    } else {
        if (status_indicate_b) {
            success = mbim_message_register_state_notification_parse(message,
                      NULL,  &register_state, NULL, NULL, NULL, &provider_id,
                      &provider_name, NULL, NULL, NULL);
            if (!success) return;
        } else {
            success = mbim_message_register_state_response_parse(message, NULL,
                      &register_state, NULL, NULL, NULL, &provider_id,
                      &provider_name, NULL, NULL, NULL);
            if (!success) return;
        }
    }

    if (DEBUG) PWL_LOG_DEBUG("register state update %s %s %s",
                              mbim_register_state_get_string(register_state),
                              provider_id, provider_name);
}

static void basic_connect_cb(MbimDevice *dev, MbimMessage *message) {
    switch (mbim_message_indicate_status_get_cid(message)) {
        case MBIM_CID_BASIC_CONNECT_SIGNAL_STATE:
            if (DEBUG) PWL_LOG_DEBUG("MBIM_CID_BASIC_CONNECT_SIGNAL_STATE");
            break;
        case MBIM_CID_BASIC_CONNECT_REGISTER_STATE:
            if (DEBUG) PWL_LOG_DEBUG("MBIM_CID_BASIC_CONNECT_REGISTER_STATE");
            if (DEBUG) register_state_update(dev, message);
            break;
        case MBIM_CID_BASIC_CONNECT_CONNECT:
            if (DEBUG) PWL_LOG_DEBUG("MBIM_CID_BASIC_CONNECT_CONNECT");
            break;
        case MBIM_CID_BASIC_CONNECT_SUBSCRIBER_READY_STATUS:
            if (DEBUG) PWL_LOG_DEBUG("MBIM_CID_BASIC_CONNECT_SUBSCRIBER_READY_STATUS");
            subscriber_ready_status_update(dev, message);
            break;
        case MBIM_CID_BASIC_CONNECT_PACKET_SERVICE:
            if (DEBUG) PWL_LOG_DEBUG("MBIM_CID_BASIC_CONNECT_PACKET_SERVICE");
            break;
        case MBIM_CID_BASIC_CONNECT_PROVISIONED_CONTEXTS:
            if (DEBUG) PWL_LOG_DEBUG("MBIM_CID_BASIC_CONNECT_PROVISIONED_CONTEXTS");
        case MBIM_CID_BASIC_CONNECT_IP_CONFIGURATION:
            if (DEBUG) PWL_LOG_DEBUG("MBIM_CID_BASIC_CONNECT_IP_CONFIGURATION");
        default:
            if (DEBUG) PWL_LOG_ERR("basic connect indicate cid unknown");
            break;
    }
}

static void mbim_device_close_cb(MbimDevice *dev, GAsyncResult *res) {
    PWL_LOG_INFO("MBIM Device close cb");
    GError *error = NULL;

    if (!mbim_device_close_finish(dev, res, &error))
        g_error_free(error);
}

static void device_close() {
    PWL_LOG_INFO("MBIM Device close");

    mbim_device_close(g_device, PWL_CLOSE_MBIM_TIMEOUT_SEC, NULL,
                     (GAsyncReadyCallback) mbim_device_close_cb, NULL);

    g_clear_object(&g_device);
}

static void mbim_device_error_cb(MbimDevice *dev, GError *error) {
    if (g_error_matches(error, MBIM_PROTOCOL_ERROR, MBIM_PROTOCOL_ERROR_NOT_OPENED)) {
        PWL_LOG_ERR("device error %s", mbim_device_get_path(dev));
        mbim_device_close_force(dev, NULL);

        if (g_cancellable)
            g_object_unref(g_cancellable);
        if (g_device)
            g_object_unref(g_device);

        g_cancellable = NULL;
        g_device = NULL;

        // retry
        g_thread_unref(g_thread_new("mbim_thread", mbim_device_thread, NULL));
    }
}

static void mbim_device_removed_cb(MbimDevice *dev) {
    PWL_LOG_ERR("remove device %s", mbim_device_get_path(dev));

    g_signal_handlers_disconnect_by_func(dev, mbim_device_error_cb, NULL);
    g_signal_handlers_disconnect_by_func(dev, mbim_device_removed_cb, NULL);
    // Not the module's word on the card: the state is asked again when the
    // port comes back. ABSENT stays, so a card put in while the module was
    // away is ABSENT -> INITIALIZED, an insert.
    if (g_card_state == CARD_PRESENT)
        g_card_state = CARD_UNKNOWN;
    pwl_core_emit_subscriber_ready_state_change(gp_skeleton, PWL_SIM_STATE_NOT_INSERTED);
    device_close();

    if (g_cancellable)
        g_object_unref(g_cancellable);
    if (g_device)
        g_object_unref(g_device);

    g_cancellable = NULL;
    g_device = NULL;

    // retry
    g_thread_unref(g_thread_new("mbim_thread", mbim_device_thread, NULL));
}


static void mbim_indication_cb(MbimDevice *self, MbimMessage *message) {
    MbimService service = mbim_message_indicate_status_get_service(message);

    if (DEBUG) PWL_LOG_DEBUG("received service %s, command %s",
                              mbim_service_get_string(service),
                              mbim_cid_get_printable(service,
                              mbim_message_indicate_status_get_cid(message)));

    if (service == MBIM_SERVICE_BASIC_CONNECT) {
        basic_connect_cb(self, message);
    }
}

static void device_open_cb(MbimDevice *dev, GAsyncResult *res) {
    g_autoptr(GError) error = NULL;

    if (!mbim_device_open_finish(dev, res, &error)) {
        PWL_LOG_ERR("Couldn't open Mbim Device: %s\n", error->message);

        // retry
        g_thread_unref(g_thread_new("mbim_thread", mbim_device_thread, NULL));
        return;
    }

    PWL_LOG_DEBUG("MBIM Device %s opened.", mbim_device_get_path_display(dev));

    g_signal_connect(g_device, MBIM_DEVICE_SIGNAL_REMOVED,
                     G_CALLBACK(mbim_device_removed_cb), NULL);

    g_signal_connect(g_device, MBIM_DEVICE_SIGNAL_ERROR,
                     G_CALLBACK(mbim_device_error_cb), NULL);

    g_signal_connect(g_device, MBIM_DEVICE_SIGNAL_INDICATE_STATUS,
                     G_CALLBACK(mbim_indication_cb), NULL);

    if (g_card_state == CARD_PRESENT)
        g_card_state = CARD_UNKNOWN;
    query_card_state(g_device);
}


static void device_new_cb(GObject *unused, GAsyncResult *res) {
    g_autoptr(GError) error = NULL;

    g_device = mbim_device_new_finish(res, &error);
    if (!g_device) {
        PWL_LOG_ERR("Couldn't create MbimDevice object: %s\n", error->message);

        // retry
        g_thread_unref(g_thread_new("mbim_thread", mbim_device_thread, NULL));
        return;
    }

    mbim_device_open_full(g_device, MBIM_DEVICE_OPEN_FLAGS_PROXY,
                          PWL_OPEN_MBIM_TIMEOUT_SEC, g_cancellable,
                          (GAsyncReadyCallback) device_open_cb, NULL);
}

gboolean mbim_dbus_init(void) {
    g_autoptr(GFile) file = NULL;

    gchar port[20];
    memset(port, 0, sizeof(port));
    if (!pwl_find_mbim_port(port, sizeof(port))) {
        if (DEBUG) PWL_LOG_ERR("find mbim port fail at gdbus init!");
        return FALSE;
    }

    file = g_file_new_for_path(port);
    g_cancellable = g_cancellable_new();

    mbim_device_new(file, g_cancellable, (GAsyncReadyCallback) device_new_cb, NULL);

    return TRUE;
}

static gpointer mbim_device_thread(gpointer data) {
    while (!mbim_dbus_init()) {
        sleep(5);
    }
    PWL_LOG_INFO("mbim device open start");
    return ((void*)0);
}

static gpointer mbim_monitor_thread_func(gpointer data) {
    //TODO: Check better way to check device ready
    PWL_LOG_DEBUG("Sleep %ds wait to device", PWL_RECOVERY_CHECK_DELAY_SEC);
    sleep(PWL_RECOVERY_CHECK_DELAY_SEC);

    gb_recoverying = TRUE;

    gchar port [20];
    memset(port, 0, sizeof(port));

    while (TRUE) {
        if (find_mbim_port(port, sizeof(port)) == RET_OK) {
            // Found MBIM port, try to get module cap info
            if (check_module_info_v2() == RET_OK) {
                // Check module ok, clear bootup failure count to 0 than idle
                g_bootup_failure_count = 0;
                set_bootup_status_value(BOOTUP_FAILURE_COUNT, g_bootup_failure_count);
                PWL_LOG_DEBUG("Check module pass!");
                PWL_LOG_DEBUG("Notify fwupdate start extract flz and check for update");

                // Notice pref to update fw version; fwupdate is told when
                // pref is done (see refresh_versions_then_notify)
                PWL_LOG_INFO("Notify pref to update fw version");
                refresh_versions_then_notify(PCIE_UPDATE_BASE_FLZ);
                break;
            }
        }
        // Check if module in abnormal state
        memset(port, 0, sizeof(port));
        if (find_abnormal_port(port, sizeof(port)) == RET_OK) {
            // Module in abnormal state, check if hw reset
            if (fw_flow_in_progress()) {
                // The module was up at boot (madpt announced itself) and
                // fwupdate is flashing on our own request: leave the
                // recovery to it, nothing failed.
                PWL_LOG_INFO("fastboot port belongs to our own update, not a bootup failure");
                break;
            }
            g_bootup_failure_count++;
            set_bootup_status_value(BOOTUP_FAILURE_COUNT, g_bootup_failure_count);
            if (g_bootup_failure_count <= g_bootup_failure_limit) {
                // Bootup Failure < Max failure, do hw reset
                PWL_LOG_DEBUG("Do flash recovery check");

                if (flash_data_available()) {
                    // Notice pref to update fw version; fwupdate is told
                    // when pref is done (see refresh_versions_then_notify)
                    PWL_LOG_INFO("Notify pref to update fw version");
                    refresh_versions_then_notify(PCIE_UPDATE_BASE_FLASH_FOLDER);
                } else {
                    PWL_LOG_DEBUG("No flash data (unpacked folders or flz files), in to idle");
                }
                break;
            } else {
                // Bootup Failure >= Max failure, into idle
                PWL_LOG_DEBUG("Bootup Failure count reach max count, in to idle");
                break;
            }
        } else {
            // Can't found mbim and abnormal port, do re-scan
            g_rescan_failure_count++;
            PWL_LOG_DEBUG("Rescan failure count: %d", g_rescan_failure_count);
            if (g_rescan_failure_count <= MAX_RESCAN_FAILURE) {
                PWL_LOG_DEBUG("Do re-scan");
                do_pci_hw_reset(DEVICE_HW_RESCAN);
            } else {
                // Rescan failure >= Max Failure, do hw reset
                PWL_LOG_DEBUG("Rescan count reach max limit, do flash recovery check.");
                if (flash_data_available()) {
                    // Notice pref to update fw version; fwupdate is told
                    // when pref is done (see refresh_versions_then_notify)
                    PWL_LOG_INFO("Notify pref to update fw version");
                    refresh_versions_then_notify(PCIE_UPDATE_BASE_FLASH_FOLDER);
                } else {
                    PWL_LOG_DEBUG("No flash data (unpacked folders or flz files), in to idle");
                }
                break;
            }
        }
    }
    gb_recoverying = FALSE;

    return ((void*)0);
}

static void prepare_for_sleep_handler(GDBusProxy *proxy, const gchar *sendername,
                                      const gchar *signalname, GVariant *args,
                                      gpointer data) {
    if (strcmp(signalname, "PrepareForSleep") == 0) {
        gboolean suspend;
        g_variant_get(args, "(b)", &suspend);

        if (suspend) {
            PWL_LOG_INFO("Host system about to suspend");
        } else {
            PWL_LOG_INFO("Host system resuming");
        }
    }
}

void suspend_monitor_init() {
    GDBusConnection *connection;
    GDBusProxy *proxy;
    g_autoptr(GError) error = NULL;

    connection = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &error);
    if (connection == NULL) {
        PWL_LOG_ERR("Failed to get system bus connection: %s", error->message);
        return;
    }

    proxy = g_dbus_proxy_new_sync(connection, G_DBUS_PROXY_FLAGS_NONE, NULL,
                                  "org.freedesktop.login1",
                                  "/org/freedesktop/login1",
                                  "org.freedesktop.login1.Manager",
                                  NULL, &error);

    if (proxy == NULL) {
        PWL_LOG_ERR("Failed to create proxy: %s", error->message);
        g_object_unref(connection);
        return;
    }

    g_signal_connect(proxy, "g-signal", G_CALLBACK(prepare_for_sleep_handler), NULL);
}

void update_autosuspend_delay() {
    gchar *command = "lspci -D -n | grep ";
    if (DEBUG) PWL_LOG_DEBUG("pcieid_info[0]: %s", pcieid_info[0]);

    gchar cmd[strlen(command) + strlen(pcieid_info[0]) + 1];
    memset(cmd, 0, sizeof(cmd));
    sprintf(cmd, "%s%s", command, pcieid_info[0]);

    FILE *fp = popen(cmd, "r");
    if (fp == NULL) {
        PWL_LOG_ERR("device id check cmd error!!!");
        return;
    }

    char response[200];
    memset(response, 0, sizeof(response));
    char *ret = fgets(response, sizeof(response), fp);

    pclose(fp);

    if (ret != NULL && strlen(response) > 0) {
        const char s[2] = " ";
        char *domain;
        domain = strtok(response, s);
        if (!domain) return;

        char node_path[strlen(AUTOSUSPEND_DELAY_NODE_PATH) + 20];
        memset(node_path, 0, sizeof(node_path));
        sprintf(node_path, AUTOSUSPEND_DELAY_NODE_PATH, domain);
        if (DEBUG) PWL_LOG_DEBUG("auto suspend node path: %s", node_path);

        FILE *fp = fopen(node_path, "w");
        if (fp) {
            fprintf(fp, "%s", AUTOSUSPEND_DELAY_VALUE);
            fclose(fp);
        } else {
            PWL_LOG_ERR("Auto suspend delay node open fail!");
        }
    }
}

gint main() {
    PWL_LOG_INFO("start");

    g_thread_unref(g_thread_new("mbim_thread", mbim_device_thread, NULL));

    gint owner_id = g_bus_own_name(G_BUS_TYPE_SYSTEM, PWL_GDBUS_NAME,
                                   G_BUS_NAME_OWNER_FLAGS_NONE, bus_acquired_hdl,
                                   name_acquired_hdl, name_lost_hdl, NULL, NULL);

    if (owner_id < 0) {
        PWL_LOG_ERR("bus init failed!");
        return 0;
    }

    // FW update status init
    if (fw_update_status_init() == 0) {
        // get_fw_update_status_value(FIND_FASTBOOT_RETRY_COUNT, &g_check_fastboot_retry_count);
        // get_fw_update_status_value(WAIT_MODEM_PORT_RETRY_COUNT, &g_wait_modem_port_retry_count);
        // get_fw_update_status_value(WAIT_AT_PORT_RETRY_COUNT, &g_wait_at_port_retry_count);
        get_fw_update_status_value(FW_UPDATE_RETRY_COUNT, &g_fw_update_retry_count);
        get_fw_update_status_value(DO_HW_RESET_COUNT, &g_do_hw_reset_count);
        get_fw_update_status_value(NEED_RETRY_FW_UPDATE, &g_need_retry_fw_update);
    }

    pwl_device_type_t type = pwl_get_device_type_await();
    if (type != PWL_DEVICE_TYPE_UNKNOWN)
        pwl_mm_wait_settled(PWL_MM_SETTLE_WAIT_SEC);   // let ModemManager initialize the module first
    if (type == PWL_DEVICE_TYPE_USB) {
        gpio_init();
    } else if (type == PWL_DEVICE_TYPE_PCIE) {
        // system suspend/resume state monitor
        suspend_monitor_init();
        update_autosuspend_delay();

        // Get bootup failure limit from file
        if (read_config_from_file(BOOTUP_CONFIG_FILE, CONFIG_MAX_BOOTUP_FAILURE,
                                 &g_bootup_failure_limit) == RET_OK) {
            PWL_LOG_DEBUG("Max bootup failure limit: %d", g_bootup_failure_limit);
        } else {
            g_bootup_failure_limit = MAX_BOOTUP_FAILURE;
        }
        // Get bootup failure count from file
        if (bootup_status_init() == 0) {
            get_bootup_status_value(BOOTUP_FAILURE_COUNT, &g_bootup_failure_count);
        } else {
            g_bootup_failure_count = 0;
        }
        PWL_LOG_DEBUG("Type is PWL_DEVICE_TYPE_PCIE, start monitor thread");
        g_thread_unref(g_thread_new("mbim_monitor_thread", mbim_monitor_thread_func, NULL));
    }

    gp_loop = g_main_loop_new(NULL, FALSE);

    start_mm_reenable_poll();
    g_main_loop_run(gp_loop);

    pci_mbim_device_deinit();
    if (g_cancellable)
        g_object_unref(g_cancellable);
    if (g_device)
        g_object_unref(g_device);

    // de-init
    if (0 != gp_loop) {
        g_main_loop_quit(gp_loop);
        g_main_loop_unref(gp_loop);
    }

    return 0;
}
