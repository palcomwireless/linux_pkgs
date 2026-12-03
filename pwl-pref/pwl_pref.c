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

#include <stdbool.h>
#include <stdio.h>
#include <sys/msg.h>
#include <string.h>

#include <glib/gstdio.h>
#include "common.h"
#include "dbus_common.h"
#include "log.h"
#include "pwl_mm.h"
#include "pwl_pref.h"

// For general mutex usage
pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;

static GMainLoop *gp_loop = NULL;
static pwlCore *gp_proxy = NULL;
static gulong g_ret_signal_handler[RET_SIGNAL_HANDLE_SIZE];
static signal_callback_t g_signal_callback;
//static method_callback_t g_method_callback;

//FW version info
static char *g_main_fw_version;
static char *g_ap_version;
static char *g_carrier_version;
static char *g_oem_version;
// For pcie device
static char *g_modem_version;
static char *g_op_version;
static char *g_dpv_version;

// The PCIe version strings (AP, modem, OP, OEM, DPV). A buffer is made once
// and cleared before each query, never freed: the receive thread writes
// the answer into it, and an answer that comes after its query timed out
// must not land in memory that was just given back. Every buffer has the
// same size and a copy is cut to it (the AP buffer used to be 10 bytes,
// filled with strcpy).
static void pcie_version_reset(char **buf) {
    if (*buf == NULL)
        *buf = malloc(MAX_PCIE_VERSION_LENGTH);
    if (*buf != NULL)
        memset(*buf, 0, MAX_PCIE_VERSION_LENGTH);
}

static void pcie_version_set(char *buf, const char *value) {
    if (buf != NULL)
        g_strlcpy(buf, value, MAX_PCIE_VERSION_LENGTH);
}

// SN and IMEI
static char g_sn_imei[SN_MAX_LENGTH + IMEI_MAX_LENGTH];
//SIM info
static int g_mnc_len;
static char g_sim_carrier[15];
static char g_pref_carrier[MAX_PATH];
static bool g_is_get_cimi = FALSE;
gboolean g_is_sim_insert = FALSE;
gboolean g_set_pref_carrier_ret = FALSE;
gboolean g_check_sim_carrier_on_going = FALSE;
gboolean g_need_cxp_reboot = FALSE;
int g_sim_ready_state = -1;
int g_pref_carrier_id = SBP_ID_GENERIC;
int g_current_carrier_id = SBP_ID_GENERIC;

static void cb_owner_name_changed_notify(GObject *object, GParamSpec *pspec, gpointer userdata);
static bool register_client_signal_handler(pwlCore *p_proxy);

static gchar g_manufacturer[PWL_MAX_MFR_SIZE] = {0};
static gchar g_skuid[PWL_MAX_SKUID_SIZE] = {0};
static gchar g_fwver[INFO_BUFFER_SIZE] = {0};
static gint g_cxp_carrier_list[CXP_CARRIER_NUMBER] = {
    SBP_ID_ATT,
    SBP_ID_TMO_US,
    SBP_ID_VERIZON,
    SBP_ID_SPRINT,
    SBP_ID_USCC,
    SBP_ID_CMCC,
    SBP_ID_CU,
    SBP_ID_CT,
    SBP_ID_DOCOMO,
    SBP_ID_SOFTBANK,
    SBP_ID_KDDI,
    SBP_ID_KT,
    SBP_ID_SKT,
    SBP_ID_UPLUS,
    SBP_ID_FIRSTNET
};

static pwl_device_type_t g_device_type = PWL_DEVICE_TYPE_UNKNOWN;

static gboolean signal_get_fw_version_handler(pwlCore *object, const gchar *arg, gpointer userdata) {
    if (NULL != g_signal_callback.callback_get_fw_version) {
        g_signal_callback.callback_get_fw_version(arg);
    }

    return TRUE;
}

static gboolean signal_sim_state_change_handler(pwlCore *object, gint arg_status, gpointer userdata) {
    PWL_LOG_DEBUG("signal_sim_state_change_handler");
    if (NULL != g_signal_callback.callback_sim_state_change) {
        g_signal_callback.callback_sim_state_change(arg_status);
    }

    return TRUE;
}

static void cb_owner_name_changed_notify(GObject *object, GParamSpec *pspec, gpointer userdata) {
    gchar *pname_owner = NULL;
    pname_owner = g_dbus_proxy_get_name_owner((GDBusProxy*)object);

    if (NULL != pname_owner) {
        PWL_LOG_DEBUG("DBus service is ready!");
        g_free(pname_owner);
    } else {
        PWL_LOG_DEBUG("DBus service is NOT ready!");
        g_free(pname_owner);
    }
}

bool register_client_signal_handler(pwlCore *p_proxy) {
    PWL_LOG_DEBUG("register_client_signal_handler call.");
    memset(g_ret_signal_handler, 0, sizeof(g_ret_signal_handler));
    g_ret_signal_handler[0] = g_signal_connect(p_proxy, "notify::g-name-owner", G_CALLBACK(cb_owner_name_changed_notify), NULL);
    g_ret_signal_handler[1] = g_signal_connect(p_proxy, "get-fw-version-signal", G_CALLBACK(signal_get_fw_version_handler), NULL);
    g_ret_signal_handler[2] = g_signal_connect(p_proxy, "subscriber-ready-state-change",
                                               G_CALLBACK(signal_sim_state_change_handler), NULL);
    return TRUE;
}

void registerSignalCallback(signal_callback_t *callback) {
    if (NULL != callback) {
        memcpy(&g_signal_callback, callback, sizeof(signal_callback_t));
    } else {
        PWL_LOG_DEBUG("registerSignalCallback: parameter point is NULL");
    }
}

//void registerMethodCallback(method_callback_t *callback) {
//    if (NULL != callback) {
//        memcpy(&g_method_callback, callback, sizeof(method_callback_t));
//    } else {
//        PWL_LOG_DEBUG("registerMethodCallback: parameter point is NULL");
//    }
//}

