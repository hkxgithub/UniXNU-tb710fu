// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++14 -Wall -Wextra -Werror tests/tb710fu_camera_uvc.cpp -o /tmp/tb-uvc && /tmp/tb-uvc
#include "../package/Tb710fuCamera/Tb710fuUvcStream.h"
#include "../package/Tb710fuCamera/Tb710fuCameraState.h"
#include <assert.h>
#include <stdio.h>

using namespace tb710fu_uvc;

static uint8_t pixels[kTbCamOutYuy2Bytes];

struct Buffer {
    uint8_t bytes[kMaxPayload]{};
    unsigned calls = 0;
    unsigned shortAt = 0;

    size_t writeBytes(uint32_t off, const void *src, uint32_t length) {
        assert(off <= sizeof(bytes) && length <= sizeof(bytes) - off);
        if (++calls == shortAt) --length;
        memcpy(bytes + off, src, length);
        return length;
    }
};

static void testFrames()
{
    for (size_t i = 0; i < sizeof(pixels); ++i) pixels[i] = uint8_t(i * 17u + i / 256u);
    Frame frame;
    Buffer buf;
    const uint32_t cams[] = {kTbCamRear, kTbCamFront, kTbCamRear, kTbCamFront};
    const uint32_t limits[] = {kMaxPayload, 32768, 2 * kMaxPayload, 16384};
    for (unsigned i = 0; i < 4; ++i) {
        assert(frame.complete());
        const uint32_t cam = cams[i];
        frame.begin(cam, 1000u + i);
        uint32_t consumed = 0;
        while (!frame.complete()) {
            const uint32_t n = frame.write(&buf, limits[i], cam, pixels, 0x56u);
            assert(n > kHeaderBytes && n <= limits[i] && n <= kMaxPayload);
            assert(buf.bytes[0] == kHeaderBytes);
            assert((buf.bytes[1] & 1u) == (i < 2 ? 1u : 0u));
            assert(bool(buf.bytes[1] & 2u) == frame.complete());
            uint32_t pts = 0;
            memcpy(&pts, buf.bytes + 2, sizeof(pts));
            assert(pts == 1000u + i);
            assert(memcmp(buf.bytes + kHeaderBytes, pixels + consumed, n - kHeaderBytes) == 0);
            consumed += n - kHeaderBytes;
        }
        assert(consumed == sizeof(pixels));
    }
    for (unsigned shortWrite = 1; shortWrite <= 2; ++shortWrite) {
        frame.begin(kTbCamFront, 0);
        const uint8_t oldFid = frame.fid[kTbCamFront];
        buf.calls = 0;
        buf.shortAt = shortWrite;
        assert(!frame.write(&buf, kMaxPayload, kTbCamFront, pixels, 0));
        assert(buf.calls == shortWrite && frame.complete());
        frame.begin(kTbCamFront, 1);
        assert(frame.fid[kTbCamFront] != oldFid && frame.offset == 0);
    }
    buf.calls = 0;
    assert(!frame.write(&buf, kHeaderBytes, kTbCamFront, pixels, 0));
    frame.begin(kTbCamFront, 0);
    assert(!frame.write<Buffer>(nullptr, kMaxPayload, kTbCamFront, pixels, 0));
    assert(!buf.calls);
}

