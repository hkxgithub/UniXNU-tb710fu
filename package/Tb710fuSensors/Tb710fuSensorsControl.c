// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <libkern/libkern.h>

#include "Tb710fuSensors.h"

static int tb710fu_als_lux_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    int val = (int)tb710fu_als_get_mlux();
    return SYSCTL_OUT(req, &val, sizeof(val));
}

static int tb710fu_als_status_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    char buf[1024];
    size_t len = tb710fu_sensors_report(buf, sizeof(buf));
    if (len >= sizeof(buf)) len = sizeof(buf) - 1;
    buf[len] = '\0';
    return SYSCTL_OUT(req, buf, len + 1);
}

static int tb710fu_accel_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    int32_t v[3] = {0, 0, 0};
    char buf[64];
    int n;
    if (tb710fu_accel_get_mms2(v) == 0) {
        n = snprintf(buf, sizeof(buf), "%d,%d,%d", v[0], v[1], v[2]);
    } else {
        n = snprintf(buf, sizeof(buf), "unavailable");
    }
    if (n < 0) n = 0;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
    return SYSCTL_OUT(req, buf, (size_t)n + 1);
}

static int tb710fu_gravity_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    int32_t v[3] = {0, 0, 0};
    char buf[64];
    int n;
    if (tb710fu_gravity_get_mms2(v) == 0) {
        n = snprintf(buf, sizeof(buf), "%d,%d,%d", v[0], v[1], v[2]);
    } else {
        n = snprintf(buf, sizeof(buf), "unavailable");
    }
    if (n < 0) n = 0;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
    return SYSCTL_OUT(req, buf, (size_t)n + 1);
}

static int tb710fu_gyro_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    int32_t v[3] = {0, 0, 0};
    char buf[64];
    int n;
    if (tb710fu_gyro_get_mrads(v) == 0) {
        n = snprintf(buf, sizeof(buf), "%d,%d,%d", v[0], v[1], v[2]);
    } else {
        n = snprintf(buf, sizeof(buf), "unavailable");
    }
    if (n < 0) n = 0;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
    return SYSCTL_OUT(req, buf, (size_t)n + 1);
}

static int tb710fu_orientation_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    int val = (int)tb710fu_orientation_get_deg();
    return SYSCTL_OUT(req, &val, sizeof(val));
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_als_lux,
    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_als_lux_sysctl, "I", "TB710FU STK6B9X ambient light in milli-lux (-1 if unavailable)");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_als_status,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_als_status_sysctl, "A", "TB710FU ADSP Sensor PD, ALS & IMU diagnostic status");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_accel,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_accel_sysctl, "A", "TB710FU 3-axis accelerometer (x,y,z in milli-m/s^2)");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_gravity,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_gravity_sysctl, "A", "TB710FU 3-axis gravity vector (x,y,z in milli-m/s^2)");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_gyro,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_gyro_sysctl, "A", "TB710FU 3-axis gyroscope (x,y,z in milli-rad/s)");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_orientation,
    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_orientation_sysctl, "I", "TB710FU orientation in degrees (0/90/180/270, -1 unavailable)");

extern size_t tb710fu_ufs_ab_status(char *dst, size_t cap);
extern int tb710fu_ufs_switch_slot_a(void);

static int tb710fu_ab_status_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    char buf[512];
    size_t len = tb710fu_ufs_ab_status(buf, sizeof(buf));
    if (len >= sizeof(buf)) len = sizeof(buf) - 1;
    buf[len] = '\0';
    return SYSCTL_OUT(req, buf, len + 1);
}

static int tb710fu_switch_slot_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    int val = 0;
    int error = sysctl_handle_int(oidp, &val, 0, req);
    if (error || !req->newptr) {
        return error;
    }
    if (val != 1) {
        return EINVAL;
    }
    int rc = tb710fu_ufs_switch_slot_a();
    return rc == 0 ? 0 : EIO;
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_ab_status,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_ab_status_sysctl, "A", "TB710FU UFS LUN 4 GPT and bBootLunEn read-only status");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_switch_slot,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_switch_slot_sysctl, "I", "Write 1 as root to switch SM8650 LUN 4 + bBootLunEn to Slot A (Win11)");
