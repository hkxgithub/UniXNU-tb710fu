// SPDX-License-Identifier: BSD-2-Clause-Patent
// Kernel-side H4 Broadcom/Apple vendor-command compatibility shim for stock
// unmodified macOS bluetoothd + BlueTool over the WCN7850 GENI UART.
// Provenance: adapted from breezeczz/UniXNU-caihong package/PadBluetoothHciShim.inc.
//
// All standard Bluetooth Classic + LE Core HCI commands (OGF != 0x3f), ACL,
// SCO, and ISO packets pass transparently to the WCN7850 controller.
// Broadcom/Apple vendor-specific commands (OGF == 0x3f, opcodes 0xfc00..0xffff)
// and 0x0c5a/0x0c5b (Default Erroneous Data Reporting) are answered locally with
// Command Complete events so stock macOS bluetoothd initializes and operates
// the WCN7850 radio without userspace modifications.
#pragma once

#include <IOKit/IOLib.h>
#include <libkern/libkern.h>
#include <stddef.h>
#include <stdint.h>

struct Tb710fuBtVscShim {
    uint8_t txBuf[1056];
    size_t txHave;
    size_t txNeed;
    bool txReady;

    uint8_t rxBuf[1024];
    size_t rxHead;
    size_t rxLen;

    struct RxFramer {
        uint8_t hdr[7];
        size_t pos;
        size_t total;
        bool patchCmdMask;
    } rxFramer;
    bool cmdMaskPatched;

    uint32_t vscCount;
    uint32_t vscUnique;
    uint16_t vscOpcodes[24];
    uint32_t stdErrors;
    uint32_t lastStdError;
    bool hasRandomAddress;
    uint32_t leSanitizeLogs;
    uint32_t leSanitizedCount;
    uint8_t lastScanEnable;

    void reset() {
        txHave = 0;
        txNeed = 0;
        txReady = false;
        rxHead = 0;
        rxLen = 0;
        rxFramer = {};
        hasRandomAddress = false;
        leSanitizedCount = 0;
        lastScanEnable = 0xff;
    }

    void sanitizeStandardCmd(uint16_t opcode, uint8_t *params, uint8_t plen) {
        if (opcode == 0x0c03u) {
            hasRandomAddress = false;
        } else if (opcode == 0x2005u && plen == 6u) {
            hasRandomAddress = true;
        } else if (opcode == 0x200bu && plen == 7u) {
            const uint8_t origOat = params[5];
            if (!hasRandomAddress && (origOat == 0x01u || origOat == 0x03u)) {
                params[5] = uint8_t(origOat & ~0x01u);
                ++leSanitizedCount;
                if (leSanitizeLogs < 8u) {
                    ++leSanitizeLogs;
                    printf("TB710FU BT shim: sanitized 0x200b oat %u->%u\n", origOat, params[5]);
                }
            }
        } else if (opcode == 0x200cu && plen == 2u) {
            if (params[0] > 1u) params[0] = 1u;
            if (params[1] > 1u) params[1] = 1u;
        } else if (opcode == 0x2041u && plen >= 3u) {
            if (!hasRandomAddress && (params[0] == 0x01u || params[0] == 0x03u)) {
                params[0] = uint8_t(params[0] & ~0x01u);
                ++leSanitizedCount;
            }
        } else if (opcode == 0x2006u && plen == 15u) {
            if (!hasRandomAddress && (params[5] == 0x01u || params[5] == 0x03u)) {
                params[5] = uint8_t(params[5] & ~0x01u);
                ++leSanitizedCount;
            }
        } else if (opcode == 0x200du && plen == 25u) {
            if (!hasRandomAddress && (params[12] == 0x01u || params[12] == 0x03u)) {
                params[12] = uint8_t(params[12] & ~0x01u);
                ++leSanitizedCount;
            }
        } else if (opcode == 0x2043u && plen >= 10u) {
            if (!hasRandomAddress && (params[1] == 0x01u || params[1] == 0x03u)) {
                params[1] = uint8_t(params[1] & ~0x01u);
                ++leSanitizedCount;
            }
        } else if (opcode == 0x0c1au && plen == 1u) {
            lastScanEnable = params[0];
            if (leSanitizeLogs < 16u) {
                ++leSanitizeLogs;
                printf("TB710FU BT shim: 0x0c1a Write_Scan_Enable=0x%02x\n", params[0]);
            }
        }
    }

