// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <string.h>

#include "Tb710fuCamera.h"

static int tb710fu_cam_status_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    char buf[1536];
    size_t len = tb710fu_camera_report(buf, sizeof(buf));
    if (len >= sizeof(buf)) len = sizeof(buf) - 1;
    buf[len] = '\0';
    return SYSCTL_OUT(req, buf, len + 1);
}

static int tb710fu_cam_test_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    int val = 0;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    return tb710fu_camera_capture_test(val);
}

static int tb710fu_cam_focus_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    int val = tb710fu_camera_get_focus();
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    return tb710fu_camera_set_focus(val);
}

static int tb710fu_cam_orient_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    int val = tb710fu_camera_get_orient();
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    return tb710fu_camera_set_orient(val);
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_cam_status,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_cam_status_sysctl, "A", "TB710FU SM8650 camera & UVC status");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_cam_test,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_cam_test_sysctl, "I", "TB710FU camera test (1=front 2=rear 10=rear_yuy2 11=front_yuy2)");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_cam_focus,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_cam_focus_sysctl, "I", "TB710FU rear GT9772B VCM focus DAC (0..1023)");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_cam_orient,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_cam_orient_sysctl, "I", "TB710FU camera orientation/bayer bitmask");