static void testSourceClock()
{
    Buffer buf;
    Frame frames[kTbCamCount];
    // SOF rolls at 2048 ms, 48 MHz STC just after 89478.485 ms.
    const uint64_t starts[] = {2040000000ULL, 89478000000ULL, 8640000000000000ULL};
    for (uint64_t start : starts) {
        for (uint32_t cam = 0; cam < kTbCamCount; ++cam)
            frames[cam].begin(cam, clockTicks(start) - cam * 48u);
        const uint64_t elapsed[] = {0, 125000, 999999, 1000000, 40000000};
        for (uint64_t delay : elapsed) {
            const uint64_t ns = start + delay;
            for (uint32_t cam = 0; cam < kTbCamCount; ++cam) {
                assert(frames[cam].write(&buf, kMaxPayload, cam, pixels, ns) == kMaxPayload);
                assert((buf.bytes[1] & 0x0cu) == 0x0cu);
                uint32_t pts, stc;
                uint16_t sof;
                memcpy(&pts, buf.bytes + 2, 4);
                memcpy(&stc, buf.bytes + 6, 4);
                memcpy(&sof, buf.bytes + 10, 2);
                assert(pts == uint32_t(start / 1000 * 48) - cam * 48u);
                assert(stc - uint32_t(start / 1000 * 48) == delay / 1000 * 48);
                assert(sof == ((ns / 125000 >> 3) & 2047u));
            }
        }
    }
}

static void testQueue()
{
    RequestQueue q;
    int pipeA, pipeB, irq, req[5];
    const QueuedReq a{&req[0], &pipeA, kTbCamRear, true};
    const QueuedReq b{&req[1], &pipeB, kTbCamFront, true};
    const QueuedReq c{&req[2], &pipeA, kTbCamRear, true};
    const QueuedReq d{&req[3], &irq, kTbCamFront, false};
    QueuedReq taken{};
    void *aborted[kMaxQueue]{};
    bool start;
    assert(q.push(d, start) && !start);
    assert(q.push(a, start) && start);
    assert(q.push(b, start) && !start);
    // Failure to spawn or allocate the frame buffer completes every bulk
    // request once, leaving the interrupt request for its own abort.
    assert(q.failStart(aborted) == 2 && !q.running && q.count == 1);
    assert(aborted[0] == a.req && aborted[1] == b.req);
    assert(q.push(a, start) && start);
    assert(q.push(b, start) && !start);
    assert(q.push(c, start) && !start);
    assert(q.pop(taken) && taken.req == a.req);
    assert(!q.finish());
    assert(q.pop(taken, kTbCamRear) && taken.req == c.req);
    assert(!q.finish());
    assert(q.pop(taken) && taken.req == b.req);
    assert(q.snapshot().id[kTbCamFront]);
    assert(q.push(a, start) && !start);
    assert(q.abort(nullptr, kTbCamFront, -2, aborted) == 1);
    assert(aborted[0] == d.req && q.snapshot().id[kTbCamFront] == 0);
    assert(q.finish() == -2);
    assert(q.pop(taken) && taken.req == a.req);
    assert(!q.finish());

    // Simulate both sides of the close/submit interleaving.
    assert(!q.pop(taken));
    assert(q.push(b, start) && !start);
    assert(!q.retireIfIdle() && q.running);
    assert(q.pop(taken) && taken.req == b.req);
    assert(!q.finish() && q.retireIfIdle());
    assert(q.push(c, start) && start);
    assert(q.abort(&pipeA, kTbCamCount, -1, aborted) == 1 && aborted[0] == c.req);
    assert(q.retireIfIdle());
}

static void testQueueLimit()
{
    int req[kMaxQueue + 1], pipe;
    RequestQueue q;
    bool start;
    for (size_t i = 0; i < kMaxQueue; ++i) {
        assert(q.push({&req[i], &pipe, kTbCamRear, true}, start));
        assert(start == (i == 0));
    }
    assert(!q.push({&req[kMaxQueue], &pipe, kTbCamRear, true}, start));
    void *aborted[kMaxQueue]{};
    assert(q.failStart(aborted) == kMaxQueue);
    for (size_t i = 0; i < kMaxQueue; ++i) assert(aborted[i] == &req[i]);
}

