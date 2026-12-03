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

#include <mqueue.h>
#include <fcntl.h>
#include <sys/file.h>
#include <time.h>
#include <stdio.h>
#include <ctype.h>
#include "common.h"
#include "log.h"
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <string.h>
#include <strings.h>

static pwl_device_type_t g_device_type = PWL_DEVICE_TYPE_UNKNOWN;
static char *g_subsysid;

gboolean g_is_iot_ssid = FALSE;
gboolean g_is_iot_fw = FALSE;
gboolean g_is_iot_pcie_device = FALSE;

// SSID tables, generated from Dell's spreadsheets by scripts/ssid_sync.py.
// Non-IOT entries come first, IOT entries after, so the category is a
// comparison against the start index. pwl_host_verify.c expands the same
// lists into their base64 form -- one source, two shapes.
#define IOT_START_INDEX          PWL_USB_IOT_START_INDEX
#define PCIE_IOT_START_INDEX     PWL_PCIE_IOT_START_INDEX

char *usb_devices[]  = { PWL_USB_SSID_LIST(PWL_SSID_PLAIN) };
char *pcie_devices[] = { PWL_PCIE_SSID_LIST(PWL_SSID_PLAIN) };

#define PWL_SSID_SKU_ROW(ssid, sku) { ssid, sku },
const SsidSkuMap ssid_sku_table[] = { PWL_SSID_SKU_TABLE(PWL_SSID_SKU_ROW) };
size_t ssid_sku_table_count = sizeof(ssid_sku_table) / sizeof(ssid_sku_table[0]);

gchar* usbid_info[] = {
    "413c:8217",
    "413c:8218",
    "413c:8219",
    //===IOT===
    "413c:81ea",
    "413c:81eb",
    "413c:81ec",
};
#define USBID_LIST_COUNT        (sizeof(usbid_info) / sizeof(usbid_info[0]))

gchar* pcieid_info[] = {
    "14c0:4d75",
    "14c0:0b5e",
    "14c0:0b63",
    "14c0:0b62",
    "14c0:0b68",
    "14C0:0B68",
    "14c0:0b64",
    "14c0:0b66",
    "14c0:0b65",
    "14c0:0b5f",
};
#define PCIEID_LIST_COUNT       (sizeof(pcieid_info) / sizeof(pcieid_info[0]))

// #define SUBSYS "1028:5933"
// Where the PCI devices are. The unit tests point this at a fake tree.
#ifndef PWL_SYSFS_PCI_DEVICES
#define PWL_SYSFS_PCI_DEVICES "/sys/bus/pci/devices"
#endif
static const char *SUBSYS_LIST[] = {
    "1028:5933",
    "1028:5966",
    NULL
};

gboolean pwl_discard_old_messages(const gchar *path) {
    pwl_mq_t mq;
    struct mq_attr attr;
    msg_buffer_t message;
    unsigned int msg_prio;
    int count = 0;

    // Open the message queue
    mq = pwl_mq_open(path, PWL_MQ_NONBLOCK);
    if (mq == (pwl_mq_t) - 1) {
        PWL_LOG_ERR("mq_open");
        return 0;
    }

    // Get the message queue attributes
    attr.mq_curmsgs = pwl_mq_count(mq);
    
    // Receive and discard old messages
    while (pwl_mq_receive(mq, &message, sizeof(message), PWL_MQ_NONBLOCK) > 0) {
        count++;
    }

    PWL_LOG_INFO("Discarded %d messages", count);

    // Close the message queue
    pwl_mq_close(mq);

    return 0;
}

gboolean get_host_info(const gchar *cmd, gchar *buff, gint buff_len) {
    // Cleared first: this returns TRUE even when the command produced no
    // output, and every caller then hands buff to filter_host_info_header(),
    // which runs strstr() over it. Without this that is a strstr() on
    // uninitialised stack -- it read past the buffer whenever dmidecode was
    // missing or refused, which is exactly the case the callers are there to
    // handle.
    memset(buff, 0, buff_len);

    FILE *fp = popen(cmd, "r");
    if (fp == NULL) {
        PWL_LOG_ERR("cmd error!!!");
        return FALSE;
    }

    if (fgets(buff, buff_len, fp) != NULL) {
        buff[strcspn(buff, "\n")] = 0;
    }

    pclose(fp);

    return TRUE;
}

gboolean filter_host_info_header(const gchar *header, gchar *info, gchar *buff, gint buff_len) {
    gchar* head = strstr(info, header);

    if (head != NULL) {
        gint info_len = strlen(head + strlen(header));

        if (info_len > 1 && buff_len >= (info_len + 1)) {
            strcpy(buff, head + strlen(header));
            return TRUE;
        } else {
            PWL_LOG_ERR("host info buffer error, %d, %d, %s", info_len, buff_len, info);
            return FALSE;
        }
    }
    return FALSE;
}

// One line out of a sysfs attribute, newline stripped. FALSE if the file is
// absent or empty.
static gboolean read_sysfs_line(const gchar *path, gchar *buff, gint buff_len) {
    FILE *fp = fopen(path, "r");

    if (fp == NULL)
        return FALSE;

    if (fgets(buff, buff_len, fp) == NULL) {
        fclose(fp);
        buff[0] = '\0';
        return FALSE;
    }
    fclose(fp);

    buff[strcspn(buff, "\n")] = '\0';

    return buff[0] != '\0';
}

// Same rule as the SKU below: prefer the world-readable sysfs node and keep
// dmidecode only as a fallback for kernels that do not export it.
void pwl_get_manufacturer(gchar *buff, gint buff_len) {
    memset(buff, 0, buff_len);

    if (read_sysfs_line(PWL_DMI_VENDOR_PATH, buff, buff_len))
        return;

    gchar manufacturer[INFO_BUFFER_SIZE];
    if (!get_host_info("dmidecode -t 1 | grep 'Manufacturer:'", manufacturer, INFO_BUFFER_SIZE)) {
        PWL_LOG_ERR("Get Manufacturer failed: %s unreadable and dmidecode did not run",
                    PWL_DMI_VENDOR_PATH);
    } else {
        if (!filter_host_info_header("Manufacturer: ", manufacturer, buff, buff_len)) {
            PWL_LOG_ERR("Get Manufacturer info failed!");
        }
    }
}

