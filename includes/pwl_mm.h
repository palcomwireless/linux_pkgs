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
#ifndef __PWL_MM_H__
#define __PWL_MM_H__

#include <glib.h>

/*
 * ModemManager over D-Bus.
 *
 * The same file as on the SNAP line. A strict snap has no mmcli and no
 * systemctl -- only the modem-manager interface, which is ModemManager's
 * D-Bus -- so the SNAP line goes through these calls; they work the same on
 * the host. The deb line uses pwl_mm_wait_settled() at start-up; the
 * InhibitDevice path is taken inside a snap only, a deb still stops (and
 * masks) ModemManager around a flash.
 *
 * Every call is synchronous and bounded (PWL_MM_DBUS_TIMEOUT_MS); none of
 * them is on a hot path.
 */

#define PWL_MM_DBUS_TIMEOUT_MS   15000

// ModemManager's own enums, for the two properties looked at here.
#define PWL_MM_STATE_DISABLED    3      // MM_MODEM_STATE_DISABLED
#define PWL_MM_POWER_STATE_LOW   2      // MM_MODEM_POWER_STATE_LOW

// True inside a snap (any confinement). Decides between the D-Bus path and
// the host tools where both exist.
gboolean pwl_in_snap(void);

// First modem ModemManager exposes. path / uid are filled when non-NULL:
// path is the object path, uid the "Device" property (the sysfs path of the
// physical device, which is also what InhibitDevice takes). Returns FALSE
// when there is no modem object.
gboolean pwl_mm_find_modem(char *path, size_t path_len, char *uid, size_t uid_len);

// 1 when the modem is disabled and in low power -- how ModemManager leaves a
// modem whose enable failed -- 0 when it is in any other state, -1 when
// there is no modem object or the query failed.
int pwl_mm_modem_parked(void);

// Modem.Enable(TRUE) on the first modem. The call returns when ModemManager
// has finished (or failed) the enable, so it can take a while.
gboolean pwl_mm_enable(void);

// InhibitDevice(uid, inhibit): while inhibited ModemManager drops the modem
// object and will not probe that physical device again, across
// re-enumerations, until uninhibited.
gboolean pwl_mm_inhibit(const char *uid, gboolean inhibit);

// InhibitDevice(uid, TRUE) with the answer spelled out, for a caller that
// can wait. ModemManager only takes an inhibit on a device whose modem
// object exists and is exported (mm-device.c: "Modem not exported in the
// bus"); while the device is unknown, being probed or being initialized the
// answer is NOT_YET, which goes away by itself some seconds later. The
// call itself can take a while: ModemManager first disables the modem, and
// a modem in the middle of an enable (2026-10-29: 15 s and more) makes it
// wait, so the call is given 60 s, and a call that still times out is
// NOT_YET too (the inhibit may well be in place by then: ask again, and
// ALREADY says so). The inhibit is tied to this process' bus connection: it
// is gone when ModemManager restarts, and ALREADY says a previous one holds.
typedef enum {
    PWL_MM_INHIBIT_FAILED = -1,   // no bus, ModemManager not reachable, other error
    PWL_MM_INHIBIT_NOT_YET = 0,   // device unknown or its modem not exported yet
    PWL_MM_INHIBIT_DONE = 1,
    PWL_MM_INHIBIT_ALREADY = 2,   // this device is already inhibited
} pwl_mm_inhibit_result;
pwl_mm_inhibit_result pwl_mm_inhibit_try(const char *uid);

// The uid ModemManager gives the USB module: the sysfs path of the USB
// device behind the MBIM port (/sys/devices/.../usb4/4-1), the same string
// as the modem object's Device property. Lets a caller ask about a device
// ModemManager has no modem object for (inhibited, or still probing).
// FALSE when there is no MBIM port.
gboolean pwl_mm_usb_uid(char *uid, size_t uid_len);

// The unique bus name of the ModemManager process that owns the well-known
// name (":1.42"). It changes when ModemManager restarts, and an inhibit
// only lives as long as that process, so a caller that holds one compares
// this with the value from when it took it. FALSE when nobody owns the name.
gboolean pwl_mm_owner(char *owner, size_t owner_len);

// Wait, at most max_sec, until ModemManager has finished initializing the
// first modem: its State past INITIALIZING (FAILED counts, it is a final
// state too). For the daemons' start-up, right after the module was found:
// on the module's first boot on new firmware ModemManager's initialization
// and the daemons' start-up traffic together made the module miss
// ModemManager's queries, and ModemManager 1.25.95 crashed on that
// (2026-10-29, 3 of 5 such boots). Returns at once when fwupdate holds
// ModemManager off the module (PWL_MM_INHIBIT_FLAG in the data directory:
// no modem object will come), and when a PCIe module shows only its
// fastboot port (in fastboot or reset after an interrupted flash:
// ModemManager cannot make a modem out of it); waits PWL_MM_WAIT_FOR_MM_SEC
// at most for a ModemManager that is not on the bus.
#define PWL_MM_SETTLE_WAIT_SEC   45
#define PWL_MM_WAIT_FOR_MM_SEC   10
#define PWL_MM_INHIBIT_FLAG      "mm-inhibited"
// The deb line has no per-snap data directory: the flag lives in /run/pwl,
// a tmpfs, so a reboot never finds a stale one.
#define PWL_MM_INHIBIT_FLAG_FILE "/run/pwl/" PWL_MM_INHIBIT_FLAG
void pwl_mm_wait_settled(int max_sec);

// TRUE when ModemManager owns its bus name right now. Asking the bus, not
// ModemManager, so an absent ModemManager is not bus-activated by the question.
gboolean pwl_mm_running(void);

#endif