static void testDeviceLifecycle()
{
    Devices<int> ports{};
    int a, b;
    assert(!allReady(0, 0));
    assert(ports.attach(kTbCamRear, &a));
    assert(!ports.attach(kTbCamFront, &a));
    assert(!ports.attach(kTbCamRear, &b));
    const auto old = ports.generation[kTbCamRear];
    assert(ports.publish(kTbCamRear, &a, old));
    assert(allReady(1, ports.readyMask) && !allReady(3, ports.readyMask));
    // Retry an incomplete controller, preserving the first USB device.
    assert(ports.attach(kTbCamRear, &a) && ports.generation[kTbCamRear] == old);
    assert(ports.attach(kTbCamFront, &b));
    assert(ports.publish(kTbCamFront, &b, ports.generation[kTbCamFront]));
    assert(allReady(3, ports.readyMask));
    assert(ports.detach(&a) == kTbCamRear && ports.readyMask == 2u);
    assert(ports.find(&a) == kTbCamCount && ports.find(&b) == kTbCamFront);
    assert(ports.attach(kTbCamRear, &a));  // recycled address
    assert(!ports.publish(kTbCamRear, &a, old));
    assert(ports.publish(kTbCamRear, &a, ports.generation[kTbCamRear]));
    assert(allReady(3, ports.readyMask));
}

struct SimulatedCamera {
    uint8_t storage[kTbCamCount][kTbCamOutYuy2Bytes]{};
    bool used[kTbCamCount]{};
    uint32_t active = kTbCamCount;
    unsigned opens = 0, closes = 0, grabs = 0, allocs = 0, frees = 0;
    unsigned frames[kTbCamCount]{};
    bool failAlloc = false, failOpen = false, failClose = false, failGrab = false;
    tb710fu_camera::StreamSettings settings{};
    uint32_t firstSeq = 1;
    bool automatic = true, acknowledged = true;
    unsigned resumes[kTbCamCount]{};
    uint8_t *allocFrame() {
        if (failAlloc) return nullptr;
        for (unsigned i = 0; i < kTbCamCount; ++i) {
            if (used[i]) continue;
            used[i] = true;
            ++allocs;
            return storage[i];
        }
        assert(false);
        return nullptr;
    }
    void freeFrame(uint8_t *p) {
        const unsigned idx = p == storage[0] ? 0u : 1u;
        assert(used[idx] && p == storage[idx]);
        used[idx] = false;
        ++frees;
    }
    Result open(uint32_t cam, const tb710fu_camera::StreamSettings *resume) {
        assert(active == kTbCamCount);
        if (failOpen) return Result::Open;
        const bool rear = cam == kTbCamRear;
        settings.activate(rear, automatic, resume);
        firstSeq = settings.firstSequence(rear, resume != nullptr, acknowledged);
        if (resume) ++resumes[cam];
        active = cam;
        ++opens;
        return Result::Ready;
    }
    Result close(uint32_t cam, tb710fu_camera::StreamSettings *save) {
        assert(active == cam);
        active = kTbCamCount;
        ++closes;
        if (save && !failClose) *save = settings;
        return failClose ? Result::Timeout : Result::Ready;
    }
    Result grab(uint32_t cam, uint8_t *p, uint32_t *seq) {
        assert(active == cam);
        if (failGrab) return Result::Grab;
        ++grabs;
        const uint32_t previous = *seq;
        do { ++*seq; } while (!tb710fu_camera::frameReady(*seq, previous, firstSeq));
        memset(p, int(cam * 100 + ++frames[cam]), kTbCamOutYuy2Bytes);
        return Result::Ready;
    }
    uint32_t timestamp() const { return grabs * 1234u; }
};