/*
 * The SKU decides which firmware a machine is offered, so reading it must not
 * depend on anything outside the package.
 *
 * The kernel already exports the field: /sys/class/dmi/id/product_sku, mode
 * 0444, readable by anyone, no external tool involved. (Its neighbour
 * /sys/firmware/dmi/tables/DMI is 0400 -- this one is not.) dmidecode is a
 * subprocess that has to be installed on the host and needs root to reach
 * the raw table.
 *
 * dmidecode stays as the fallback for a host whose kernel does not export the
 * file, so this can only add machines that work, never remove any.
 */
void pwl_get_skuid(gchar *buff, gint buff_len) {
    memset(buff, 0, buff_len);

    if (read_sysfs_line(PWL_DMI_SKU_PATH, buff, buff_len))
        return;

    gchar skuid[INFO_BUFFER_SIZE];
    if (!get_host_info("dmidecode -t 1 | grep 'SKU Number:'", skuid, INFO_BUFFER_SIZE)) {
        PWL_LOG_ERR("Get SKU Number failed: %s unreadable and dmidecode did not run",
                    PWL_DMI_SKU_PATH);
    } else {
        if (!filter_host_info_header("SKU Number: ", skuid, buff, buff_len)) {
            PWL_LOG_ERR("Get SKU Number info failed! (dmidecode output: '%s')", skuid);
        }
    }
}

int get_fwupdate_subsysid(char *subsysid) {
    if (g_subsysid == NULL) {
        PWL_LOG_ERR("SUBSYS error");
        return RET_FAILED;
    }
    char *token;
    char vid[5] = {0};
    char pid[5] = {0};
    char id_buffer[20] = {0};
    strcpy(id_buffer, g_subsysid);
    if (DEBUG) PWL_LOG_DEBUG("[Notice] id_buffer: %s", id_buffer);

    token = strtok(id_buffer, ":");
    if (token == NULL) {
        if (DEBUG) PWL_LOG_ERR("[Notice] Split token is NULL, id_buffer: %s", id_buffer);
        strcpy(subsysid, "default");
        return RET_OK;
    }
    if (strlen(token) > 0) 
        strncpy(vid, token, 4);
    if (DEBUG) PWL_LOG_DEBUG("[Notice] id_buffer: %s, vid: %s", id_buffer, vid);
    while(token != NULL) {
        token = strtok(NULL, ":");
        if (token != NULL) {
            if (strlen(token) > 0) {
                strncpy(pid, token, 4);
                break;
            }
        } else {
            break;
        }
    }
    if (DEBUG) PWL_LOG_DEBUG("[Notice] id_buffer: %s, pid: %s", id_buffer, pid);
    sprintf(subsysid, "%s%s", pid, vid);
    return RET_OK;
}

