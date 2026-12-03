/*
 * Copyright (C) 2026 Palcom International Corporation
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
#include <stdlib.h>
#include <string.h>
#include <glob.h>
#include <limits.h>
#include <gio/gio.h>

#include <unistd.h>

#include "log.h"
#include "common.h"
#include "pwl_mm.h"

#define MM_BUS_NAME        "org.freedesktop.ModemManager1"
#define MM_ROOT_PATH       "/org/freedesktop/ModemManager1"
#define MM_MODEM_IFACE     "org.freedesktop.ModemManager1.Modem"
#define PWL_MM_INHIBIT_TIMEOUT_MS  60000   // ModemManager disables the modem first; see pwl_mm.h

gboolean pwl_in_snap(void) {
    const char *snap = getenv("SNAP");
    return snap != NULL && snap[0] != '\0';
}

static GDBusConnection *bus(void) {
    GError *error = NULL;
    GDBusConnection *c = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &error);
    if (c == NULL) {
        PWL_LOG_ERR("system bus: %s", error ? error->message : "?");
        g_clear_error(&error);
    }
    return c;
}

gboolean pwl_mm_find_modem(char *path, size_t path_len, char *uid, size_t uid_len) {
    GDBusConnection *c = bus();
    if (c == NULL)
        return FALSE;
    GError *error = NULL;
    // ObjectManager: every modem object and its interfaces in one call
    GVariant *reply = g_dbus_connection_call_sync(c, MM_BUS_NAME, MM_ROOT_PATH,
                          "org.freedesktop.DBus.ObjectManager", "GetManagedObjects",
                          NULL, G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
                          G_DBUS_CALL_FLAGS_NONE, PWL_MM_DBUS_TIMEOUT_MS, NULL, &error);
    g_object_unref(c);
    if (reply == NULL) {
        PWL_LOG_ERR("ModemManager GetManagedObjects: %s", error ? error->message : "?");
        g_clear_error(&error);
        return FALSE;
    }
    gboolean found = FALSE;
    GVariantIter *objects;
    const char *obj_path;
    GVariant *ifaces;
    g_variant_get(reply, "(a{oa{sa{sv}}})", &objects);
    while (!found && g_variant_iter_loop(objects, "{&o@a{sa{sv}}}", &obj_path, &ifaces)) {
        GVariant *props = g_variant_lookup_value(ifaces, MM_MODEM_IFACE, G_VARIANT_TYPE("a{sv}"));
        if (props == NULL)
            continue;
        found = TRUE;
        if (path)
            g_strlcpy(path, obj_path, path_len);
        if (uid) {
            const char *device = NULL;
            uid[0] = 0;
            if (g_variant_lookup(props, "Device", "&s", &device) && device)
                g_strlcpy(uid, device, uid_len);
        }
        g_variant_unref(props);
    }
    g_variant_iter_free(objects);
    g_variant_unref(reply);
    return found;
}

// One property of the first modem's Modem interface, as a uint32; -1 when
// unavailable.
static long modem_u32_property(const char *name) {
    char path[128];
    if (!pwl_mm_find_modem(path, sizeof path, NULL, 0))
        return -1;
    GDBusConnection *c = bus();
    if (c == NULL)
        return -1;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_sync(c, MM_BUS_NAME, path,
                          "org.freedesktop.DBus.Properties", "Get",
                          g_variant_new("(ss)", MM_MODEM_IFACE, name), G_VARIANT_TYPE("(v)"),
                          G_DBUS_CALL_FLAGS_NONE, PWL_MM_DBUS_TIMEOUT_MS, NULL, &error);
    g_object_unref(c);
    if (reply == NULL) {
        PWL_LOG_ERR("ModemManager Get %s: %s", name, error ? error->message : "?");
        g_clear_error(&error);
        return -1;
    }
    GVariant *v = NULL;
    g_variant_get(reply, "(v)", &v);
    long value = -1;
    if (v != NULL) {
        if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32))
            value = g_variant_get_uint32(v);
        else if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT32))
            value = g_variant_get_int32(v);
        g_variant_unref(v);
    }
    g_variant_unref(reply);
    return value;
}

int pwl_mm_modem_parked(void) {
    long state = modem_u32_property("State");
    if (state < 0)
        return -1;
    long power = modem_u32_property("PowerState");
    if (power < 0)
        return -1;
    return (state == PWL_MM_STATE_DISABLED && power == PWL_MM_POWER_STATE_LOW) ? 1 : 0;
}

gboolean pwl_mm_enable(void) {
    char path[128];
    if (!pwl_mm_find_modem(path, sizeof path, NULL, 0)) {
        PWL_LOG_ERR("ModemManager has no modem to enable");
        return FALSE;
    }
    GDBusConnection *c = bus();
    if (c == NULL)
        return FALSE;
    GError *error = NULL;
    // an enable runs the FCC unlock hook and can take tens of seconds
    GVariant *reply = g_dbus_connection_call_sync(c, MM_BUS_NAME, path, MM_MODEM_IFACE, "Enable",
                          g_variant_new("(b)", TRUE), NULL, G_DBUS_CALL_FLAGS_NONE,
                          60000, NULL, &error);
    g_object_unref(c);
    if (reply == NULL) {
        PWL_LOG_DEBUG("ModemManager Enable: %s", error ? error->message : "?");
        g_clear_error(&error);
        return FALSE;
    }
    g_variant_unref(reply);
    return TRUE;
}

gboolean pwl_mm_inhibit(const char *uid, gboolean inhibit) {
    if (uid == NULL || uid[0] == 0)
        return FALSE;
    GDBusConnection *c = bus();
    if (c == NULL)
        return FALSE;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_sync(c, MM_BUS_NAME, MM_ROOT_PATH,
                          MM_BUS_NAME, "InhibitDevice",
                          g_variant_new("(sb)", uid, inhibit), NULL, G_DBUS_CALL_FLAGS_NONE,
                          PWL_MM_DBUS_TIMEOUT_MS, NULL, &error);
    g_object_unref(c);
    if (reply == NULL) {
        PWL_LOG_ERR("ModemManager InhibitDevice(%s, %d): %s", uid, inhibit, error ? error->message : "?");
        g_clear_error(&error);
        return FALSE;
    }
    g_variant_unref(reply);
    PWL_LOG_INFO("ModemManager %s %s", inhibit ? "inhibited from" : "released back to", uid);
    return TRUE;
}

pwl_mm_inhibit_result pwl_mm_inhibit_try(const char *uid) {
    if (uid == NULL || uid[0] == 0)
        return PWL_MM_INHIBIT_FAILED;
    GDBusConnection *c = bus();
    if (c == NULL)
        return PWL_MM_INHIBIT_FAILED;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_sync(c, MM_BUS_NAME, MM_ROOT_PATH,
                          MM_BUS_NAME, "InhibitDevice",
                          g_variant_new("(sb)", uid, TRUE), NULL, G_DBUS_CALL_FLAGS_NONE,
                          PWL_MM_INHIBIT_TIMEOUT_MS, NULL, &error);
    g_object_unref(c);
    if (reply != NULL) {
        g_variant_unref(reply);
        PWL_LOG_INFO("ModemManager inhibited from %s", uid);
        return PWL_MM_INHIBIT_DONE;
    }
    // ModemManager's own error names (MM_CORE_ERROR_*): NotFound is "no device
    // with this uid", WrongState is "modem not exported" (probing or
    // initializing), InProgress is "already inhibited". No remote name and
    // a timeout: ModemManager is still disabling the modem for us.
    pwl_mm_inhibit_result result = PWL_MM_INHIBIT_FAILED;
    char *name = g_dbus_error_get_remote_error(error);
    if (name != NULL) {
        // Cancelled: ModemManager dropped our request half-way (seen three
        // times, all right before a flash that an install started while
        // ModemManager was still setting the modem up); asking again works
        if (g_str_has_suffix(name, ".Core.NotFound") || g_str_has_suffix(name, ".Core.WrongState")
                || g_str_has_suffix(name, ".Core.Cancelled"))
            result = PWL_MM_INHIBIT_NOT_YET;
        else if (g_str_has_suffix(name, ".Core.InProgress"))
            result = PWL_MM_INHIBIT_ALREADY;
        g_free(name);
    } else if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT)) {
        PWL_LOG_INFO("ModemManager has not answered InhibitDevice(%s) in %d s; asking again", uid, PWL_MM_INHIBIT_TIMEOUT_MS / 1000);
        result = PWL_MM_INHIBIT_NOT_YET;
    }
    if (result == PWL_MM_INHIBIT_FAILED)
        PWL_LOG_ERR("ModemManager InhibitDevice(%s, 1): %s", uid, error ? error->message : "?");
    g_clear_error(&error);
    return result;
}

gboolean pwl_mm_usb_uid(char *uid, size_t uid_len) {
    glob_t ports;
    gboolean ok = FALSE;
    if (glob("/sys/class/usbmisc/cdc-wdm*/device", 0, NULL, &ports) == 0 && ports.gl_pathc > 0) {
        // .../usb4/4-1/4-1:1.12 is the MBIM interface; its parent is the device
        char iface[PATH_MAX];
        if (realpath(ports.gl_pathv[0], iface) != NULL) {
            char *slash = strrchr(iface, '/');
            if (slash != NULL && slash != iface) {
                *slash = 0;
                g_strlcpy(uid, iface, uid_len);
                ok = TRUE;
            }
        }
    }
    globfree(&ports);
    return ok;
}