bool gdbus_init(void) {
    bool b_ret = TRUE;
    GDBusConnection *conn = NULL;
    GError *p_conn_error = NULL;
    GError *p_proxy_error = NULL;

    PWL_LOG_INFO("gdbus_init: Client started.");

    do {
        b_ret = TRUE;
        /** create main loop once; re-entry (e.g. from dbus_service_is_ready)
            must not leak the previously allocated loop. */
        if (gp_loop == NULL)
            gp_loop = g_main_loop_new(NULL, FALSE);

        /** First step: get a connection */
        conn = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &p_conn_error);

        if (NULL == p_conn_error) {
            /** Second step: try to get a connection to the given bus.*/
            g_clear_object(&gp_proxy);   /* drop any stale proxy before re-creating */
            gp_proxy = pwl_core_proxy_new_sync(conn,
                                               G_DBUS_PROXY_FLAGS_NONE,
                                               PWL_GDBUS_NAME,
                                               PWL_GDBUS_OBJ_PATH,
                                               NULL,
                                               &p_proxy_error);
            if (0 == gp_proxy) {
                PWL_LOG_ERR("gdbus_init: Failed to create proxy. Reason: %s.", p_proxy_error->message);
                g_clear_error(&p_proxy_error);   /* NULL it: the loop retries with the same pointer */
                b_ret = FALSE;
            }
        } else {
            PWL_LOG_ERR("gdbus_init: Failed to connect to dbus. Reason: %s.", p_conn_error->message);
            g_clear_error(&p_conn_error);
            b_ret = FALSE;
        }
        sleep(1);
    } while (FALSE == b_ret);

    if (TRUE == b_ret) {
        /** Third step: Attach to dbus signals */
        register_client_signal_handler(gp_proxy);
    }

    return b_ret;
}

gboolean dbus_service_is_ready(void) {
    // Ask the bus driver, not the proxy. The proxy's cached owner comes
    // from NameOwnerChanged, which GDBus delivers through the main loop,
    // and the loop is not running yet here (it starts after this wait):
    // a proxy made before core owned the name stayed at NULL for ever
    // (pref and fwupdate after a reboot, test-9, 2026-10-21). The proxy
    // catches up as soon as the loop runs, before any signal from core.
    gchar *owner_name = NULL;
    owner_name = pwl_dbus_name_owner(g_dbus_proxy_get_connection((GDBusProxy*)gp_proxy), PWL_GDBUS_NAME);
    if(NULL != owner_name) {
        PWL_LOG_DEBUG("Owner Name: %s", owner_name);
        g_free(owner_name);
        return true;
    } else {
        PWL_LOG_ERR("Owner Name is NULL.");
        // Only wait: the handlers registered in gdbus_init() get core's
        // signals once it owns the name. Running gdbus_init() again here
        // made a second proxy with a second set of handlers, so every
        // signal was handled twice.
        sleep(1);
        return false;
    }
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
    message.sender_id = PWL_MQ_ID_PREF;

    // msgsnd to send message
    if (pwl_mq_send(mq, &message, sizeof(message), 0) != 0)
        PWL_LOG_ERR("request cid %s not sent: %s", cid_name[cid], strerror(errno));
    pwl_mq_close(mq);
}

void signal_callback_get_fw_version(const gchar* arg) {
    PWL_LOG_DEBUG("!!! signal_callback_get_fw_version !!!");
    g_check_sim_carrier_on_going = TRUE;

    if (g_device_type == PWL_DEVICE_TYPE_USB) {
        for (int i = 0; i < 3; i++) {
            send_message_queue(PWL_CID_GET_FW_VER);
            if (!cond_wait(&g_mutex, &g_cond, PWL_CMD_TIMEOUT_SEC)) {
                PWL_LOG_ERR("timed out or error for cid %s", cid_name[PWL_CID_GET_FW_VER]);
            }
            if (g_main_fw_version != NULL && strlen(g_main_fw_version) > 0) {
                break;
            } else {
                g_usleep(1000*300);
                continue;
            }
        }
    } else if (g_device_type == PWL_DEVICE_TYPE_PCIE) {
        // Get AP version using new at command first
        pcie_version_reset(&g_ap_version);

        for (int i = 0; i < 3; i++) {
            send_message_queue(PWL_CID_GET_PCIE_AP_VERSION);
            if (!cond_wait(&g_mutex, &g_cond, PWL_CMD_TIMEOUT_SEC)) {
                PWL_LOG_ERR("timed out or error for cid %s", cid_name[PWL_CID_GET_PCIE_AP_VERSION]);
            }
            g_usleep(1000*100); // modem return without OK/ERROR, wait a bit for timeout response parse
            if (g_ap_version != NULL && strlen(g_ap_version) > 0) {
                PWL_LOG_DEBUG("g_ap_version: %s", g_ap_version);
                break;
            } else {
                g_usleep(1000*300);
                continue;
            }
        }

        // Get AP and MD version
        pcie_version_reset(&g_modem_version);

        for (int i = 0; i < 3; i++) {
            send_message_queue(PWL_CID_GET_PCIE_DEVICE_VERSION);
            if (!cond_wait(&g_mutex, &g_cond, PWL_CMD_TIMEOUT_SEC)) {
                PWL_LOG_ERR("timed out or error for cid %s", cid_name[PWL_CID_GET_FW_VER]);
            }
            g_usleep(1000*100); // modem return without OK/ERROR, wait a bit for timeout response parse
            if (g_modem_version != NULL && strlen(g_modem_version) > 0) {
                PWL_LOG_DEBUG("g_modem_version: %s", g_modem_version);
                break;
            } else {
                g_usleep(1000*300);
                continue;
            }
        }

        // Get OP version
        pcie_version_reset(&g_op_version);

        for (int i = 0; i < 3; i++) {
            send_message_queue(PWL_CID_GET_PCIE_OP_VERSION);
            if (!cond_wait(&g_mutex, &g_cond, PWL_CMD_TIMEOUT_SEC)) {
                PWL_LOG_ERR("timed out or error for cid %s", cid_name[PWL_CID_GET_PCIE_OP_VERSION]);
            }
            g_usleep(1000*100); // modem return without OK/ERROR, wait a bit for timeout response parse
            if (g_op_version != NULL && strlen(g_op_version) > 0) {
                break;
            } else {
                g_usleep(1000*500);
                continue;
            }
        }

        // Get OEM version
        pcie_version_reset(&g_oem_version);

        for (int i = 0; i < 3; i++) {
            send_message_queue(PWL_CID_GET_PCIE_OEM_VERSION);
            if (!cond_wait(&g_mutex, &g_cond, PWL_CMD_TIMEOUT_SEC)) {
                PWL_LOG_ERR("timed out or error for cid %s", cid_name[PWL_CID_GET_PCIE_OEM_VERSION]);
            }
            g_usleep(1000*100); // modem return without OK/ERROR, wait a bit for timeout response parse
            if (g_oem_version != NULL && strlen(g_oem_version) > 0) {
                break;
            } else {
                g_usleep(1000*500);
                continue;
            }
        }

        // Get DPV version
        pcie_version_reset(&g_dpv_version);

        for (int i = 0; i < 3; i++) {
            send_message_queue(PWL_CID_GET_PCIE_DPV_VERSION);
            if (!cond_wait(&g_mutex, &g_cond, PWL_CMD_TIMEOUT_SEC)) {
                PWL_LOG_ERR("timed out or error for cid %s", cid_name[PWL_CID_GET_PCIE_DPV_VERSION]);
            }
            g_usleep(1000*100); // modem return without OK/ERROR, wait a bit for timeout response parse
            if (g_dpv_version != NULL && strlen(g_dpv_version) > 0) {
                break;
            } else {
                g_usleep(1000*500);
                continue;
            }
        }
    }

    // Get preferred carrier id
    if (g_sim_ready_state == PWL_SIM_STATE_INITIALIZED) {
        get_preferred_carrier_id();
        PWL_LOG_DEBUG("[CXP] Preffered carrier id: %d", g_pref_carrier_id);
        // Get Sim carrier id
        g_current_carrier_id = -1;
        for (int i = 0; i < 3; i++) {
            send_message_queue(PWL_CID_GET_CARRIER_ID);
            if (!cond_wait(&g_mutex, &g_cond, PWL_CMD_TIMEOUT_SEC)) {
                PWL_LOG_ERR("timed out or error for cid %s", cid_name[PWL_CID_GET_CARRIER_ID]);
            }
            g_usleep(1000 * 100);  // modem return without OK/ERROR, wait a bit for timeout response parse
            if (g_current_carrier_id != -1) {
                break;
            } else {
                g_usleep(1000 * 500);
                continue;
            }
        }
        if (g_current_carrier_id != -1) {
            // Only ever set here; pwl-fwupdate's GET_CXP_REBOOT_FLAG clears
            // it. Recomputing must not clear it: the line below rewrites the
            // preferred id, so a second run for the same SIM (version
            // signals come in pairs) compares new to new and would lose the
            // reboot before pwl-fwupdate asks.
            if (is_need_cxp_reboot(g_current_carrier_id, g_pref_carrier_id)) {
                g_atomic_int_set(&g_need_cxp_reboot, TRUE);
                PWL_LOG_INFO("[CXP] carrier %d -> %d: CXP reboot needed", g_pref_carrier_id, g_current_carrier_id);
            }
            set_preferred_carrier_id(g_current_carrier_id);
        }
        if (DEBUG) PWL_LOG_DEBUG("[CXP] Need CXP Reboot: %d", g_need_cxp_reboot);
    }

    for (int i = 0; i < 3; i++) {
        send_message_queue(PWL_CID_GET_CRSM);
        if (!cond_wait(&g_mutex, &g_cond, PWL_CMD_TIMEOUT_SEC)) {
            PWL_LOG_ERR("timed out or error for cid %s", cid_name[PWL_CID_GET_CRSM]);
        }
        if (g_mnc_len == 0) {
            g_usleep(1000*300);
            continue;
        } else {
            for (int j = 0; j < 3; j++) {
                send_message_queue(PWL_CID_GET_CIMI);
                if (!cond_wait(&g_mutex, &g_cond, PWL_CMD_TIMEOUT_SEC)) {
                    PWL_LOG_ERR("timed out or error for cid %s", cid_name[PWL_CID_GET_CIMI]);
                }
                if (strlen(g_sim_carrier) > 0) {
                    if (g_device_type == PWL_DEVICE_TYPE_USB) {
                        if (get_preferred_carrier() == 0) {
                            // Compare sim carrier and preferred carrier
                            PWL_LOG_DEBUG("Compare sim carrier: %s, pref carrier: %s", g_sim_carrier, g_pref_carrier);
                            if (strncasecmp(g_sim_carrier, g_pref_carrier, strlen(g_sim_carrier)) != 0) {
                                PWL_LOG_DEBUG("Set preferred carrier to: %s", g_sim_carrier);
                                set_preferred_carrier(g_sim_carrier, 3);
                            }
                        }
                    }
                    g_check_sim_carrier_on_going = FALSE;
                    break;
                }
                g_usleep(1000*300);
            }
            g_check_sim_carrier_on_going = FALSE;
            break;
        }
    }
    g_check_sim_carrier_on_going = FALSE;
    // Tell pwl_core the versions and carrier are current. core holds the
    // "check for update" signal to fwupdate until this arrives, so fwupdate
    // never checks against the values from before a SIM swap.
    pwl_core_call_fw_version_updated_method(gp_proxy, NULL, NULL, NULL);
    return;
}