static void testInterleavedFrames()
{
    static SimulatedCamera hw;
    RequestQueue q{};
    Streams streams{};
    Buffer buf;
    int pipes[kTbCamCount], req;
    unsigned completed[kTbCamCount]{};
    const unsigned packets = (kTbCamOutYuy2Bytes + kMaxPayload - kHeaderBytes - 1u) /
                             (kMaxPayload - kHeaderBytes);
    assert(packets == 29u);
    // Queue depth one. Alternating USB requests must make progress even if
    // the other camera has a partially delivered frame and no queued reads.
    for (unsigned i = 0; i < 4 * packets; ++i) {
        const uint32_t cam = i & 1u;
        bool start = false;
        assert(q.push({&req, &pipes[cam], cam, true}, start) && start == (i == 0));
        QueuedReq next{};
        assert(q.pop(next) && next.camIdx == cam);
        const auto live = q.snapshot();
        assert(streams.retire(hw, live) == Result::Ready);
        assert(streams.prepare(hw, cam, live.id[cam]) == Result::Ready);
        auto &lane = streams.lanes[cam];
        assert(lane.frame.offset == (i / 2u % packets) * (kMaxPayload - kHeaderBytes));
        const uint32_t bytes = lane.frame.write(&buf, kMaxPayload, cam, lane.pixels, 0);
        assert(bytes > kHeaderBytes && bytes <= kMaxPayload);
        const auto marker = uint8_t(cam * 100 + completed[cam] + 1u);
        for (unsigned j = kHeaderBytes; j < bytes; ++j) assert(buf.bytes[j] == marker);
        assert(bool(buf.bytes[1] & 1u) == (completed[cam] == 0u));
        if (lane.frame.complete()) ++completed[cam];
        assert(!q.finish());
    }
    assert(completed[0] == 2 && completed[1] == 2);
    assert(hw.opens == 4 && hw.closes == 3 && hw.grabs == 4 && hw.allocs == 2);
    assert(streams.retire(hw, {}) == Result::Ready && hw.closes == 4 && hw.frees == 2);
    assert(q.retireIfIdle() && !q.snapshot().any());
}

static void testIndependentIdle()
{
    // Synthetic millisecond ticks. Drain only one packet on the rear, then
    // keep requesting front packets. The rear's frame must not survive.
    static SimulatedCamera hw;
    RequestQueue q{};
    Streams streams{};
    Buffer buf;
    int a, b, irq, req[5];
    const QueuedReq rear{&req[0], &a, kTbCamRear, true};
    const QueuedReq front{&req[1], &b, kTbCamFront, true};
    const QueuedReq signal{&req[2], &irq, kTbCamRear, false};
    bool start;
    auto packet = [&](uint64_t now, const QueuedReq &expected) {
        q.expireIdle(now);
        QueuedReq qr{};
        assert(q.pop(qr) && qr.req == expected.req);
        const auto live = q.snapshot();
        assert(streams.retire(hw, live) == Result::Ready);
        assert(streams.prepare(hw, qr.camIdx, live.id[qr.camIdx]) == Result::Ready);
        auto &lane = streams.lanes[qr.camIdx];
        assert(lane.frame.write(&buf, kMaxPayload, qr.camIdx, lane.pixels, 0) > kHeaderBytes);
        assert(q.finish(now + 500) == 0);
    };
    assert(q.push(rear, start, 0) && start);
    packet(0, rear);
    const uint32_t oldRear = q.snapshot().id[kTbCamRear];
    const uint8_t oldFid = buf.bytes[1] & 1u;
    assert(q.push(signal, start, 80) && !start);
    for (uint64_t now = 100; now <= 400; now += 100) {
        assert(q.push(front, start, now) && !start);
        packet(now, front);
        assert(q.expireIdle(now) == 500);
        assert(hw.frees == 0 && buf.bytes[kHeaderBytes] == 101u);
    }
    const uint32_t oldFront = q.snapshot().id[kTbCamFront];
    assert(q.expireIdle(499) == 500);
    assert(q.push(front, start, 500) && !start);
    packet(500, front);
    assert(!q.snapshot().id[kTbCamRear] && q.snapshot().id[kTbCamFront] == oldFront);
    assert(hw.active == kTbCamFront && hw.frees == 1 && hw.grabs == 2);
    assert(streams.lanes[kTbCamFront].frame.offset == 5 * (kMaxPayload - kHeaderBytes));
    assert(q.push(rear, start, 501) && !start);
    packet(501, rear);
    assert(q.snapshot().id[kTbCamRear] != oldRear && hw.grabs == 3);
    assert(buf.bytes[kHeaderBytes] == 2u && (buf.bytes[1] & 1u) != oldFid);
    assert(hw.resumes[kTbCamRear] == 0);

    // A timely queued front read must survive a slow rear switch. An
    // untimely read on the other pipe cannot rescue its expired session.
    assert(q.push(front, start, 999) && !start);
    const uint32_t secondRear = q.snapshot().id[kTbCamRear];
    assert(q.push(rear, start, 1001) && !start);
    packet(1300, front);
    assert(q.snapshot().id[kTbCamFront] == oldFront && hw.frees == 2);
    assert(buf.bytes[kHeaderBytes] == 101u && hw.active == kTbCamCount);
    packet(1301, rear);
    assert(q.snapshot().id[kTbCamRear] != secondRear && buf.bytes[kHeaderBytes] == 3u);
    assert(q.expireIdle(1799) == 1800);
    assert(q.expireIdle(1800) == 1801);
    assert(streams.retire(hw, q.snapshot()) == Result::Ready && hw.active == kTbCamRear);
    assert(!q.expireIdle(1801) && !q.snapshot().any());
    assert(streams.retire(hw, q.snapshot()) == Result::Ready);
    assert(hw.active == kTbCamCount && hw.frees == hw.allocs && hw.opens == hw.closes);
    assert(q.retireIfIdle() && q.count == 1); // the interrupt request still belongs to the host
    void *aborted[kMaxQueue];
    assert(q.abort(&irq, kTbCamCount, -1, aborted) == 1 && aborted[0] == signal.req);
}