gboolean pwl_mm_owner(char *owner, size_t owner_len) {
    GDBusConnection *c = bus();
    if (c == NULL)
        return FALSE;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_sync(c, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                          "org.freedesktop.DBus", "GetNameOwner",
                          g_variant_new("(s)", MM_BUS_NAME), G_VARIANT_TYPE("(s)"),
                          G_DBUS_CALL_FLAGS_NONE, PWL_MM_DBUS_TIMEOUT_MS, NULL, &error);
    g_object_unref(c);
    if (reply == NULL) {
        g_clear_error(&error);   // no owner: ModemManager is not running
        return FALSE;
    }
    const char *name = NULL;
    g_variant_get(reply, "(&s)", &name);
    g_strlcpy(owner, name ? name : "", owner_len);
    g_variant_unref(reply);
    return owner[0] != 0;
}

// The first modem's State; FALSE when there is no modem object or the
// query failed (so that FAILED, -1, is not mistaken for "no object").
static gboolean modem_state(long *state) {
    char path[128];
    if (!pwl_mm_find_modem(path, sizeof path, NULL, 0))
        return FALSE;
    GDBusConnection *c = bus();
    if (c == NULL)
        return FALSE;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_sync(c, MM_BUS_NAME, path,
                          "org.freedesktop.DBus.Properties", "Get",
                          g_variant_new("(ss)", MM_MODEM_IFACE, "State"), G_VARIANT_TYPE("(v)"),
                          G_DBUS_CALL_FLAGS_NONE, PWL_MM_DBUS_TIMEOUT_MS, NULL, &error);
    g_object_unref(c);
    if (reply == NULL) {
        g_clear_error(&error);
        return FALSE;
    }
    GVariant *v = NULL;
    g_variant_get(reply, "(v)", &v);
    gboolean ok = FALSE;
    if (v != NULL) {
        if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT32)) { *state = g_variant_get_int32(v); ok = TRUE; }
        else if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32)) { *state = g_variant_get_uint32(v); ok = TRUE; }
        g_variant_unref(v);
    }
    g_variant_unref(reply);
    return ok;
}