gint get_sim_carrier_info(int retry_delay, int retry_limit) {
    int err, retry = 0;

    // Get mnc length from CRSM
    sleep(3);
    while (retry < retry_limit) {
        // Abort when sim not insert
        if (!g_is_sim_insert) {
            g_check_sim_carrier_on_going = FALSE;
            return -1;
        }

        err = 0;
        g_is_get_cimi = FALSE;
        g_mnc_len = 0;
        PWL_LOG_DEBUG("Get CRSM");
        send_message_queue(PWL_CID_GET_CRSM);
        if (!cond_wait(&g_mutex, &g_cond, PWL_CMD_TIMEOUT_SEC)) {
            PWL_LOG_ERR("Time out to get CRSM, retry");
            err = 1;
        }
        if (err || g_mnc_len <= 0) {
            PWL_LOG_DEBUG("Get CRSM error, retry!");
            retry++;
            sleep(retry_delay);
            continue;
        }
        break;
    }

    // Get sim carrier
    sleep(3);
    while (retry < retry_limit) {
        if (!g_is_sim_insert) {
            g_check_sim_carrier_on_going = FALSE;
            return -1;
        }
        err = 0;
        g_is_get_cimi = FALSE;
        PWL_LOG_DEBUG("Get CIMI");
        send_message_queue(PWL_CID_GET_CIMI);
        if (!cond_wait(&g_mutex, &g_cond, PWL_CMD_TIMEOUT_SEC)) {
            PWL_LOG_ERR("Time out to get CIMI, retry");
            err = 1;
        }
        if (err || !g_is_get_cimi) {
            PWL_LOG_DEBUG("Get CIMI error, retry!");
            retry++;
            sleep(retry_delay);
            continue;
        }
        g_check_sim_carrier_on_going = FALSE;
        return 0;
    }
    g_check_sim_carrier_on_going = FALSE;
    return -1;
}

gint get_preferred_carrier() {
    int err, retry = 0;
    memset(g_pref_carrier, 0, sizeof(g_pref_carrier));
    sleep(3);
    while (retry < PWL_FW_UPDATE_RETRY_LIMIT) {
        err = 0;
        send_message_queue(PWL_CID_GET_PREF_CARRIER);
        if (!cond_wait(&g_mutex, &g_cond, PWL_CMD_TIMEOUT_SEC)) {
            PWL_LOG_ERR("Time out to get pref carrier, retry");
            err = 1;
        }

        if (err || strlen(g_pref_carrier) == 0) {
            retry++;
            continue;
        }
        return 0;
    }
    return -1;
}

gint get_preferred_carrier_id() {
    char buffer[255];
    FILE *file = fopen(PREFERRED_CARRIER_ID_FILE, "r");
    if (file) {
        while (fgets(buffer, 255, file)) {
            if (strlen(buffer) > 0) {
                g_pref_carrier_id = atoi(buffer);
            } else {
                g_pref_carrier_id = SBP_ID_GENERIC;
            }
        }
        fclose(file);
    } else {
        g_pref_carrier_id = SBP_ID_GENERIC;
    }
    return RET_OK;
}