    uint8_t filterRxByte(RxFramer &f, uint8_t b, bool logPatch) {
        if (f.pos == 0) {
            f.hdr[0] = b;
            f.patchCmdMask = false;
            switch (b) {
            case 0x04: f.pos = 1; f.total = 3; break;
            case 0x03: f.pos = 1; f.total = 4; break;
            case 0x02:
            case 0x05: f.pos = 1; f.total = 5; break;
            default:   f.pos = 0; f.total = 0; break;
            }
            return b;
        }
        if (f.pos < sizeof(f.hdr)) f.hdr[f.pos] = b;
        if (logPatch && f.hdr[0] == 0x04) {
            const uint8_t event = f.hdr[1];
            if ((event == 0x03 || event == 0x06 || event == 0x08) && f.pos == 3)
                printf("TB710FU BT: hci event=0x%02x status=0x%02x\n", event, b);
            if (event == 0x3e && f.pos == 4 &&
                (f.hdr[3] == 0x01 || f.hdr[3] == 0x0a || f.hdr[3] == 0x29))
                printf("TB710FU BT: hci LE event=0x%02x status=0x%02x\n", f.hdr[3], b);
            if (event == 0x05 && f.pos == 6)
                printf("TB710FU BT: hci disconnect status=0x%02x reason=0x%02x\n", f.hdr[3], b);
        }
        if (f.hdr[0] == 0x04 && f.pos == 2) {
            f.total = 3u + b;
        } else if (f.hdr[0] == 0x03 && f.pos == 3) {
            f.total = 4u + b;
        } else if (f.hdr[0] == 0x02 && f.pos == 4) {
            f.total = 5u + (size_t(f.hdr[3]) | (size_t(b) << 8));
        } else if (f.hdr[0] == 0x05 && f.pos == 4) {
            f.total = 5u + ((size_t(f.hdr[3]) | (size_t(b) << 8)) & 0x3fffu);
        } else if (f.hdr[0] == 0x04 && f.pos == 6) {
            if (f.hdr[1] == 0x0e && f.hdr[2] == 0x44 &&
                f.hdr[4] == 0x02 && f.hdr[5] == 0x10 && b == 0x00) {
                f.patchCmdMask = true;
            }
        } else if (f.patchCmdMask && f.pos == 25) {
            const uint8_t orig = b;
            b |= 0x0cu;
            if (logPatch && !cmdMaskPatched) {
                cmdMaskPatched = true;
                printf("TB710FU BT shim: patched Read_Local_Supported_Commands[18]: 0x%02x -> 0x%02x\n",
                       orig, b);
            }
        }
        ++f.pos;
        if (f.pos >= f.total) {
            f.pos = 0;
            f.total = 0;
            f.patchCmdMask = false;
        }
        return b;
    }

    size_t forwardRealRx(const uint8_t *p, size_t n, size_t (*deliver)(const uint8_t *, size_t)) {
        size_t totalAccepted = 0;
        while (totalAccepted < n) {
            uint8_t tmp[256];
            const size_t chunk = (n - totalAccepted) < sizeof(tmp) ? (n - totalAccepted) : sizeof(tmp);
            RxFramer trial = rxFramer;
            for (size_t i = 0; i < chunk; ++i)
                tmp[i] = filterRxByte(trial, p[totalAccepted + i], false);
            const size_t took = deliver(tmp, chunk);
            for (size_t i = 0; i < took; ++i)
                (void)filterRxByte(rxFramer, p[totalAccepted + i], true);
            totalAccepted += took;
            if (took < chunk) break;
        }
        return totalAccepted;
    }

    static bool isConnectionCommand(uint16_t opcode) {
        return opcode == 0x0405u || opcode == 0x0409u ||
               opcode == 0x200du || opcode == 0x2043u;
    }

    size_t rxSpace() const { return sizeof(rxBuf) - rxLen; }

    bool enqueueRx(const uint8_t *data, size_t len) {
        if (len > rxSpace()) return false;
        for (size_t i = 0; i < len; ++i)
            rxBuf[(rxHead + rxLen + i) % sizeof(rxBuf)] = data[i];
        rxLen += len;
        return true;
    }

    void drainRx(size_t (*deliver)(const uint8_t *, size_t)) {
        while (rxLen) {
            const size_t contig = sizeof(rxBuf) - rxHead;
            const size_t chunk = rxLen < contig ? rxLen : contig;
            const size_t took = deliver(rxBuf + rxHead, chunk);
            if (!took) break;
            rxHead = (rxHead + took) % sizeof(rxBuf);
            rxLen -= took;
        }
    }

