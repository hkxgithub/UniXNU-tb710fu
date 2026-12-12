// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// camIdx: 0 = Rear OV13B10 (2080x1170 -> 1280x720), 1 = Front GC13A2 (2104x1560 -> 1280x720)
enum {
    kTbCamRear         = 0u,
    kTbCamFront        = 1u,
    kTbCamCount        = 2u,
    kTbCamOutWidth     = 1280u,
    kTbCamOutHeight    = 720u,
    kTbCamOutYuy2Bytes = kTbCamOutWidth * kTbCamOutHeight * 2u,
};

void   tb710fu_camera_start(void);
bool   tb710fu_camera_is_present(uint32_t camIdx);
int    tb710fu_camera_stream_open(uint32_t camIdx);
int    tb710fu_camera_stream_grab_yuy2(uint32_t camIdx, uint8_t *dstYuy2, uint32_t *outSeq);
void   tb710fu_camera_stream_close(uint32_t camIdx);
int    tb710fu_camera_capture_test(int sensorSel);
int    tb710fu_camera_get_focus(void);
int    tb710fu_camera_set_focus(int pos);
int    tb710fu_camera_get_orient(void);
int    tb710fu_camera_set_orient(int mask);
size_t tb710fu_camera_report(char *dst, size_t cap);

// Pure-kernel Virtual UVC 1.1 controller entry & status
void   tb710fu_uvc_start(void);
size_t tb710fu_uvc_report(char *dst, size_t cap);

#ifdef __cplusplus
}
#endif