gint set_preferred_carrier_id(int carrier_id) {
    FILE *file = fopen(PREFERRED_CARRIER_ID_FILE, "w");
    if (file == NULL) {
        PWL_LOG_ERR("Create preferred carrier id file error!");
        return RET_FAILED;
    }

    fprintf(file, "%d", carrier_id);
    fclose(file);
    if (DEBUG) PWL_LOG_DEBUG("Set preferred id to %d", carrier_id);
    return RET_OK;
}

gboolean is_cxp_carrier(int carrier_id) {
    for (int i = 0; i < CXP_CARRIER_NUMBER; i++) {
        if (carrier_id == g_cxp_carrier_list[i])
            return true;
    }
    return false;
}

gboolean is_need_cxp_reboot(int current_carrier_id, int pref_carrier_id) {
    // === No need case: ===
    // The same carrier id
    if (current_carrier_id == pref_carrier_id) {
        return false;
    }
    // None CXP -> None CXP
    if (!is_cxp_carrier(current_carrier_id) && !is_cxp_carrier(pref_carrier_id)) {
        return false;
    }
    // === Reboot case: ===
    // None CXP -> CXP
    // CXP -> CXP
    // CXP -> Non CXP
    if ((!is_cxp_carrier(pref_carrier_id) && is_cxp_carrier(current_carrier_id)) ||
        (is_cxp_carrier(pref_carrier_id) && is_cxp_carrier(current_carrier_id))  ||
        (is_cxp_carrier(pref_carrier_id) && !is_cxp_carrier(current_carrier_id))) {
        return true;
    } else {
        return false;
    }
}
void send_message_queue_with_content(uint32_t cid, char *content) {
    pwl_mq_t mq;
    // Closed after the send; see send_message_reply() in common.c for what
    // leaking one descriptor per message costs.
    mq = pwl_mq_open(CID_DESTINATION(cid), 0);
    if (mq == (pwl_mq_t) -1) {
        PWL_LOG_ERR("mq_open %s failed: %s", CID_DESTINATION(cid), strerror(errno));
        return;
    }

    // message to be sent
    msg_buffer_t message = {0};
    message.pwl_cid = cid;
    message.status = PWL_CID_STATUS_NONE;
    message.sender_id = PWL_MQ_ID_PREF;
    if (!pwl_msg_set_content(&message, content)) {
        PWL_LOG_ERR("request cid %s not sent: content does not fit", cid_name[cid]);
        pwl_mq_close(mq);
        return;
    }

    // msgsnd to send message
    if (pwl_mq_send(mq, &message, sizeof(message), 0) != 0)
        PWL_LOG_ERR("request cid %s not sent: %s", cid_name[cid], strerror(errno));
    pwl_mq_close(mq);
}

gint set_preferred_carrier(char *carrier, int retry_limit) {
    int err, retry = 0;

    while (retry < retry_limit) {
        err = 0;
        g_set_pref_carrier_ret = FALSE;
        send_message_queue_with_content(PWL_CID_SET_PREF_CARRIER, carrier);
        if (!cond_wait(&g_mutex, &g_cond, PWL_CMD_TIMEOUT_SEC)) {
            PWL_LOG_ERR("Time out to get pref carrier, retry");
            err = 1;
        }

        if (err || !g_set_pref_carrier_ret) {
            retry++;
            sleep(1);
            continue;
        }
        return 0;
    }
    return -1;
}

void signal_callback_sim_state_change(gint ready_state) {
    // PWL_LOG_DEBUG("!!! signal_callback_sim_state_change, arg: %d", arg);

    if (g_device_type == PWL_DEVICE_TYPE_USB) {
        switch (ready_state) {
            case PWL_SIM_STATE_INITIALIZED:
                g_is_sim_insert = TRUE;
                // pwl_core leaves the marker only for a SIM insert; the
                // module coming back sends INITIALIZED too (2026-11-13).
                if (!g_file_test(SIM_INSERT_MARKER_FILE, G_FILE_TEST_EXISTS)) {
                    PWL_LOG_DEBUG("Sim ready, no insert: skip carrier check");
                    break;
                }
                g_remove(SIM_INSERT_MARKER_FILE);
                PWL_LOG_DEBUG("Sim insert");
                if (!g_check_sim_carrier_on_going) {
                    g_check_sim_carrier_on_going = TRUE;

                    // Try to get sim carrier
                    if (get_sim_carrier_info(PWL_PREF_GET_SIM_INFO_DELAY, PWL_PREF_CMD_RETRY_LIMIT) == 0) {
                        if (get_preferred_carrier() == 0) {
                            // Compare sim carrier and preferred carrier
                            PWL_LOG_DEBUG("Compare sim carrier: %s, pref carrier: %s", g_sim_carrier, g_pref_carrier);
                            if (strncasecmp(g_sim_carrier, g_pref_carrier, strlen(g_sim_carrier)) != 0) {
                                PWL_LOG_DEBUG("Set preferred carrier to: %s", g_sim_carrier);
                                set_preferred_carrier(g_sim_carrier, PWL_PREF_SET_CARRIER_RETRY_LIMIT);
                                g_check_sim_carrier_on_going = FALSE;
                            }
                        }
                    } else {
                        PWL_LOG_DEBUG("Sim not insert, abort get carrier.");
                    }
                } else {
                    PWL_LOG_DEBUG("Sim check on going: %d", g_check_sim_carrier_on_going);
                    PWL_LOG_DEBUG("Switch carrier abort!");
                }
                break;
            case PWL_SIM_STATE_NOT_INSERTED:
                PWL_LOG_DEBUG("Sim eject");
                g_is_sim_insert = FALSE;
                g_check_sim_carrier_on_going = FALSE;
                break;
            default:
                PWL_LOG_ERR("ready state unknown");
                break;
        }
    } else if (g_device_type == PWL_DEVICE_TYPE_PCIE) {
        PWL_LOG_DEBUG("[CXP] sim_ready_state: %d", ready_state);
        g_sim_ready_state = ready_state;
        switch (ready_state) {
            case PWL_SIM_STATE_INITIALIZED:
                PWL_LOG_DEBUG("Sim insert, send signal to do fw update check");
                pwl_core_call_request_fw_update_check_method(gp_proxy, NULL, NULL, NULL);
                break;
            case PWL_SIM_STATE_NOT_INSERTED:
                PWL_LOG_DEBUG("Sim eject");
                g_is_sim_insert = FALSE;
                g_check_sim_carrier_on_going = FALSE;
                break;
            default:
                PWL_LOG_ERR("ready state unknown");
                break;
        }
    } else
        return;

    return;
}

