#!/bin/bash
#
# pwl-mm-options.sh - compute ModemManager test options for PWL WWAN devices.
#
# Run by pwl-mm-options.service, which udev pulls in when a PWL modem
# appears (77-pwl-mm-options.rules); the package postinst also starts it
# once. It writes /run/pwl/mm-options, which the ModemManager drop-in
# pwl-mm-suspend-resume-options.conf consumes via EnvironmentFile=-.
#
# Fail-safe by design (security report F7): this script is NOT in
# ModemManager's ExecStart chain. Whatever fails here, ModemManager still
# starts - at worst without the extra options.

set -u

RUN_DIR=/run/pwl
OPTIONS_FILE=${RUN_DIR}/mm-options

mm_version_ge() {
    [ "$(printf '%s\n' "$1" "$2" | sort -V | head -n1)" = "$2" ]
}

# A PWL WWAN device must actually be present (single check, no polling -
# udev triggers this service again whenever a device appears).
pwl_device_present() {
    local dev
    for dev in /sys/bus/usb/devices/*; do
        [ -r "${dev}/idVendor" ] && [ -r "${dev}/idProduct" ] || continue
        case "$(cat "${dev}/idVendor"):$(cat "${dev}/idProduct")" in
            413c:8217|413c:81ea) return 0 ;;
        esac
    done
    for dev in /sys/bus/pci/devices/*; do
        [ -r "${dev}/vendor" ] && [ -r "${dev}/device" ] || continue
        case "$(cat "${dev}/vendor"):$(cat "${dev}/device")" in
            0x14c0:0x4d75) return 0 ;;
        esac
    done
    return 1
}

mkdir -p "${RUN_DIR}"

if ! pwl_device_present; then
    rm -f "${OPTIONS_FILE}"
    exit 0
fi

mm_bin=$(command -v ModemManager || echo /usr/sbin/ModemManager)
mm_version=$("${mm_bin}" --version 2>/dev/null | head -n 1 | awk '{print $2}')
# Test options are listed in the test option group, not in plain -h.
mm_help=$( { "${mm_bin}" --help-test; "${mm_bin}" --help-all; "${mm_bin}" -h; } 2>/dev/null )

candidates=('--test-quick-suspend-resume')
if [ -n "${mm_version}" ] && mm_version_ge "${mm_version}" "1.24.2"; then
    candidates=('--test-low-power-suspend-resume' '--test-quick-suspend-resume')
fi

selected=""
for opt in "${candidates[@]}"; do
    case "${mm_help}" in
        *"${opt}"*) selected="${opt}"; break ;;
    esac
done

if [ -z "${selected}" ]; then
    rm -f "${OPTIONS_FILE}"
    exit 0
fi

printf 'PWL_MM_OPTIONS=%s\n' "${selected}" > "${OPTIONS_FILE}"

# If ModemManager is already running without the selected option (device
# enumerated after ModemManager started), restart it once to apply. When it
# already runs with the option this is a no-op, so there is no restart loop.
#
# --no-block is required: this script runs inside pwl-mm-options.service,
# which is ordered Before=ModemManager.service. A blocking try-restart would
# wait for a ModemManager start job that systemd will not run until this
# very unit has finished - a deadlock (seen as a hang in the package
# postinst). Queuing the job lets this unit exit first; systemd then
# restarts ModemManager right after.
if systemctl is-active --quiet ModemManager.service; then
    mm_pid=$(systemctl show -p MainPID --value ModemManager.service)
    if [ -n "${mm_pid}" ] && [ "${mm_pid}" != "0" ] && [ -r "/proc/${mm_pid}/cmdline" ] &&
       ! tr '\0' '\n' < "/proc/${mm_pid}/cmdline" | grep -qxF -- "${selected}"; then
        systemctl --no-block try-restart ModemManager.service
    fi
fi

exit 0
