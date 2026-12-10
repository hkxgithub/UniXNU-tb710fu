/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Copyright (c) 2026, UniXNU contributors. All rights reserved.
 * See LICENSE.QcomUcsi.
 * UCSI over Qualcomm PMIC GLINK, one connector: what the port manager says is on the other end of the cable. The order of commands and
 * the message layout follow Linux drivers/usb/typec/ucsi/ucsi.c and ucsi_glink.c. No I/O and no waits: the owner hands in each message
 * and tick, and sends what comes back in out. */
#ifndef QCOM_UCSI_H
#define QCOM_UCSI_H
#include <stdint.h>
#include <string.h>
#define QCOM_UCSI_OWNER 32779u
#define QCOM_UCSI_V2_BUFFER 528u
#define QCOM_UCSI_MAX_MESSAGE (12u + QCOM_UCSI_V2_BUFFER + 4u)
enum {kUcsiOpRead = 0x11, kUcsiOpWrite = 0x12, kUcsiOpNotify = 0x13};
enum {kUcsiOffVersion = 0, kUcsiOffCci = 4, kUcsiOffControl = 8, kUcsiOffMessageIn = 16};
enum : uint32_t {kUcsiCciNotSupported = 1u << 25, kUcsiCciResetComplete = 1u << 27, kUcsiCciBusy = 1u << 28,
                 kUcsiCciAckComplete = 1u << 29, kUcsiCciError = 1u << 30,
                 kUcsiCciCommandComplete = 1u << 31};
/* UCSI commands for the board's single connector. */
static const uint64_t kUcsiReset = 0x01, kUcsiClearReset = 0x05, kUcsiEnableBasic = 0x05ull | 0x80010000ull,
                      kUcsiCapability = 0x06, kUcsiConnectorCapability = 0x07ull | 1ull << 16,
                      kUcsiStatus = 0x12ull | 1ull << 16, kUcsiAckCommand = 0x04ull | 1ull << 17,
                      kUcsiAckChange = kUcsiAckCommand | 1ull << 16;