void get_carrier_from_sim(char *mcc, char *mnc)
{
    int line = 0, i, found = 0;
    char buffer[255];
    char *splitted_str;
    char *carrier_config[4];
    char carrier_name[15];

    if (DEBUG)
    {
        PWL_LOG_DEBUG("mcc: %s", mcc);
        PWL_LOG_DEBUG("mnc: %s", mnc);
    }

    FILE *file = fopen("/opt/pwl/mcc_mnc_list.csv", "r");
    if (file)
    {
        while (fgets(buffer, 255, file))
        {
            line++;
            // Skip title
            if (line == 1)
                continue;
            i = 0;
            splitted_str = strtok(buffer, ",");
            while (splitted_str != NULL && i < 4)
            {
                carrier_config[i] = splitted_str;
                splitted_str = strtok(NULL, ",");
                i++;
            }
            // Need at least mcc, mnc and carrier name columns
            if (i < 3)
                continue;
            // Check mcc
            if (strcmp(mcc, carrier_config[0]) != 0)
                continue;
            else
            {
                // Check mnc
                if (strcmp(mnc, carrier_config[1]) != 0)
                    continue;
                else
                {
                    strncpy(carrier_name, carrier_config[2], sizeof(carrier_name) - 1);
                    carrier_name[sizeof(carrier_name) - 1] = '\0';
                    PWL_LOG_DEBUG("carrier_name: %s", carrier_name);
                    found = 1;
                    break;
                }
            }
        }
        if (found)
            strcpy(g_sim_carrier, carrier_name);
        else
        {
            strcpy(g_sim_carrier, "Generic");
        }
        fclose(file);
    }
    else
        strcpy(g_sim_carrier, PWL_UNKNOWN_SIM_CARRIER);
}

static int handle_sn_imei_backup_file(int action, const char *input) {
    FILE *fp = NULL;

    switch (action) {
        // Backup SN and IMEI
        case BACKUP_FILE_SAVE:
            // input format: "SN;IMEI"
            fp = fopen(SN_IMEI_INFO_RECORD, "w");
            if (!fp) {
                PWL_LOG_ERR("Failed to open sn-imei record file!");
                return RET_FAILED;
            }
            if (fprintf(fp, "%s\n", input) < 0) {
                PWL_LOG_ERR("Failed to write sn-imei record file!");
                fclose(fp);
                return RET_FAILED;
            }

            fclose(fp);
            break;
        // Load SN and IMEI from backup file
        case BACKUP_FILE_LOAD:
            char line[128] = {0};
            fp = fopen(SN_IMEI_INFO_RECORD, "r");
            if (!fp) {
                PWL_LOG_ERR("Failed to open sn-imei record file!");
                return RET_FAILED;
            }
            if (fgets(line, sizeof(line), fp)) {
                trim_string(line);
                strncpy(g_sn_imei, line, sizeof(g_sn_imei) - 1);
                g_sn_imei[sizeof(g_sn_imei) - 1] = '\0';
            } else {
                PWL_LOG_ERR("Failed to read sn-imei record file!");
                fclose(fp);
                return RET_FAILED;
            }

            fclose(fp);
            break;
        default:
            PWL_LOG_ERR("Unknown action for sn-imei backup file!");
            return RET_FAILED;
    }

    return RET_OK;
}
/*
static int save_sn_imei_to_file() {
    FILE *fp = fopen(SN_IMEI_INFO_RECORD, "w");
    if (!fp) {
        PWL_LOG_ERR("Failed to open sn-imei record file!");
        return RET_FAILED;
    }

    if (fprintf(fp, "SN: %s\n", g_sn) < 0 ||
        fprintf(fp, "IMEI: %s\n", g_imei) < 0) {
        PWL_LOG_ERR("Failed to write sn-imei record file!");
        fclose(fp);
        return RET_FAILED;
    }

    fclose(fp);
    return RET_OK;
}

static int load_sn_imei_from_file() {
    FILE *fp = fopen(SN_IMEI_INFO_RECORD, "r");
    if (!fp) {
        PWL_LOG_ERR("Failed to open sn-imei record file!");
        return RET_FAILED;
    }

    char line[128] = {0};
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "SN: ", 4) == 0) {
            strncpy(g_sn, line + 4, sizeof(g_sn) - 1);
            g_sn[sizeof(g_sn) - 1] = '\0';
            g_sn[strcspn(g_sn, "\n")] = '\0';
        } else if (strncmp(line, "IMEI: ", 6) == 0) {
            strncpy(g_imei, line + 6, sizeof(g_imei) - 1);
            g_imei[sizeof(g_imei) - 1] = '\0';
            g_imei[strcspn(g_imei, "\n")] = '\0';
        }
    }
    fclose(fp);
    return RET_OK;
}
*/