static void testCancellationAndReopen()
{
    static SimulatedCamera hw;
    RequestQueue q{};
    Streams streams{};
    Buffer buf;
    int pipe[kTbCamCount], req;
    void *aborted[kMaxQueue];
    auto transfer = [&](uint32_t cam, bool cancel = false) {
        bool start;
        assert(q.push({&req, &pipe[cam], cam, true}, start));
        QueuedReq next{};
        assert(q.pop(next));
        const auto live = q.snapshot();
        auto rc = streams.retire(hw, live);
        if (rc == Result::Ready) rc = streams.prepare(hw, cam, live.id[cam]);
        if (rc == Result::Ready) {
            auto &lane = streams.lanes[cam];
            assert(lane.frame.write(&buf, kMaxPayload, cam, lane.pixels, 0) > kHeaderBytes);
        }
        if (cancel) {
            assert(q.abort(&pipe[cam], kTbCamCount, -1, aborted) == 0);
            assert(q.finish() == -1);
            streams.lanes[cam].frame.discard();
        } else assert(!q.finish());
        return rc;
    };
    for (unsigned i = 0; i < 58; ++i) assert(transfer(0) == Result::Ready);
    assert(hw.opens == 1 && !hw.closes && hw.allocs == 1 && hw.grabs == 2);
    assert(streams.lastSeq == 2 && streams.lanes[0].frame.complete());
    assert(transfer(0) == Result::Ready);
    hw.failAlloc = true;
    assert(transfer(1) == Result::NoMemory && hw.active == 0);
    hw.failAlloc = false;
    assert(transfer(1) == Result::Ready);
    const uint32_t old = q.snapshot().id[1];
    assert(transfer(1, true) == Result::Ready);
    assert(streams.stale(q.snapshot()));
    assert(transfer(1) == Result::Ready); // same pointer, different session
    assert(q.snapshot().id[1] != old && buf.bytes[kHeaderBytes] == 102u);
    assert(streams.lanes[1].frame.offset == kMaxPayload - kHeaderBytes);
    q.pause(1, kPortSuspended, true);
    q.pause(1, kPortPowerOff, true);
    assert(q.abort(nullptr, 1, -1, aborted) == 0);
    assert(streams.retire(hw, q.snapshot()) == Result::Ready && hw.active == kTbCamCount);
    q.pause(1, kPortSuspended, false);
    bool start;
    assert(!q.push({&req, &pipe[1], 1, true}, start));
    // The surviving camera drains its old frame even with both sensors idle.
    assert(transfer(0) == Result::Ready && hw.active == kTbCamCount);
    assert(streams.lanes[0].frame.offset == 2u * (kMaxPayload - kHeaderBytes));
    q.pause(1, kDeconfigured, true);
    q.pause(1, kPortPowerOff, false);
    assert(!q.push({&req, &pipe[1], 1, true}, start));
    q.pause(1, kDeconfigured, false);
    // Clearing soft suspend flags unblocks push, while power-off/deconfigured still block it.
    q.pause(1, kPortSuspended | kDeviceSuspended, true);
    assert(!q.push({&req, &pipe[1], 1, true}, start));
    q.pause(1, kPortSuspended | kDeviceSuspended, false);
    assert(q.push({&req, &pipe[1], 1, true}, start));
    assert(q.abort(&pipe[1], 1, -1, aborted) == 1);
    assert(q.retireIfIdle());
    hw.failOpen = true;
    assert(transfer(1) == Result::Open);
    hw.failOpen = false;
    hw.failGrab = true;
    assert(transfer(1) == Result::Grab && hw.active == kTbCamCount);
    hw.failGrab = false;
    assert(transfer(1) == Result::Ready && hw.active == 1);
    hw.failClose = true;
    streams.lanes[0].frame.discard();
    const unsigned priorOpens = hw.opens;
    assert(transfer(0) == Result::Timeout && hw.opens == priorOpens);
    hw.failClose = false;
    assert(transfer(0) == Result::Ready);
    assert(streams.retire(hw, {}) == Result::Ready && hw.allocs == hw.frees);
    assert(q.retireIfIdle());
}