    void recordVsc(uint16_t opcode, uint8_t plen) {
        ++vscCount;
        bool seen = false;
        for (uint32_t i = 0; i < vscUnique; ++i) {
            if (vscOpcodes[i] == opcode) { seen = true; break; }
        }
        if (!seen) {
            if (vscUnique < sizeof(vscOpcodes) / sizeof(vscOpcodes[0]))
                vscOpcodes[vscUnique++] = opcode;
            printf("TB710FU BT shim: intercepted VSC 0x%04x plen=%u (count=%u)\n",
                   opcode, plen, vscCount);
        }
    }

    bool handleVsc(uint16_t opcode, const uint8_t *params, uint8_t plen) {
        (void)params;
        recordVsc(opcode, plen);
        uint8_t ev[32];
        size_t evLen = 0;
        ev[0] = 0x04;
        ev[1] = 0x0e;
        ev[3] = 0x01;
        ev[4] = uint8_t(opcode & 0xff);
        ev[5] = uint8_t((opcode >> 8) & 0xff);
        ev[6] = 0x00;

        switch (opcode) {
        case 0x0c5a:
            ev[2] = 5;
            ev[7] = 0x01;
            evLen = 8;
            break;
        case 0x0c5b:
            ev[2] = 4;
            evLen = 7;
            break;
        case 0xfc79:
            ev[2] = 10;
            ev[7] = 0x85; /* BCM4355 (v77 up-to-date in BlueTool) */
            ev[8] = 0x01;
            ev[9] = 0x00;
            ev[10] = 0x01;
            ev[11] = 0x01;
            ev[12] = 0x00;
            evLen = 13;
            break;
        case 0xfc5a:
            ev[2] = 12;
            for (unsigned i = 7; i < 15; ++i) ev[i] = 0;
            ev[7] = 0x85;
            ev[8] = 0x01;
            evLen = 15;
            break;
        case 0xfc01:
            ev[2] = 4;
            evLen = 7;
            break;
        default:
            ev[6] = 0x01; /* HCI Unknown Command */
            ev[2] = 4;
            evLen = 7;
            break;
        }
        return enqueueRx(ev, evLen);
    }

    static size_t headerSize(uint8_t type) {
        switch (type) {
        case 0x01: case 0x03: return 4;
        case 0x02: case 0x05: return 5;
        default: return 0;
        }
    }

    static size_t frameTotal(const uint8_t *hdr) {
        switch (hdr[0]) {
        case 0x01: case 0x03: return 4u + hdr[3];
        case 0x02: return 5u + (size_t(hdr[3]) | (size_t(hdr[4]) << 8));
        case 0x05: return 5u + ((size_t(hdr[3]) | (size_t(hdr[4]) << 8)) & 0x3fffu);
        default: return 0;
        }
    }

    int pullFrame(uint32_t (*take)(uint8_t *, uint32_t)) {
        if (txReady) return 1;
        for (unsigned iter = 0; iter < 4; ++iter) {
            if (txHave == 0) {
                uint8_t type = 0;
                if (!take(&type, 1u)) return 0;
                const size_t hdr = headerSize(type);
                if (!hdr) {
                    txBuf[0] = type;
                    txHave = 1;
                    txNeed = 1;
                    txReady = true;
                    return 1;
                }
                txBuf[0] = type;
                txHave = 1;
                txNeed = hdr;
            }
            const size_t hdr = headerSize(txBuf[0]);
            if (txHave < hdr) {
                const size_t got = take(txBuf + txHave, uint32_t(hdr - txHave));
                txHave += got;
                if (txHave < hdr) return 0;
                txNeed = frameTotal(txBuf);
                if (!txNeed || txNeed > sizeof(txBuf)) {
                    txReady = true;
                    return 1;
                }
            }
            if (txHave < txNeed) {
                const size_t got = take(txBuf + txHave, uint32_t(txNeed - txHave));
                txHave += got;
                if (txHave < txNeed) return 0;
            }
            if (txBuf[0] == 0x01 && txNeed >= 4) {
                const uint16_t opcode = uint16_t(txBuf[1]) | (uint16_t(txBuf[2]) << 8);
                if ((opcode >> 10) == 0x3fu || opcode == 0x0c5au || opcode == 0x0c5bu) {
                    // Real and synthesized events share a stream. Finish any partial real frame first.
                    if (rxFramer.pos != 0) return 0;
                    if (handleVsc(opcode, txBuf + 4, txBuf[3])) {
                        txHave = 0;
                        txNeed = 0;
                        return 2;
                    }
                    return 0;
                }
                sanitizeStandardCmd(opcode, txBuf + 4, txBuf[3]);
            }
            txReady = true;
            return 1;
        }
        return 0;
    }

    void consumeForwarded() {
        txHave = 0;
        txNeed = 0;
        txReady = false;
    }
};