static gpointer msg_queue_thread_func(gpointer data) {
    pwl_mq_t mq;
    struct mq_attr attr;
    msg_buffer_t message;

    /* initialize the queue attributes */
    attr.mq_flags = 0;
    attr.mq_maxmsg = PWL_MQ_MAX_MSG;
    attr.mq_msgsize = sizeof(message);
    attr.mq_curmsgs = 0;
    char mnc_len_str[2];
    char sim_mcc_mnc[2][4];
    char pref_carrier_id[10] = {0};
    /* create the message queue, owner-only: a stale queue keeps its old
     * mode across daemon restarts, so drop it first */
    mq = pwl_mq_create(PWL_MQ_PATH_PREF, 0600);   /* drops a stale queue first (F8) */

    while (1) {
        ssize_t bytes_read;

        /* receive the message */
        bytes_read = pwl_mq_receive(mq, &message, sizeof(message), 0);
        if (bytes_read < 0) {
            /* A signal interrupts msgrcv(): receive again. Anything else
             * (the queue removed under us, a bad message size) would repeat
             * at once, so log it and wait a second instead of handling the
             * previous message again. */
            if (errno != EINTR) {
                PWL_LOG_ERR("message queue receive failed: %s", strerror(errno));
                sleep(1);
            }
            continue;
        }

        print_message_info(&message);

        switch (message.pwl_cid)
        {
            /* CID request from others */
            case PWL_CID_GET_MFR:
                send_message_reply(message.pwl_cid, PWL_MQ_ID_PREF, message.sender_id, PWL_CID_STATUS_OK, g_manufacturer);
                break;
            case PWL_CID_GET_SKUID:
                send_message_reply(message.pwl_cid, PWL_MQ_ID_PREF, message.sender_id, PWL_CID_STATUS_OK, g_skuid);
                break;
            case PWL_CID_GET_MAIN_FW_VER:
                if (g_main_fw_version != NULL)
                    send_message_reply(message.pwl_cid, PWL_MQ_ID_PREF, message.sender_id, PWL_CID_STATUS_OK, g_main_fw_version);
                else {
                    send_message_reply(message.pwl_cid, PWL_MQ_ID_PREF, message.sender_id, PWL_CID_STATUS_ERROR, "");
                    PWL_LOG_ERR("Main FW version not ready!");
                }
                break;
            case PWL_CID_GET_AP_VER:
                if (g_ap_version != NULL)
                    send_message_reply(message.pwl_cid, PWL_MQ_ID_PREF, message.sender_id, PWL_CID_STATUS_OK, g_ap_version);
                else {
                    send_message_reply(message.pwl_cid, PWL_MQ_ID_PREF, message.sender_id, PWL_CID_STATUS_ERROR, "");
                    PWL_LOG_ERR("AP version not ready!");
                }
                break;
            case PWL_CID_GET_MD_VER:
                if (g_modem_version != NULL)
                    send_message_reply(message.pwl_cid, PWL_MQ_ID_PREF, message.sender_id, PWL_CID_STATUS_OK, g_modem_version);
                else {
                    send_message_reply(message.pwl_cid, PWL_MQ_ID_PREF, message.sender_id, PWL_CID_STATUS_ERROR, "");
                    PWL_LOG_ERR("Modem version not ready!");
                }
                break;
            case PWL_CID_GET_OP_VER:
                if (g_op_version != NULL)
                    send_message_reply(message.pwl_cid, PWL_MQ_ID_PREF, message.sender_id, PWL_CID_STATUS_OK, g_op_version);
                else {
                    send_message_reply(message.pwl_cid, PWL_MQ_ID_PREF, message.sender_id, PWL_CID_STATUS_ERROR, "");
                    PWL_LOG_ERR("OP version not ready!");
                }
                break;
            case PWL_CID_GET_OEM_VER:
                if (g_oem_version != NULL)
                    send_message_reply(message.pwl_cid, PWL_MQ_ID_PREF, message.sender_id, PWL_CID_STATUS_OK, g_oem_version);
                else {
                    send_message_reply(message.pwl_cid, PWL_MQ_ID_PREF, message.sender_id, PWL_CID_STATUS_ERROR, "");
                    PWL_LOG_ERR("OEM version not ready!");
                }
                break;
            case PWL_CID_GET_DPV_VER:
                if (g_dpv_version != NULL)
                    send_message_reply(message.pwl_cid, PWL_MQ_ID_PREF, message.sender_id, PWL_CID_STATUS_OK, g_dpv_version);
                else {
                    send_message_reply(message.pwl_cid, PWL_MQ_ID_PREF, message.sender_id, PWL_CID_STATUS_ERROR, "");
                    PWL_LOG_ERR("DPV version not ready!");
                }
                break;
            case PWL_CID_GET_PREF_CARRIER_ID:
                PWL_LOG_DEBUG("[CXP] PWL_CID_GET_PREF_CARRIER_ID");
                get_preferred_carrier_id();
                memset(pref_carrier_id, 0, sizeof(pref_carrier_id));
                sprintf(pref_carrier_id, "%d", g_pref_carrier_id);
                send_message_reply(message.pwl_cid, PWL_MQ_ID_PREF, message.sender_id, PWL_CID_STATUS_OK, pref_carrier_id);
                break;
            case PWL_CID_GET_CXP_REBOOT_FLAG:
                PWL_LOG_DEBUG("[CXP] PWL_CID_GET_CXP_REBOOT_FLAG");
                // Read and clear in one step: pwl-fwupdate keeps a "1" until
                // it has restarted the module. Left set, the check that runs
                // after the restart (before the SIM is back and this flag is
                // recomputed) would get the old "1" and restart the module
                // again.
                if (g_atomic_int_compare_and_exchange(&g_need_cxp_reboot, TRUE, FALSE)) {
                    PWL_LOG_INFO("[CXP] CXP reboot flag handed to pwl-fwupdate");
                    send_message_reply(message.pwl_cid, PWL_MQ_ID_PREF, message.sender_id, PWL_CID_STATUS_OK, "1");
                } else
                    send_message_reply(message.pwl_cid, PWL_MQ_ID_PREF, message.sender_id, PWL_CID_STATUS_OK, "0");
                break;
            case PWL_CID_UPDATE_FW_VER:
                PWL_LOG_DEBUG("Receive update req, send req msg.");
                send_message_queue(PWL_CID_GET_FW_VER);
                break;
            case PWL_CID_GET_CRSM:
                g_mnc_len = 0;
                if (message.status == PWL_CID_STATUS_OK) {
                    if (strlen(message.response) > 0 && strncmp("+CRSM: ", message.response, strlen("+CRSM: ")) == 0)
                    {
                        // search first '"'
                        gchar* match = strstr(message.response, "\"");
                        if (match != NULL) {
                            // search 2nd '"'
                            match = strstr(match + 1, "\"");
                        }
                        if (match != NULL) {
                            match--;
                            memset(mnc_len_str, 0, sizeof(mnc_len_str));
                            strncpy(mnc_len_str, match, 1);
                            g_mnc_len = atoi(mnc_len_str);
                            if (g_mnc_len > 3) g_mnc_len = 0;
                        }
                    }
                }
                if (DEBUG) PWL_LOG_DEBUG("g_mnc_len: %d", g_mnc_len);
                pthread_cond_signal(&g_cond);
                break;
            case PWL_CID_GET_CIMI:
                if (message.status == PWL_CID_STATUS_OK) {
                    if (DEBUG) PWL_LOG_DEBUG("%s", message.response);
                    memset(sim_mcc_mnc, 0, sizeof(sim_mcc_mnc));
                    strncpy(&sim_mcc_mnc[0][0], message.response, 3);
                    char *mnc = message.response + 3;
                    strncpy(&sim_mcc_mnc[1][0], mnc, g_mnc_len);
                    get_carrier_from_sim(sim_mcc_mnc[0], sim_mcc_mnc[1]);
                    PWL_LOG_DEBUG("Sim carrier: %s", g_sim_carrier);
                    g_is_get_cimi = TRUE;
                }
                pthread_cond_signal(&g_cond);
                break;
            case PWL_CID_GET_CARRIER_ID:
                if (message.status == PWL_CID_STATUS_OK) {
                    if (strlen(message.response) > 0) {
                        g_current_carrier_id = atoi(message.response);
                        if (DEBUG) PWL_LOG_DEBUG("Sim Carrier ID: %d", g_current_carrier_id);
                    }
                }
                pthread_cond_signal(&g_cond);
                break;
            case PWL_CID_GET_SIM_CARRIER:
                if (strlen(g_sim_carrier) > 0) {
                    send_message_reply(message.pwl_cid, PWL_MQ_ID_PREF, message.sender_id, PWL_CID_STATUS_OK, g_sim_carrier);
                } else {
                    send_message_reply(message.pwl_cid, PWL_MQ_ID_PREF, message.sender_id, PWL_CID_STATUS_ERROR, g_sim_carrier);
                }
                break;
            case PWL_CID_BACKUP_SN_IMEI:
                int status = PWL_CID_STATUS_ERROR;
                char *err_msg = "Backup SN/IMEI Error";
                if (strlen(message.content) > 0 && handle_sn_imei_backup_file(BACKUP_FILE_SAVE, message.content) == RET_OK) {
                    status = PWL_CID_STATUS_OK;
                    err_msg = "";
                }
                send_message_reply(message.pwl_cid, PWL_MQ_ID_PREF, message.sender_id, status, err_msg);
                break;
            case PWL_CID_GET_BACKUP_SN_IMEI:
                if (handle_sn_imei_backup_file(BACKUP_FILE_LOAD, NULL) != RET_OK) {
                    send_message_reply(message.pwl_cid, PWL_MQ_ID_PREF, message.sender_id, PWL_CID_STATUS_ERROR, "Get backup sn/imei Error!");
                } else {
                    send_message_reply(message.pwl_cid, PWL_MQ_ID_PREF, message.sender_id, PWL_CID_STATUS_OK, g_sn_imei);
                }
                break;
            /* CID request from myself */
            case PWL_CID_GET_FW_VER:
                if (message.status == PWL_CID_STATUS_OK && strlen(message.response) > 0)
                {
                    strcpy(g_fwver, message.response);
                    // PWL_LOG_DEBUG("g_fwver: %s", g_fwver);
                    split_fw_versions(message.response);
                }
                else
                    PWL_LOG_DEBUG("FW version abnormal, abort!");
                pthread_cond_signal(&g_cond);
                break;
            case PWL_CID_GET_PCIE_DEVICE_VERSION:
                if (g_device_type == PWL_DEVICE_TYPE_PCIE) {
                    if (DEBUG) PWL_LOG_DEBUG("PWL_CID_GET_PCIE_DEVICE_VERSION");
                    if (DEBUG) PWL_LOG_DEBUG("message.status: %d", message.status);
                    if (DEBUG) PWL_LOG_DEBUG("message.response: %s", message.response);
                    if ((message.status == PWL_CID_STATUS_OK || message.status == PWL_CID_STATUS_ERROR) &&
                        strlen(message.response) > 0 &&
                        strstr(message.response, "RMM")) {
                        split_pcie_device_versions(message.response);
                    }
                }
                pthread_cond_signal(&g_cond);
                break;
            case PWL_CID_GET_PCIE_AP_VERSION:
                if (g_device_type == PWL_DEVICE_TYPE_PCIE) {
                    if ((message.status == PWL_CID_STATUS_OK || message.status == PWL_CID_STATUS_ERROR) &&
                        strlen(message.response) > 0 &&
                        strstr(message.response, "APVERSION")) {

                        char *splitted_str;
                        splitted_str = strtok(message.response, "_");

                        if (splitted_str != NULL) {
                            while (splitted_str != NULL) {
                                splitted_str = strtok(NULL, "_");
                                if (splitted_str != NULL) {
                                    pcie_version_set(g_ap_version, splitted_str);
                                    g_ap_version[strcspn(g_ap_version, "\n")] = 0;
                                    PWL_LOG_DEBUG("AP Version [new]: %s", g_ap_version);
                                    break;
                                }
                            }
                        }
                    }
                }
                pthread_cond_signal(&g_cond);
                break;
            case PWL_CID_GET_PCIE_OP_VERSION:
                if (g_device_type == PWL_DEVICE_TYPE_PCIE ) {
                    if ((message.status == PWL_CID_STATUS_OK || message.status == PWL_CID_STATUS_ERROR) &&
                        strlen(message.response) > 0 &&
                        strstr(message.response, "OP.")) {

                        char *splitted_str;
                        splitted_str = strtok(message.response, " ");
                        while (splitted_str != NULL) {
                            splitted_str = strtok(NULL, " ");
                            if (splitted_str != NULL) {
                                pcie_version_set(g_op_version, splitted_str);
                                g_op_version[strcspn(g_op_version, "\n")] = 0;
                                PWL_LOG_DEBUG("OP Version: %s", g_op_version);
                                break;
                            }
                        }
                    }
                }
                pthread_cond_signal(&g_cond);
                break;
            case PWL_CID_GET_PCIE_OEM_VERSION:
                if (g_device_type == PWL_DEVICE_TYPE_PCIE) {
                    if ((message.status == PWL_CID_STATUS_OK || message.status == PWL_CID_STATUS_ERROR) &&
                        strlen(message.response) > 0 &&
                        strstr(message.response, "OEM.")) {

                        char *splitted_str;
                        splitted_str = strtok(message.response, " ");
                        while (splitted_str != NULL) {
                            splitted_str = strtok(NULL, " ");
                            if (splitted_str != NULL) {
                                pcie_version_set(g_oem_version, splitted_str);
                                g_oem_version[strcspn(g_oem_version, "\n")] = 0;
                                PWL_LOG_DEBUG("OEM Version: %s", g_oem_version);
                                break;
                            }
                        }
                    }
                }
                pthread_cond_signal(&g_cond);
                break;
            case PWL_CID_GET_PCIE_DPV_VERSION:
                if (g_device_type == PWL_DEVICE_TYPE_PCIE) {
                    if ((message.status == PWL_CID_STATUS_OK || message.status == PWL_CID_STATUS_ERROR) &&
                        strlen(message.response) > 0 &&
                        strstr(message.response, "DPV")) {

                        char *splitted_str;
                        splitted_str = strtok(message.response, " ");
                        while (splitted_str != NULL) {
                            splitted_str = strtok(NULL, " ");
                            if (splitted_str != NULL) {
                                pcie_version_set(g_dpv_version, splitted_str);
                                g_dpv_version[strcspn(g_dpv_version, "\n")] = 0;
                                PWL_LOG_DEBUG("DPV Version: %s", g_dpv_version);
                                break;
                            }
                        }
                    }
                }
                pthread_cond_signal(&g_cond);
                break;
            case PWL_CID_GET_PREF_CARRIER:
                if (message.status == PWL_CID_STATUS_OK) {
                    if (DEBUG) PWL_LOG_DEBUG("PREF Carrier: %s", message.response);
                    char *sub_result = strstr(message.response, "preferred carrier name: ");
                    char *config_result = sub_result ? strstr(message.response, "preferred config name") : NULL;
                    if (sub_result && config_result) {
                        int start_pos = sub_result - message.response + strlen("preferred carrier name:  ");
                        int end_pos = config_result - message.response;
                        int sub_str_size = end_pos - start_pos - 2;
                        // Guard against a malformed response producing a negative or
                        // oversized length (would make strncpy read/write wildly).
                        if (sub_str_size < 0)
                            sub_str_size = 0;
                        if (sub_str_size > (int)sizeof(g_pref_carrier) - 1)
                            sub_str_size = sizeof(g_pref_carrier) - 1;
                        strncpy(g_pref_carrier, &message.response[start_pos], sub_str_size);
                        g_pref_carrier[sub_str_size] = '\0';
                        // for (int n = 0; n < MAX_PREFERRED_CARRIER_NUMBER; n++) {
                        //     if (DEBUG) PWL_LOG_DEBUG("Compare: %s with %s", g_pref_carrier, g_preferred_carriers[n]);
                        //     if (strcasecmp(g_pref_carrier, g_preferred_carriers[n]) == 0)
                        //         g_pref_carrier_id = n;
                        // }
                        PWL_LOG_DEBUG("Preferred carrier: %s", g_pref_carrier);
                    } else {
                        PWL_LOG_ERR("Can't find preferred carrier!");
                    }
                }
                pthread_cond_signal(&g_cond);
                break;
            case PWL_CID_SET_PREF_CARRIER:
                if (message.status == PWL_CID_STATUS_OK) {
                    g_set_pref_carrier_ret = TRUE;
                    if (DEBUG) PWL_LOG_DEBUG("Set preferred carrier result: %s", message.response);
                }
                pthread_cond_signal(&g_cond);
                break;
            default:
                PWL_LOG_ERR("Unknown pwl cid: %d", message.pwl_cid);
                break;
        }
    }

    return NULL;
}