// Exercise the same handoff, image controller, AF scan and first-sequence
// checks as the kernel, with independent scenes at the two sensors.
static void testAlternatingSettings()
{
    using namespace tb710fu_camera;
    static SimulatedCamera hw;
    Streams streams{};
    Sessions live{{1, 1}};
    auto capture = [&](uint32_t cam) {
        auto &lane = streams.lanes[cam];
        lane.frame.discard(); // packet-level draining is exercised above
        assert(streams.prepare(hw, cam, live.id[cam]) == Result::Ready);
        assert(!lane.resume && hw.active == cam);
    };

    for (unsigned i = 0; i < 24; ++i) {
        capture(kTbCamRear);
        auto &rear = hw.settings.image;
        auto &scan = hw.settings.focus;
        if (i == 0) {
            assert(streams.lastSeq == 1 && scan.settle == 2);
            assert(rear.exposure == 2400 && rear.analogGain == 256);
        } else {
            assert(!frameReady(1, 0, hw.firstSeq) && !frameReady(2, 0, hw.firstSeq));
            assert(streams.lastSeq == 3 && scan.settle == 0);
            assert(rear.exposure > 2400 && rear.awbRGain > 320 && rear.awbBGain < 360);
        }
        rear.adjust(true, 4, 8, 16);
        scan.measure(scan.target() == 320 ? 1000u : 10u, 80u);
        if (i == 0) assert(scan.settle == 1 && scan.target() == kCoarseStart);
        if (i == 1) assert(scan.target() == kCoarseStart + 40);
        if (i == 23) {
            assert(scan.state == 3 && scan.target() == 320 && scan.bestSharp == 1000);
            assert(rear.exposure == 3180 && rear.analogGain == 992 && rear.ispGain == 768);
        }

        capture(kTbCamFront);
        const auto &front = hw.settings.image;
        assert(streams.lastSeq == 1 && front.ispGain == 256);
        if (!i) assert(front.exposure == 2600 && front.analogGain == 512);
        else assert(front.analogGain < 512 && front.awbRGain < 320 && front.awbBGain > 360);
        hw.settings.image.adjust(false, 200, 160, 80);
    }
    assert(hw.resumes[0] == 23 && hw.resumes[1] == 23);
    assert(hw.settings.image.analogGain == 64 && hw.settings.image.exposure < 2600);

    // A manual or re-scan command while the rear sensor is off takes
    // precedence over its old locked target without resetting the exposure.
    ++hw.settings.focusRevision;
    hw.settings.focus.restart();
    capture(kTbCamRear);
    assert(hw.settings.focus.state == 1 && hw.settings.focus.target() == kCoarseStart);
    assert(hw.settings.image.exposure == 3180);
    capture(kTbCamFront);
    ++hw.settings.focusRevision;
    hw.automatic = false;
    capture(kTbCamRear);
    assert(hw.settings.focus.state == 0);
    capture(kTbCamFront);
    hw.automatic = true;
    hw.acknowledged = false;
    capture(kTbCamRear);
    assert(!hw.settings.focus.state && streams.lastSeq == 1);

    // A retired lane must not restore controls on a recycled pipe. The
    // sibling can retain its own settings until its session ends.
    capture(kTbCamFront);
    ++live.id[kTbCamRear];
    assert(streams.retire(hw, live) == Result::Ready);
    hw.acknowledged = true;
    capture(kTbCamRear);
    assert(hw.settings.image.exposure == 2400 && hw.settings.image.analogGain == 256);
    assert(hw.settings.focus.settle == 2 && streams.lastSeq == 1);
    capture(kTbCamFront);
    assert(hw.settings.image.analogGain == 64);

    // A failed handoff cannot publish or consume a saved state.
    hw.failClose = true;
    streams.lanes[kTbCamRear].frame.discard();
    assert(streams.prepare(hw, kTbCamRear, live.id[kTbCamRear]) == Result::Timeout);
    assert(!streams.lanes[0].resume && !streams.lanes[1].resume);
    hw.failClose = false;
    capture(kTbCamFront);
    assert(hw.settings.image.analogGain == 512 && streams.lastSeq == 1);
    hw.settings.image.adjust(false, 200, 160, 80);
    assert(streams.retire(hw, {}) == Result::Ready);
    capture(kTbCamFront);
    assert(hw.settings.image.analogGain == 512 && streams.lastSeq == 1);
    assert(streams.retire(hw, {}) == Result::Ready && hw.frees == hw.allocs);
}