// USB presence check straight from sysfs: /sys/bus/usb/devices/<dev>/idVendor
// and idProduct hold the 4-hex-digit ids the kernel enumerated. This replaces
// `lsusb | grep vid:pid`, which needs the usbutils binary on PATH (absent
// inside a snap) and a shell for every probe. Read access to /sys/bus/usb is
// what the strict snap's hardware-observe interface grants (snap_strict G4).
static gboolean usb_device_present_sysfs(const gchar *vidpid) {
    gchar want_vid[5] = {0}, want_pid[5] = {0};
    if (sscanf(vidpid, "%4[0-9a-fA-F]:%4[0-9a-fA-F]", want_vid, want_pid) != 2)
        return FALSE;

    DIR *d = opendir("/sys/bus/usb/devices");
    if (d == NULL)
        return FALSE;

    gboolean found = FALSE;
    struct dirent *e;
    while (!found && (e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.' || strncmp(e->d_name, "usb", 3) == 0 || strchr(e->d_name, ':'))
            continue;   // roots hubs and interface nodes carry no idVendor

        gchar path[PATH_MAX], vid[16] = {0}, pid[16] = {0};
        FILE *fp;

        snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/idVendor", e->d_name);
        fp = fopen(path, "r");
        if (fp == NULL) continue;
        if (fgets(vid, sizeof(vid), fp) == NULL) { fclose(fp); continue; }
        fclose(fp);

        snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/idProduct", e->d_name);
        fp = fopen(path, "r");
        if (fp == NULL) continue;
        if (fgets(pid, sizeof(pid), fp) == NULL) { fclose(fp); continue; }
        fclose(fp);

        vid[strcspn(vid, "\n")] = 0;
        pid[strcspn(pid, "\n")] = 0;
        if (strcasecmp(vid, want_vid) == 0 && strcasecmp(pid, want_pid) == 0)
            found = TRUE;
    }
    closedir(d);
    return found;
}

// One sysfs attribute of a PCI device, "0x14c0\n" -> "14c0". FALSE when it
// cannot be read.
static gboolean pci_attr_hex(const char *dir, const char *name, char *out, size_t len) {
    gchar path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s/%s", PWL_SYSFS_PCI_DEVICES, dir, name);
    FILE *fp = fopen(path, "r");
    if (fp == NULL)
        return FALSE;
    gchar raw[16] = {0};
    if (fgets(raw, sizeof(raw), fp) == NULL) { fclose(fp); return FALSE; }
    fclose(fp);
    raw[strcspn(raw, "\n")] = 0;
    const char *hex = (strncasecmp(raw, "0x", 2) == 0) ? raw + 2 : raw;
    if (hex[0] == '\0' || strlen(hex) >= len)
        return FALSE;
    strcpy(out, hex);
    return TRUE;
}

// PCIe: the module with this "vendor:device" is on the bus and its subsystem
// id is one we ship firmware for (SUBSYS_LIST). Sysfs only: the lspci +
// udevadm pair this replaced is not inside a strict snap, and
// hardware-observe grants exactly these attributes (snap_strict P1).
// Remembers the subsystem id for get_fwupdate_subsysid().
static gboolean pcie_device_present_sysfs(const char *want_id) {
    DIR *d = opendir(PWL_SYSFS_PCI_DEVICES);
    if (d == NULL)
        return FALSE;

    gboolean found = FALSE;
    struct dirent *e;
    while (!found && (e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        gchar vid[8], did[8], svid[8], sdid[8], id[20], subsys[20];
        if (!pci_attr_hex(e->d_name, "vendor", vid, sizeof(vid)) ||
            !pci_attr_hex(e->d_name, "device", did, sizeof(did)))
            continue;
        snprintf(id, sizeof(id), "%s:%s", vid, did);
        if (strcasecmp(id, want_id) != 0)
            continue;
        if (!pci_attr_hex(e->d_name, "subsystem_vendor", svid, sizeof(svid)) ||
            !pci_attr_hex(e->d_name, "subsystem_device", sdid, sizeof(sdid)))
            continue;
        snprintf(subsys, sizeof(subsys), "%s:%s", svid, sdid);
        if (DEBUG) PWL_LOG_DEBUG("[Notice] %s is %s, subsystem %s", e->d_name, id, subsys);
        for (int i = 0; SUBSYS_LIST[i] != NULL; i++) {
            if (strncasecmp(subsys, SUBSYS_LIST[i], strlen(SUBSYS_LIST[i])) == 0) {
                if (g_subsysid == NULL) {
                    g_subsysid = malloc(20);
                    memset(g_subsysid, 0, 20);
                    strcpy(g_subsysid, subsys);
                    if (DEBUG) PWL_LOG_DEBUG("[Notice] g_subsysid: %s", g_subsysid);
                }
                found = TRUE;
                break;
            }
        }
    }
    closedir(d);
    return found;
}

gboolean pwl_module_device_id_exist(pwl_device_type_t type, gchar *id) {
    if (type == PWL_DEVICE_TYPE_USB)
        return usb_device_present_sysfs(id);
    return pcie_device_present_sysfs(id);
}

int get_fw_main_version(const char *input) {
    char *copy = strdup(input);
    char *token = strtok(copy, "_");
    int index = 0, version = -1;

    while (token != NULL) {
        if (index == 1) {
            char *subtoken = strtok(token, ".");
            int subindex = 0;
            while (subtoken != NULL) {
                if (subindex == 2) {
                    version = atoi(subtoken);
                    break;
                }
                subtoken = strtok(NULL, ".");
                subindex++;
            }
            break;
        }
        token = strtok(NULL, "_");
        index++;
    }
    free(copy);
    return version;
}

gboolean is_iot_image(const char *image) {
    int version = -1;
    version = get_fw_main_version(image);
    PWL_LOG_DEBUG("Image ver: %d", version);
    if (version >= 50) return TRUE;
    else return FALSE;
}

/*
 * IOT category of the firmware the module is running, asked over AT.
 *
 * Returns PWL_IOT_YES, PWL_IOT_NO, or PWL_IOT_UNKNOWN when the module did
 * not answer (no response, no OK, or a version string that does not parse).
 * The distinction matters: right after the module re-enumerates the AT
 * channel is not up yet, and a caller that compares the answer with the
 * machine's SKU category must not read "no answer" as "non-IOT" -- on an
 * IOT machine that turned into "SKU & FW not match" and aborted the FCC
 * unlock, after which ModemManager left the module in low power where it
 * answers no AT at all (WCL, 2026-09-21 and 2026-09-23).
 */
int pwl_module_fw_category() {
    gchar *response = NULL;
    int result = PWL_IOT_UNKNOWN;
    if (pwl_set_command("at*bfwver", &response)) {
        if (response != NULL && strstr(response, "OK") != NULL) {
            if (DEBUG) PWL_LOG_DEBUG("fwver: %s", response);

            // Split version from at response
            int version = get_fw_main_version(response);
            if (DEBUG) PWL_LOG_DEBUG("fw main version: %d", version);
            if (version >= 50)
                result = PWL_IOT_YES;
            else if (version >= 0)
                result = PWL_IOT_NO;
        }
    }
    if (response) {
        free(response);
    }
    if (result != PWL_IOT_UNKNOWN)
        g_is_iot_fw = (result == PWL_IOT_YES);
    return result;
}

// Kept for callers that only want the last definite answer; a failed read
// leaves the previous value in place. New code should use
// pwl_module_fw_category() and handle PWL_IOT_UNKNOWN.
gboolean is_iot_module_fw() {
    pwl_module_fw_category();
    return g_is_iot_fw;
}

gboolean is_iot_pcie_device() {
    return g_is_iot_pcie_device;
}

gboolean is_iot_ssid() {
    return g_is_iot_ssid;
}

pwl_device_type_t pwl_get_device_type() {
    gchar skuid[PWL_MAX_SKUID_SIZE];

    if (g_device_type != PWL_DEVICE_TYPE_UNKNOWN)
        return g_device_type;

    pwl_get_skuid(skuid, PWL_MAX_SKUID_SIZE);
    if (DEBUG) PWL_LOG_DEBUG("SKU Number: %s", skuid);

    size_t usb_count = sizeof(usb_devices) / sizeof(usb_devices[0]);
    for (int i = 0; i < usb_count; i++) {
        if (strncmp(skuid, usb_devices[i], strlen(usb_devices[i])) == 0) {
            for (gint j = 0; j < USBID_LIST_COUNT; j++) {
                if (pwl_module_device_id_exist(PWL_DEVICE_TYPE_USB, usbid_info[j])) {
                    PWL_LOG_INFO("Device type usb");
                    g_device_type = PWL_DEVICE_TYPE_USB;
                    
                    // Check if IOT SSID
                    if (i >= IOT_START_INDEX)
                        g_is_iot_ssid = TRUE;
                    else
                        g_is_iot_ssid = FALSE;

                    return PWL_DEVICE_TYPE_USB;
                }
            }
        }
    }

    size_t pcie_count = sizeof(pcie_devices) / sizeof(pcie_devices[0]);
    for (int i = 0; i < pcie_count; i++) {
        if (strncmp(skuid, pcie_devices[i], strlen(pcie_devices[i])) == 0) {
            for (gint j = 0; j < PCIEID_LIST_COUNT; j++) {
                if (pwl_module_device_id_exist(PWL_DEVICE_TYPE_PCIE, pcieid_info[j])) {
                    PWL_LOG_INFO("Device type pcie");
                    g_device_type = PWL_DEVICE_TYPE_PCIE;

                    // Check if IOT SSID
                    if (i >= PCIE_IOT_START_INDEX)
                        g_is_iot_pcie_device = TRUE;
                    else
                        g_is_iot_pcie_device = FALSE;

                    return PWL_DEVICE_TYPE_PCIE;
                }
            }
        }
    }

    if (DEBUG) PWL_LOG_INFO("Device type unknown");
    return PWL_DEVICE_TYPE_UNKNOWN;
}

// The machine's SKU is in one of our tables, whether or not the module is
// on the bus yet.
static gboolean pwl_sku_supported() {
    gchar skuid[PWL_MAX_SKUID_SIZE];
    size_t i;

    pwl_get_skuid(skuid, PWL_MAX_SKUID_SIZE);
    if (skuid[0] == '\0')
        return FALSE;
    for (i = 0; i < sizeof(usb_devices) / sizeof(usb_devices[0]); i++)
        if (strncmp(skuid, usb_devices[i], strlen(usb_devices[i])) == 0)
            return TRUE;
    for (i = 0; i < sizeof(pcie_devices) / sizeof(pcie_devices[0]); i++)
        if (strncmp(skuid, pcie_devices[i], strlen(pcie_devices[i])) == 0)
            return TRUE;
    return FALSE;
}

/*
 * Wait for the module to enumerate.
 *
 * A module that was rebooted with the host while it applied a new firmware
 * finishes that update first and only then appears on the bus: 124 s and
 * 127 s after boot (WCL, 2026-10-12). Giving up after 60 s ended fwupdate,
 * madpt and pref with exit 0, which Restart=on-failure never restarts, so
 * that boot ran no version check and logged nothing but "Unsupported
 * device.". On a machine whose SKU is in our tables keep waiting; only a
 * SKU we do not support gives up, as before, after 60 s.
 */
#define PWL_DEVICE_WAIT_POLL_SEC        2
#define PWL_DEVICE_WAIT_UNSUPPORTED_SEC 60
#define PWL_DEVICE_WAIT_LOG_SEC         300

pwl_device_type_t pwl_get_device_type_await() {
    pwl_device_type_t type = PWL_DEVICE_TYPE_UNKNOWN;
    gint waited = 0;
    gint next_report = PWL_DEVICE_WAIT_UNSUPPORTED_SEC;

    while (TRUE) {
        type = pwl_get_device_type();
        if (type != PWL_DEVICE_TYPE_UNKNOWN) {
            if (waited >= PWL_DEVICE_WAIT_UNSUPPORTED_SEC)
                PWL_LOG_INFO("Module found after %d s", waited);
            return type;
        }
        if (waited >= next_report) {
            if (!pwl_sku_supported())
                return PWL_DEVICE_TYPE_UNKNOWN;
            PWL_LOG_INFO("Module not found after %d s, still waiting (supported SKU)", waited);
            next_report = waited + PWL_DEVICE_WAIT_LOG_SEC;
        }
        g_usleep(1000*1000*PWL_DEVICE_WAIT_POLL_SEC);
        waited += PWL_DEVICE_WAIT_POLL_SEC;
    }
}

gboolean cond_wait(pthread_mutex_t *mutex, pthread_cond_t *cond, gint wait_time) {
    pthread_mutex_unlock(mutex);
    pthread_mutex_lock(mutex);
    struct timespec timeout;
    clock_gettime(CLOCK_REALTIME, &timeout);
    timeout.tv_sec += wait_time;

    int result = pthread_cond_timedwait(cond, mutex, &timeout);

    // Always release the mutex, on both the success and timeout/error paths.
    // Returning while still holding it (the previous behaviour on timeout)
    // could deadlock the next cond_wait() caller.
    pthread_mutex_unlock(mutex);

    if (result == ETIMEDOUT || result != 0) {
        if (DEBUG) PWL_LOG_ERR("timed out or error!!!");
        return FALSE;
    }

    return TRUE;
}

// Copy `content` into a request. Returns FALSE and copies nothing when it
// does not fit: a cut string must not be sent, a cut SN/IMEI backup is
// worse than no backup.
gboolean pwl_msg_set_content(msg_buffer_t *message, const char *content) {
    if (content == NULL) {
        PWL_LOG_ERR("request content is NULL");
        return FALSE;
    }
    size_t len = strlen(content);
    if (len >= sizeof(message->content)) {
        PWL_LOG_ERR("request content is %zu characters, the limit is %zu",
                    len, sizeof(message->content) - 1);
        return FALSE;
    }
    memcpy(message->content, content, len + 1);
    return TRUE;
}

void send_message_reply(uint32_t cid,
                        uint32_t sender_id,
                        uint32_t dest_id,
                        pwl_cid_status_t status,
                        char *msg) {
    pwl_mq_t mq;
    // Every send opened the queue and never closed it. One descriptor per
    // message, and a daemon that retries reaches the 1024 limit in about two
    // minutes -- after which it cannot open a file, run a command, or send
    // anything, and every symptom looks like something else.
    mq = pwl_mq_open(PWL_MQ_PATH(dest_id), 0);
    if (mq == (pwl_mq_t) -1) {
        PWL_LOG_ERR("mq_open %s failed: %s", PWL_MQ_PATH(dest_id), strerror(errno));
        return;
    }

    // message to be sent
    msg_buffer_t message;
    message.pwl_cid = cid;
    message.sender_id = sender_id;
    message.status = status;
    // Bounded: response is PWL_MQ_MAX_RESP bytes and msg comes from the
    // module (versions, carrier names); a longer one is cut, not written
    // past the end of the message
    g_strlcpy(message.response, msg, sizeof(message.response));

    if (DEBUG) {
        PWL_LOG_DEBUG("Sending reply msg to %s for cid (%d) %s, status %s (%s)",
                      PWL_MQ_PATH(dest_id),
                      message.pwl_cid, cid_name[message.pwl_cid],
                      cid_status_name[message.status],
                      message.response);
    } else {
        PWL_LOG_DEBUG("Sending reply msg to %s for cid (%d) %s, status %s",
                      PWL_MQ_PATH(dest_id),
                      message.pwl_cid, cid_name[message.pwl_cid],
                      cid_status_name[message.status]);
    }

    // msgsnd to send message
    if (pwl_mq_send(mq, &message, sizeof(message), 0) != 0)
        PWL_LOG_ERR("request cid %s not sent: %s", cid_name[cid], strerror(errno));
    pwl_mq_close(mq);
}

void print_message_info(msg_buffer_t* message) {
    if (DEBUG) {
        PWL_LOG_DEBUG("Msg recv from %s for cid (%d) %s, status %s (%s)",
                      PWL_MQ_PATH(message->sender_id),
                      message->pwl_cid, cid_name[message->pwl_cid],
                      cid_status_name[message->status],
                      (message->status == PWL_CID_STATUS_NONE) ? "" : message->response);
    } else {
        PWL_LOG_DEBUG("Msg recv from %s for cid (%d) %s, status %s",
                      PWL_MQ_PATH(message->sender_id),
                      message->pwl_cid, cid_name[message->pwl_cid],
                      cid_status_name[message->status]);
    }
}

gboolean pwl_find_mbim_port(gchar *port_buff_ptr, guint32 port_buff_size) {

    FILE *fp = NULL;
    pwl_device_type_t type = pwl_get_device_type();
    if (type == PWL_DEVICE_TYPE_USB) {
        fp = popen("find /dev/ -name cdc-wdm*", "r");
    } else if (type == PWL_DEVICE_TYPE_PCIE) {
        fp = popen("find /dev/ -name wwan0mbim*", "r");
    }

    if (fp == NULL) {
        if (DEBUG) PWL_LOG_ERR("find port cmd error!!!");
        return FALSE;
    }

    char buffer[50];
    memset(buffer, 0, sizeof(buffer));
    char *ret = fgets(buffer, sizeof(buffer), fp);
    pclose(fp);

    buffer[strcspn(buffer, "\n")] = 0;

    if ((strlen(buffer) + 1) > port_buff_size) {
        PWL_LOG_ERR("port buffer size %d not enough!!!", port_buff_size);
        return FALSE;
    }

    if (strlen(buffer) <= 0)
        return FALSE;

    strncpy(port_buff_ptr, buffer, port_buff_size - 1);
    port_buff_ptr[port_buff_size - 1] = '\0';

    return TRUE;
}

#define PWL_CMD_SET     "mbimcli -d %s -p --compal-query-at-command=\"%s\""

gboolean pwl_set_command(const gchar *command, gchar **response) {
    if (DEBUG) PWL_LOG_DEBUG("Set mbim command: %s", command);

    gchar port[20];
    memset(port, 0, sizeof(port));
    if (!pwl_find_mbim_port(port, sizeof(port))) {
        PWL_LOG_ERR("pwl find mbim port fail!");
        return FALSE;
    }

    gchar cmd[strlen(PWL_CMD_SET) + strlen(port) + strlen(command) + 1];
    memset(cmd, 0, sizeof(cmd));
    sprintf(cmd, PWL_CMD_SET, port, command);
    if (DEBUG) PWL_LOG_DEBUG("%s", cmd);

    FILE *fp = popen(cmd, "r");
    if (fp == NULL) {
        PWL_LOG_ERR("Set cmd error!!!");
        return FALSE;
    }

    gchar buff[PWL_MQ_MAX_RESP];
    memset(buff, 0, sizeof(buff));
    gchar line[100];
    memset(line, 0, sizeof(line));

    // Bounded: what does not fit in buff is dropped, not written past it.
    gboolean cut = FALSE;
    while (fgets(line, sizeof(line), fp) != NULL) {
        //if (DEBUG) PWL_LOG_DEBUG("query resp: %s", line);
        if (g_strlcat(buff, line, sizeof(buff)) >= sizeof(buff))
            cut = TRUE;
    }
    if (cut)
        PWL_LOG_ERR("Command response longer than %zu bytes, cut", sizeof(buff) - 1);
    pclose(fp);

    if (DEBUG) PWL_LOG_DEBUG("Response(%ld): %s", strlen(buff), buff);

    if (strlen(buff) > 0) {
        *response = (gchar *)malloc(strlen(buff) + 1);
        if (*response == NULL) {
            PWL_LOG_ERR("Command response malloc failed!!");
            return FALSE;
        }
        memset(*response, 0, strlen(buff) + 1);
        memcpy(*response, buff, strlen(buff));
    } else {
        return FALSE;
    }

    return TRUE;
}

gboolean pwl_set_command_available() {
    gboolean available = FALSE;

    gchar *response = NULL;
    if (pwl_set_command("AT", &response)) {
        if (response != NULL && strstr(response, "OK") != NULL) {
            available = TRUE;
        }
    } else {
        return available;
    }
    if (response) {
        free(response);
    }

    return available;
}

// ---- status files ----------------------------------------------------------
// fw_update_status, bootup_status and esim_profile_remove_status hold
// "key=value" lines. Several daemons, and several threads of one daemon,
// read and write them.
//
// A change used to be: read the file, open it again with "w" (which empties
// it), write it back. A reader in between found an empty file and took every
// value as 0, a second writer in between wrote back only its own key, and
// two changes at the same time lost one of them. Power lost in between left
// the file empty.
//
// Now a change is made under a lock, and the new content replaces the file
// in one step (written beside it, then renamed over it). A reader needs no
// lock: it sees the whole old file or the whole new one. The lock is on a
// file of its own, "<file>.lock": the rename gives the status file a new
// inode each time, so a lock on the status file itself would not hold.
// flock() also keeps two threads of one process apart, because every call
// opens the lock file again.

// Returns the lock's descriptor, or -1. status_unlock() releases it.
static int status_lock(const char *path) {
    g_autofree gchar *lock = g_strdup_printf("%s.lock", path);
    int fd = open(lock, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) {
        PWL_LOG_ERR("Can't open %s: %s", lock, strerror(errno));
        return -1;
    }
    while (flock(fd, LOCK_EX) != 0) {
        if (errno == EINTR)
            continue;
        PWL_LOG_ERR("Can't lock %s: %s", lock, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static void status_unlock(int fd) {
    if (fd >= 0)
        close(fd);   // closing the descriptor drops the lock
}

// Replace PATH with CONTENT in one step. The caller holds the lock.
static int status_replace(const char *path, const char *content) {
    g_autofree gchar *tmp = g_strdup_printf("%s.tmp", path);
    size_t len = strlen(content);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);

    if (fd < 0) {
        PWL_LOG_ERR("Can't create %s: %s", tmp, strerror(errno));
        return -1;
    }
    for (size_t done = 0; done < len; ) {
        ssize_t n = write(fd, content + done, len - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            PWL_LOG_ERR("Can't write %s: %s", tmp, strerror(errno));
            close(fd);
            unlink(tmp);
            return -1;
        }
        done += (size_t) n;
    }
    // On disk before the rename, or a power cut could leave the new name
    // pointing at an empty file.
    int synced = fsync(fd);
    int sync_errno = errno;
    int closed = close(fd);   // always, also after a failed fsync
    if (synced != 0 || closed != 0) {
        PWL_LOG_ERR("Can't finish %s: %s", tmp, strerror(synced != 0 ? sync_errno : errno));
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {
        PWL_LOG_ERR("Can't replace %s: %s", path, strerror(errno));
        unlink(tmp);
        return -1;
    }
    return 0;
}

// Create PATH with CONTENT unless it is already there. 0 when the file
// exists afterwards.
int pwl_status_file_init(const char *path, const char *content) {
    int ret = 0;
    int lock;

    // Already there: nothing to do, and no lock needed. This is the usual
    // case, and it must not fail because the lock file cannot be made.
    if (access(path, F_OK) == 0)
        return 0;
    lock = status_lock(path);
    if (lock < 0)
        return -1;
    // Looked at again under the lock: another daemon may have created it
    // in between.
    if (access(path, F_OK) != 0)
        ret = status_replace(path, content);
    status_unlock(lock);
    return ret;
}

// Set KEY in PATH. With ADD the value is added to what the file holds (a
// key that is not there counts as 0); the read and the write are one step,
// so two daemons counting on the same key lose nothing. A key that is not
// in the file is appended. RESULT, when not NULL, gets the value written.
static int status_file_change(const char *path, const char *key, int value,
                              gboolean add, int *result) {
    g_autofree gchar *old = NULL;
    g_autoptr(GString) out = g_string_new(NULL);
    gboolean found = FALSE;
    int ret;
    int lock = status_lock(path);

    if (lock < 0)
        return -1;
    if (!g_file_get_contents(path, &old, NULL, NULL)) {
        PWL_LOG_ERR("Can't read %s", path);
        status_unlock(lock);
        return -1;
    }
    g_auto(GStrv) lines = g_strsplit(old, "\n", -1);
    for (int i = 0; lines[i] != NULL; i++) {
        if (lines[i][0] == '\0')
            continue;
        if (strstr(lines[i], key) != NULL) {
            if (add) {
                const char *eq = strchr(lines[i], '=');
                value += eq ? atoi(eq + 1) : 0;
                add = FALSE;   // a second line with the key gets the same value
            }
            g_string_append_printf(out, "%s=%d\n", key, value);
            found = TRUE;
        } else {
            g_string_append_printf(out, "%s\n", lines[i]);
        }
    }
    if (!found)
        g_string_append_printf(out, "%s=%d\n", key, value);
    ret = status_replace(path, out->str);
    status_unlock(lock);
    if (ret == 0 && result != NULL)
        *result = value;
    return ret;
}

int pwl_status_file_set(const char *path, const char *key, int value) {
    return status_file_change(path, key, value, FALSE, NULL);
}

int pwl_status_file_add(const char *path, const char *key, int delta, int *result) {
    return status_file_change(path, key, delta, TRUE, result);
}

int fw_update_status_init() {
    return pwl_status_file_init(FW_UPDATE_STATUS_RECORD,
                                "Find_fastboot_retry_count=0\n"
                                "Wait_modem_port_retry_count=0\n"
                                "Wait_at_port_retry_count=0\n"
                                "Fw_update_retry_count=0\n"
                                "Do_hw_reset_count=0\n"
                                "Need_retry_fw_update=0\n"
                                "jp_fcc_config_count=0\n"
                                "Sim_insert_pending=0\n");
}

int set_fw_update_status_value(char *key, int value) {
    return pwl_status_file_set(FW_UPDATE_STATUS_RECORD, key, value);
}

// Add DELTA to KEY in one step; RESULT gets the new value (may be NULL).
int add_fw_update_status_value(char *key, int delta, int *result) {
    return pwl_status_file_add(FW_UPDATE_STATUS_RECORD, key, delta, result);
}

int get_fw_update_status_value(char *key, int *result) {
    FILE *fp = NULL;
    char line[STATUS_LINE_LENGTH];
    char *temp_pos = NULL;
    // 0 when the key is not in the file (one added after the file was
    // created); 12 bytes hold any int, e.g. a carrier id.
    char value[12] = {0};

    fp = fopen(FW_UPDATE_STATUS_RECORD, "r");
    if (fp == NULL) {
        PWL_LOG_ERR("Open fw_status file error!");
        return -1;
    }

    while (fgets(line, STATUS_LINE_LENGTH, fp) != NULL) {
        if (strstr(line, key)) {
            temp_pos = strchr(line, '=');
            if (temp_pos == NULL)
                continue;
            ++temp_pos;
            // Bounded: a value longer than the buffer is cut, not copied
            // past its end; the line end (CRLF or LF) is dropped.
            memset(value, 0, sizeof(value));
            strncpy(value, temp_pos, sizeof(value) - 1);
            value[strcspn(value, "\r\n")] = '\0';
        }
    }
    // PWL_LOG_DEBUG("value: %s\n", value);
    *result = atoi(value);
    fclose(fp);
    return 0;
}

int esim_profile_remove_status_init() {
    return pwl_status_file_init(ESIM_PROFILE_REMOVE_RECORD,
                                "Testprofile_Delete_Counter=0\n"
                                "Testprofile_Delete_Done=0\n");
}

int set_esim_profile_remove_status_value(char *key, int value) {
    return pwl_status_file_set(ESIM_PROFILE_REMOVE_RECORD, key, value);
}

int get_esim_profile_remove_status_value(char *key, int *result) {
    FILE *fp = NULL;
    char line[STATUS_LINE_LENGTH];
    char *temp_pos = NULL;
    char value[5] = {0};

    fp = fopen(ESIM_PROFILE_REMOVE_RECORD, "r");
    if (fp == NULL) {
        PWL_LOG_ERR("Open esim profile remove status file error!");
        return -1;
    }

    while (fgets(line, STATUS_LINE_LENGTH, fp) != NULL) {
        if (strstr(line, key)) {
            temp_pos = strchr(line, '=');
            if (temp_pos == NULL)
                continue;
            ++temp_pos;
            strncpy(value, temp_pos, sizeof(value) - 1);
            value[sizeof(value) - 1] = '\0';
            value[strcspn(value, "\r\n")] = '\0';
        }
    }
    // PWL_LOG_DEBUG("value: %s\n", value);
    *result = atoi(value);
    fclose(fp);
    return 0;
}

int bootup_status_init() {
    return pwl_status_file_init(BOOTUP_STATUS_RECORD,
                                "Bootup_failure_count=0\n"
                                "esim_enable=1\n");
}

int set_bootup_status_value(char *key, int value) {
    return pwl_status_file_set(BOOTUP_STATUS_RECORD, key, value);
}

int get_bootup_status_value(char *key, int *result) {
    FILE *fp = NULL;
    char line[STATUS_LINE_LENGTH];
    char *temp_pos = NULL;
    char value[5] = {0};

    fp = fopen(BOOTUP_STATUS_RECORD, "r");
    if (fp == NULL) {
        PWL_LOG_ERR("Open bootup state record file error!");
        return -1;
    }

    while (fgets(line, STATUS_LINE_LENGTH, fp) != NULL) {
        if (strstr(line, key)) {
            temp_pos = strchr(line, '=');
            if (temp_pos == NULL)
                continue;
            ++temp_pos;
            strncpy(value, temp_pos, sizeof(value) - 1);
            value[sizeof(value) - 1] = '\0';
            value[strcspn(value, "\r\n")] = '\0';
        }
    }
    // PWL_LOG_DEBUG("value: %s\n", value);
    *result = atoi(value);
    fclose(fp);
    return 0;
}

int read_config_from_file(char *file_name, char*key, int *result) {
    FILE *fp = NULL;
    char line[STATUS_LINE_LENGTH];
    char *temp_pos = NULL;
    char value[5] = {0};

    fp = fopen(file_name, "r");
    if (fp == NULL) {
        PWL_LOG_ERR("Open file error!");
        return RET_FAILED;
    }
    while (fgets(line, STATUS_LINE_LENGTH, fp) != NULL) {
        if (strstr(line, key)) {
            temp_pos = strchr(line, '=');
            if (temp_pos == NULL)
                continue;
            ++temp_pos;
            strncpy(value, temp_pos, sizeof(value) - 1);
            value[sizeof(value) - 1] = '\0';
            value[strcspn(value, "\r\n")] = '\0';
        }
    }
    // PWL_LOG_DEBUG("value: %s\n", value);
    *result = atoi(value);
    fclose(fp);
    return RET_OK;
}

int count_int_length(unsigned x) {
    if (x >= 1000000000) return 10;
    if (x >= 100000000)  return 9;
    if (x >= 10000000)   return 8;
    if (x >= 1000000)    return 7;
    if (x >= 100000)     return 6;
    if (x >= 10000)      return 5;
    if (x >= 1000)       return 4;
    if (x >= 100)        return 3;
    if (x >= 10)         return 2;
    return 1;
}

int remove_folder(char *path) {
    FILE *fp;
    char *ret;
    char command[128] = {0};
    if (snprintf(command, sizeof(command), "rm -rf %s", path) >= (int)sizeof(command)) {
        PWL_LOG_ERR("Path too long to remove: %s", path);
        return RET_FAILED;
    }

    PWL_LOG_DEBUG("Remove %s", path);
    fp = popen(command, "r");
    if (fp == NULL) {
        PWL_LOG_ERR("Remove folder error!");
        return RET_FAILED;
    }
    char buffer[MAX_FW_PACKAGE_PATH_LEN] = {0};
    ret = fgets(buffer, sizeof(buffer), fp);
    pclose(fp);
    return RET_OK;
}

void trim_string(char *string) {
    char *start = string;
    char *end;

    // Remove left space
    while (*start && isspace((unsigned char)*start)) {
        start++;
    }

    // Handle all-space string
    if (*start == '\0') {
        string[0] = '\0';
        return;
    }

    // Find last non-space character
    end = start + strlen(start) - 1;
    while (end > start && isspace((unsigned char)*end)) {
        end--;
    }

    *(end + 1) = '\0';

    // Shift trimmed string to buffer start
    memmove(string, start, end - start + 2);
}

int split_backup_sn_imei(const char *input, char *sn, char *imei) {
    const char *sep = strchr(input, ';');
    if (!sep) {
        sn[0] = '\0';
        imei[0] = '\0';
        PWL_LOG_ERR("Missing ';'");
        return RET_FAILED;
    }

    // Split SN
    size_t sn_len = sep - input;
    strncpy(sn, input, sn_len);
    sn[sn_len] = '\0';
    trim_string(sn);

    // Split IMEI
    strncpy(imei, sep + 1, IMEI_MAX_LENGTH - 1);
    imei[IMEI_MAX_LENGTH - 1] = '\0';
    trim_string(imei);

    return RET_OK;
}

void update_cid_record(pwl_cid_record_t *cid_table, pwl_cid_t cid, pwl_cid_status_t status) {
    cid_table[cid].status = status;
}

// --- CXP reboot (ZM16, PCIe) -------------------------------------------

// The PCI directory of the t7xx module (vendor 14c0), e.g.
// "/sys/bus/pci/devices/0000:72:00.0". FALSE when none. It assumes there
// is one module.
gboolean pwl_pcie_module_dir(char *out, size_t len) {
    DIR *d = opendir(PWL_SYSFS_PCI_DEVICES);
    if (d == NULL)
        return FALSE;
    gboolean found = FALSE;
    struct dirent *e;
    while (!found && (e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s/vendor", PWL_SYSFS_PCI_DEVICES, e->d_name);
        FILE *fp = fopen(path, "r");
        if (fp == NULL)
            continue;
        char vid[16] = {0};
        char *r = fgets(vid, sizeof(vid), fp);
        fclose(fp);
        if (r == NULL || strncasecmp(vid, "0x14c0", 6) != 0)
            continue;
        int n = snprintf(out, len, "%s/%s", PWL_SYSFS_PCI_DEVICES, e->d_name);
        found = (n > 0 && (size_t)n < len);
    }
    closedir(d);
    return found;
}

// TRUE only when the platform has the ACPI power resource MRST for the
// module. Writing "reset" to t7xx_mode runs MRST._RST; without it the
// driver stops the module and never brings it back (seen on a platform
// without MRST). The module's ACPI node (its PCI "firmware_node") links
// its power resources as LNXPOWER:xx; one of them must have a "path"
// ending in ".MRST" (for example \_SB_.PC00.RP06.PXSX.MRST).
// Anything we cannot read counts as "no MRST". On FALSE, WHY (may be NULL)
// says which: "no MRST" or what could not be read, for the log.
gboolean pwl_pcie_module_has_mrst(char *why, size_t why_len) {
    char dev[PATH_MAX], fwnode[PATH_MAX + 16];
    char dummy[8];
    if (why == NULL) { why = dummy; why_len = sizeof(dummy); }
    snprintf(why, why_len, "no MRST power resource");
    if (!pwl_pcie_module_dir(dev, sizeof(dev))) {
        snprintf(why, why_len, "no t7xx module under %s", PWL_SYSFS_PCI_DEVICES);
        return FALSE;
    }
    snprintf(fwnode, sizeof(fwnode), "%s/firmware_node", dev);
    DIR *d = opendir(fwnode);
    if (d == NULL) {
        snprintf(why, why_len, "cannot open %s: %s", fwnode, strerror(errno));
        return FALSE;
    }
    gboolean found = FALSE;
    struct dirent *e;
    while (!found && (e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, "LNXPOWER:", 9) != 0)
            continue;
        char path[PATH_MAX + 300];
        snprintf(path, sizeof(path), "%s/%s/path", fwnode, e->d_name);
        FILE *fp = fopen(path, "r");
        if (fp == NULL) {
            snprintf(why, why_len, "cannot read %s: %s", path, strerror(errno));
            continue;
        }
        char acpi[256] = {0};
        if (fgets(acpi, sizeof(acpi), fp) != NULL) {
            acpi[strcspn(acpi, "\n")] = 0;
            size_t n = strlen(acpi);
            if (n >= 5 && strcmp(acpi + n - 5, ".MRST") == 0)
                found = TRUE;
        }
        fclose(fp);
    }
    closedir(d);
    if (found)
        why[0] = '\0';
    return found;
}

// TRUE when a kernel release string ("6.17.0-1033-oem") is MAJOR.MINOR or
// newer. A string we cannot parse counts as older.
gboolean pwl_kernel_release_at_least(const char *release, int major, int minor) {
    int ma = 0, mi = 0;
    if (release == NULL || sscanf(release, "%d.%d", &ma, &mi) != 2)
        return FALSE;
    return (ma > major) || (ma == major && mi >= minor);
}

// The current owner of a well-known bus name, asked from the bus driver
// (org.freedesktop.DBus GetNameOwner), or NULL when nobody owns it. Unlike
// g_dbus_proxy_get_name_owner() this does not depend on the main loop:
// the proxy learns about a new owner from NameOwnerChanged, and GDBus
// delivers that through the main loop only. Caller frees the result.
gchar *pwl_dbus_name_owner(GDBusConnection *conn, const char *name) {
    gchar *owner = NULL;
    GVariant *ret = g_dbus_connection_call_sync(conn,
                                                "org.freedesktop.DBus",
                                                "/org/freedesktop/DBus",
                                                "org.freedesktop.DBus",
                                                "GetNameOwner",
                                                g_variant_new("(s)", name),
                                                G_VARIANT_TYPE("(s)"),
                                                G_DBUS_CALL_FLAGS_NONE,
                                                1000,
                                                NULL,
                                                NULL);   // an error means: no owner
    if (ret != NULL) {
        g_variant_get(ret, "(s)", &owner);
        g_variant_unref(ret);
    }
    return owner;
}