void split_pcie_device_versions(char *sw_version) {
    if (DEBUG) PWL_LOG_DEBUG("split_pcie_device_versions, input: %s", sw_version);
    char *splitted_str;
    char *temp;
    int index = 0;
    char full_version[MAX_PCIE_VERSION_LENGTH] = {0};

    if (sw_version == NULL || strlen(sw_version) <= 0) {
        PWL_LOG_ERR("sw_version abnormal, split failed!");
        return;
    }

    // Remove "SW VERSION"
    temp = strstr(sw_version, "RMM");
    if (DEBUG) {
        PWL_LOG_DEBUG("sw_version: %s", sw_version);
        PWL_LOG_DEBUG("temp: %s, index: %d, strlen: %ld", temp, index, strlen(sw_version));
    }
    if (temp) {
        index = temp - sw_version;
    } else {
        PWL_LOG_ERR("sw_version not include fw version, split failed!");
        return;
    }

    strncpy(full_version, sw_version+index, strlen(sw_version) - index);
    if(DEBUG) PWL_LOG_DEBUG("sw version: %s", full_version);

    // Split modem and ap version
    index = 0;
    splitted_str = strtok(full_version, "_");
    if (splitted_str != NULL)
        pcie_version_set(g_modem_version, splitted_str);

    while(splitted_str != NULL) {
        splitted_str = strtok(NULL, "_");
        if (splitted_str != NULL) {
            // If ap version can't get from new at command, then copy from here.
            if (strlen(g_ap_version) == 0) {
                PWL_LOG_DEBUG("[Notice] Copy ap version from old at command");
                pcie_version_set(g_ap_version, splitted_str);
                g_ap_version[strcspn(g_ap_version, "\n")] = 0;
            }
            break;
        }
    }
    PWL_LOG_DEBUG("modem version: %s", g_modem_version);
    PWL_LOG_DEBUG("ap version: %s", g_ap_version);
}