static void testFocusAndStop()
{
    using namespace tb710fu_camera;
    assert(captureBusy(true, false) && captureBusy(false, false));
    assert(!captureBusy(false, true));
    int32_t position = 280;
    unsigned writes = 0, sleeps = 0;
    const auto delay = [&]() { ++sleeps; };
    auto move = [&](uint16_t next) {
        const uint16_t targets[] = {248, 216, 216, 184, 160};
        assert(writes < 5 && next == targets[writes]);
        return ++writes == 2 ? -1 : 0;
    };
    assert(!moveFocus(position, kCoarseStart, move, delay) && position == 248);
    assert(moveFocus(position, kCoarseStart, move, delay) && position == kCoarseStart);
    assert(moveFocus(position, kCoarseStart, move, delay) && writes == 5 && sleeps == 3);
    assert(!moveFocus(position, 1024, move, delay));
    position = kFocusUnknown;
    assert(!moveFocus(position, kCoarseStart, move, delay) && writes == 5);
}

int main()
{
    testFrames();
    testSourceClock();
    testQueue();
    testQueueLimit();
    testDeviceLifecycle();
    testInterleavedFrames();
    testIndependentIdle();
    testAlternatingSettings();
    testCancellationAndReopen();
    testFocusAndStop();
    puts("PASS TB710FU UVC frames, interleaving, per-pipe idle, AE/AWB/AF handoff, cancellation, suspend, retry and close");
}