void pwl_mm_wait_settled(int max_sec) {
    if (access(PWL_MM_INHIBIT_FLAG_FILE, F_OK) == 0) {
        PWL_LOG_INFO("ModemManager is held off the module by fwupdate; not waiting for it");
        return;
    }
    // PCIe module in fastboot or reset after an interrupted flash: only
    // /dev/wwan0fastboot0 is there, no MBIM port. ModemManager cannot make
    // a modem out of that, so the wait would only run out: on ZM16 the four
    // daemons waited the full 45 s before a flash recovery (2026-10-30,
    // test-9). The fastboot port must be present, not just the MBIM port
    // absent: a module just found may not have its MBIM port yet (USB:
    // cdc-wdm comes a second after the device; ZXL2 2026-11-02, L5-1: the
    // skipped wait put the daemons' first commands under ModemManager's
    // initialization again and it crashed). On USB a module in fastboot has
    // another USB id and is not found at all, so this is PCIe only.
    gchar port[32];
    if (pwl_get_device_type() == PWL_DEVICE_TYPE_PCIE && !pwl_find_mbim_port(port, sizeof(port))) {
        glob_t g;
        int fastboot = glob("/dev/wwan*fastboot*", 0, NULL, &g) == 0 && g.gl_pathc > 0;
        globfree(&g);
        if (fastboot) {
            PWL_LOG_INFO("only the fastboot port (module in fastboot or reset); ModemManager cannot settle it, not waiting");
            return;
        }
    }
    int waited = 0, absent = 0;
    long state;
    while (waited < max_sec) {
        if (!pwl_mm_running()) {
            absent += 2;
            if (absent >= PWL_MM_WAIT_FOR_MM_SEC) {
                PWL_LOG_INFO("ModemManager is not on the bus; going on without waiting for it");
                return;
            }
        } else if (modem_state(&state) && state != 0 && state != 1) {   // MM_MODEM_STATE_UNKNOWN, _INITIALIZING
            if (waited > 0)
                PWL_LOG_INFO("ModemManager settled the modem (state %ld) after %d s; going on", state, waited);
            return;
        }
        g_usleep(2 * 1000 * 1000);
        waited += 2;
    }
    PWL_LOG_INFO("ModemManager has not settled the modem in %d s; going on", max_sec);
}

gboolean pwl_mm_running(void) {
    GDBusConnection *c = bus();
    if (c == NULL)
        return FALSE;
    GError *error = NULL;
    GVariant *reply = g_dbus_connection_call_sync(c, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                          "org.freedesktop.DBus", "NameHasOwner",
                          g_variant_new("(s)", MM_BUS_NAME), G_VARIANT_TYPE("(b)"),
                          G_DBUS_CALL_FLAGS_NONE, PWL_MM_DBUS_TIMEOUT_MS, NULL, &error);
    g_object_unref(c);
    if (reply == NULL) {
        PWL_LOG_ERR("NameHasOwner(%s): %s", MM_BUS_NAME, error ? error->message : "?");
        g_clear_error(&error);
        return FALSE;
    }
    gboolean owned = FALSE;
    g_variant_get(reply, "(b)", &owned);
    g_variant_unref(reply);
    return owned;
}