void split_fw_versions(char *fw_version) {
    char *splitted_str;
    char *version_array[4] = { NULL };
    int i = 0;

    PWL_LOG_DEBUG("fw version %s", fw_version);

    if (g_main_fw_version) {
        free(g_main_fw_version);
        g_main_fw_version = NULL;
    }
    if (g_ap_version) {
        free(g_ap_version);
        g_ap_version = NULL;
    }
    if (g_carrier_version) {
        free(g_carrier_version);
        g_carrier_version = NULL;
    }
    if (g_oem_version) {
        free(g_oem_version);
        g_oem_version = NULL;
    }

    splitted_str = strtok(fw_version, "_");
    while (i < 4)
    {
        version_array[i] = splitted_str;
        splitted_str = strtok(NULL, "_");
        i++;
    }

    if (version_array[0] != NULL && version_array[1] != NULL &&
        version_array[2] != NULL && version_array[3] != NULL) {
        g_main_fw_version = (char *) malloc(strlen(version_array[0]) + 1);
        g_ap_version = (char *) malloc(strlen(version_array[1]) + 1);
        g_carrier_version = (char *) malloc(strlen(version_array[2]) + 1);
        g_oem_version = (char *) malloc(strlen(version_array[3]) + 1);
        strcpy(g_main_fw_version, version_array[0]);
        strcpy(g_ap_version, version_array[1]);
        strcpy(g_carrier_version, version_array[2]);
        strcpy(g_oem_version, version_array[3]);
    }

    PWL_LOG_DEBUG("main fw version: %s", g_main_fw_version);
    PWL_LOG_DEBUG("ap version: %s", g_ap_version);
    PWL_LOG_DEBUG("carrier version: %s", g_carrier_version);
    PWL_LOG_DEBUG("oem version: %s", g_oem_version);
}

gint main() {
    /* Drop our queue on SIGTERM (stop, restart) so nothing stays in the
     * kernel. */
    pwl_mq_unlink_on_term(PWL_MQ_PATH_PREF);

    g_device_type = pwl_get_device_type_await();
    if (g_device_type == PWL_DEVICE_TYPE_UNKNOWN) {
        PWL_LOG_INFO("Unsupported device.");
        return 0;
    }
    pwl_mm_wait_settled(PWL_MM_SETTLE_WAIT_SEC);   // let ModemManager initialize the module first

    pwl_discard_old_messages(PWL_MQ_PATH_PREF);

    pwl_get_manufacturer(g_manufacturer, PWL_MAX_MFR_SIZE);
    if (DEBUG) PWL_LOG_DEBUG("Manufacturer: %s", g_manufacturer);
    pwl_get_skuid(g_skuid, PWL_MAX_SKUID_SIZE);
    if (DEBUG) PWL_LOG_DEBUG("SKU Number: %s", g_skuid);

    signal_callback_t signal_callback;

    signal_callback.callback_get_fw_version = signal_callback_get_fw_version;
    signal_callback.callback_sim_state_change = signal_callback_sim_state_change;

    registerSignalCallback(&signal_callback);


    gdbus_init();

    g_thread_unref(g_thread_new("msg_queue_thread", msg_queue_thread_func, NULL));

    while(!dbus_service_is_ready());

    if (gp_loop != NULL)
        g_main_loop_run(gp_loop);

    if (0 != gp_loop) {
        g_main_loop_quit(gp_loop);
        g_main_loop_unref(gp_loop);
    }

    return 0;
}