enum QcomUcsiState {
    kUcsiIdleOff, kUcsiFirstRead, kUcsiClearing, kUcsiResetting,
    kUcsiEnablingBasic, kUcsiReadingCapability, kUcsiReadingConnectorCapability,
    kUcsiReadingInitialStatus, kUcsiEnablingChanges, kUcsiInitAck,
    kUcsiAskStatus, kUcsiAckStatus, kUcsiReady, kUcsiFailed
};
enum {kUcsiPartnerDfp = 1, kUcsiPartnerUfp = 2, kUcsiPartnerCableUfp = 4};
enum {kUcsiPollMs = 20, kUcsiPollsPerCommand = 250};   /* UCSI_TIMEOUT_MS is 10 s in Linux; 5 s here, as its GLINK wait */
struct QcomUcsi {
    int state, init_command;
    uint32_t buffer_bytes, version, cci, status, rdo, polls, polling, changes, errors;
    uint16_t features;
    int change_pending, change_read;   /* a connector change seen; its status was read and the change waits for its acknowledge */
    int connected, partner, usb, status_valid;   /* the last GET_CONNECTOR_STATUS */
};
static inline void ucsi_put32(uint8_t *p, uint32_t v) {p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);}
static inline uint32_t ucsi_get32(const uint8_t *p) {return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;}
static inline uint32_t ucsi_read_request(uint8_t *out) {
    ucsi_put32(out, QCOM_UCSI_OWNER); ucsi_put32(out + 4, 1); ucsi_put32(out + 8, kUcsiOpRead);
    return 12;
}
static inline uint32_t ucsi_write_request(const struct QcomUcsi *u, uint8_t *out, uint64_t control) {
    memset(out, 0, 12 + u->buffer_bytes + 4);
    ucsi_put32(out, QCOM_UCSI_OWNER); ucsi_put32(out + 4, 1); ucsi_put32(out + 8, kUcsiOpWrite);
    ucsi_put32(out + 12 + kUcsiOffControl, (uint32_t)control);
    ucsi_put32(out + 12 + kUcsiOffControl + 4, (uint32_t)(control >> 32));
    return 12 + u->buffer_bytes + 4;
}
/* The channel came up: ask for the buffer. Returns the bytes to send. */
static inline uint32_t ucsi_start(struct QcomUcsi *u, uint8_t *out) {
    memset(u, 0, sizeof *u);
    u->state = kUcsiFirstRead;
    return ucsi_read_request(out);
}
static inline uint32_t ucsi_command(struct QcomUcsi *u, int state, uint8_t *out, uint64_t control) {
    u->state = state; u->polls = 0; u->polling = 0;
    return ucsi_write_request(u, out, control);
}
static inline uint64_t ucsi_enable_changes(const struct QcomUcsi *u) {
    /* ucsi_get_supported_notifications: filter the UCSI 1.x mask by PPM capability. */
    uint64_t command = 0x05ull | 0xdbe70000ull;
    if (!(u->features & (1u << 2))) command &= ~(1ull << 24);   /* alternate modes */
    if (!(u->features & (1u << 4))) command &= ~((1ull << 21) | (1ull << 22));   /* PDO details */
    if (!(u->features & (1u << 6))) command &= ~(1ull << 17);   /* external supply */
    if (!(u->features & (1u << 7))) command &= ~(1ull << 23);   /* PD reset */
    if (u->version > 0x0120u) command |= 1ull << 32;   /* sink path status */
    return command;
}
static inline void ucsi_parse_status(struct QcomUcsi *u, const uint8_t *message, uint32_t length) {
    /* UCSI_CONSTAT: connected bit 19, partner flag USB bit 21, partner type bits 31:29. */
    u->status = ucsi_get32(message);
    u->rdo = length >= 8 ? ucsi_get32(message + 4) : 0;
    u->connected = (u->status >> 19) & 1;
    u->usb = (u->status >> 21) & 1;
    u->partner = (int)(u->status >> 29);
    u->status_valid = 1;
}
/* A complete read answer. */
static inline uint32_t ucsi_advance(struct QcomUcsi *u, uint8_t *out, const uint8_t *buffer) {
    const uint32_t cci = ucsi_get32(buffer + kUcsiOffCci);
    u->cci = cci;
    if (!u->version) u->version = ucsi_get32(buffer + kUcsiOffVersion) & 0xffffu;
    /* ucsi_notify_common: the busy indicator makes the rest of the CCI bogus; a connector number reports a change. */
    if (cci & kUcsiCciBusy) {u->polling = 1; return 0;}
    if (((cci >> 1) & 0x7fu) == 1 && (!u->change_read ||
        (u->state == kUcsiAckStatus && (cci & kUcsiCciAckComplete))) &&
        (u->state >= kUcsiEnablingChanges)) u->change_pending = 1;
    const uint32_t length = (cci >> 8) & 0xff;
    const bool response_ok = !(cci & (kUcsiCciNotSupported | kUcsiCciError)) &&
                             length <= u->buffer_bytes - kUcsiOffMessageIn;
    const uint8_t *message = buffer + kUcsiOffMessageIn;
    switch (u->state) {
    case kUcsiFirstRead:
        /* ucsi_reset_ppm: a latched reset completion is cleared first. */
        if (cci & kUcsiCciResetComplete) return ucsi_command(u, kUcsiClearing, out, kUcsiClearReset);
        return ucsi_command(u, kUcsiResetting, out, kUcsiReset);
    case kUcsiClearing:
        if (cci & kUcsiCciCommandComplete) return ucsi_command(u, kUcsiResetting, out, kUcsiReset);
        break;
    case kUcsiResetting:
        if (cci & kUcsiCciResetComplete) return ucsi_command(u, kUcsiEnablingBasic, out, kUcsiEnableBasic);
        break;
    case kUcsiEnablingBasic:
    case kUcsiReadingCapability:
    case kUcsiReadingConnectorCapability:
    case kUcsiReadingInitialStatus:
    case kUcsiEnablingChanges:
        if (cci & kUcsiCciCommandComplete) {
            bool valid = response_ok;
            if (valid && u->state == kUcsiReadingCapability) {
                valid = length >= 16 && (message[4] & 0x7fu) == 1;
                if (valid) u->features = static_cast<uint16_t>(message[5] | (message[6] << 8));
            }
            if (u->state == kUcsiReadingConnectorCapability) valid = valid && length >= 2;
            if (u->state == kUcsiReadingInitialStatus) {
                valid = valid && length >= 4;
                if (valid) ucsi_parse_status(u, message, length);
            }
            if (!valid) u->errors++;
            u->init_command = u->state;
            return ucsi_command(u, kUcsiInitAck, out, kUcsiAckCommand);
        }
        break;
    case kUcsiInitAck:
        if (cci & kUcsiCciAckComplete) {
            if (u->errors) {u->state = kUcsiFailed; u->status_valid = 0; return 0;}
            switch (u->init_command) {
            case kUcsiEnablingBasic:
                return ucsi_command(u, kUcsiReadingCapability, out, kUcsiCapability);
            case kUcsiReadingCapability:
                return ucsi_command(u, kUcsiReadingConnectorCapability, out, kUcsiConnectorCapability);
            case kUcsiReadingConnectorCapability:
                return ucsi_command(u, kUcsiReadingInitialStatus, out, kUcsiStatus);
            case kUcsiReadingInitialStatus:
                return ucsi_command(u, kUcsiEnablingChanges, out, ucsi_enable_changes(u));
            default:
                u->state = kUcsiReady;
                break;
            }
            if (u->change_pending) {
                u->change_pending = 0;
                u->change_read = 1;
                return ucsi_command(u, kUcsiAskStatus, out, kUcsiStatus);
            }
            return 0;
        }
        break;
    case kUcsiAskStatus:
        if (cci & kUcsiCciCommandComplete) {
            if (!response_ok || length < 4) {
                u->errors++;
                u->status_valid = 0;
                return ucsi_command(u, kUcsiAckStatus, out, kUcsiAckCommand);
            }
            ucsi_parse_status(u, message, length);
            return ucsi_command(u, kUcsiAckStatus, out, u->change_read ? kUcsiAckChange : kUcsiAckCommand);
        }
        break;
    case kUcsiAckStatus:
        if (cci & kUcsiCciAckComplete) {
            if (!u->status_valid) {u->state = kUcsiFailed; return 0;}
            if (u->change_read) {u->change_read = 0; u->changes++;}
            if (u->change_pending) {u->change_pending = 0; u->change_read = 1; return ucsi_command(u, kUcsiAskStatus, out, kUcsiStatus);}
            u->state = kUcsiReady; u->polling = 0;
            return 0;
        }
        break;
    case kUcsiReady:
        u->polls = 0;
        if (u->change_pending) {u->change_pending = 0; u->change_read = 1; return ucsi_command(u, kUcsiAskStatus, out, kUcsiStatus);}
        return 0;
    default:
        return 0;
    }
    u->polling = 1;   /* the state did not move: the tick reads again */
    return 0;
}
/* A message of the USB-C owner. Returns the bytes to send. */
static inline uint32_t ucsi_receive(struct QcomUcsi *u, const uint8_t *data, uint32_t length, uint8_t *out) {
    if (length < 12 || ucsi_get32(data) != QCOM_UCSI_OWNER || u->state == kUcsiIdleOff || u->state == kUcsiFailed) return 0;
    const uint32_t opcode = ucsi_get32(data + 8);
    if (opcode == kUcsiOpNotify) return ucsi_read_request(out);   /* pmic_glink_ucsi_notify: the indication says only to read the CCI */
    if (opcode == kUcsiOpWrite) return ucsi_read_request(out);   /* written: read how the command went */
    if (opcode != kUcsiOpRead || length < 16 + 48) return 0;
    const uint32_t bytes = length - 16;
    if (bytes != 48 && bytes != QCOM_UCSI_V2_BUFFER) return 0;
    u->buffer_bytes = bytes;
    return ucsi_advance(u, out, data + 12);
}
/* Every kUcsiPollMs while polling is set. Returns the bytes to send. */
static inline uint32_t ucsi_tick(struct QcomUcsi *u, uint8_t *out) {
    if (!u->polling) return 0;
    if (++u->polls > kUcsiPollsPerCommand) {u->state = kUcsiFailed; u->polling = 0; return 0;}
    u->polling = 0;
    return ucsi_read_request(out);
}
#endif
