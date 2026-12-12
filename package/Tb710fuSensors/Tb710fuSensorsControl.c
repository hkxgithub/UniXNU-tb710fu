// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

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

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_als_lux,
    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_als_lux_sysctl, "I", "TB710FU STK6B9X ambient light in milli-lux (-1 if unavailable)");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_als_status,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_als_status_sysctl, "A", "TB710FU ADSP Sensor PD & ALS diagnostic status");
