/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Tb710fuAudioEngine.h"

#include <stdbool.h>
#include <string.h>

static uint32_t step_of(const Tb710fuAudioGraph *g) {return g->step;}

/* The step the sequence goes to after this one succeeds. */
static uint32_t next_step(const Tb710fuAudioGraph *g, uint32_t step)
{
    switch (step) {
    case Tb710fuGraphSpfProbe: return Tb710fuGraphSpeakerOpen;
    case Tb710fuGraphSpeakerOpen: return Tb710fuGraphPlaybackOpen;
    case Tb710fuGraphPlaybackOpen: return Tb710fuGraphSpeakerCfg;
    case Tb710fuGraphSpeakerCfg: return Tb710fuGraphPlaybackCfg;
    case Tb710fuGraphPlaybackCfg: return Tb710fuGraphShmemCfg;
    case Tb710fuGraphShmemCfg:
        if (g->config.open_capture) return Tb710fuGraphMicOpen;
        return g->config.map_buffer ? Tb710fuGraphMap : Tb710fuGraphSpeakerPrepare;
    case Tb710fuGraphMicOpen: return Tb710fuGraphCaptureOpen;
    case Tb710fuGraphCaptureOpen: return Tb710fuGraphMicCfg;
    case Tb710fuGraphMicCfg: return Tb710fuGraphCaptureCfg;
    case Tb710fuGraphCaptureCfg:
        return g->config.map_buffer ? Tb710fuGraphMap : Tb710fuGraphSpeakerPrepare;
    case Tb710fuGraphMap: return Tb710fuGraphSpeakerPrepare;
    case Tb710fuGraphSpeakerPrepare: return Tb710fuGraphPlaybackPrepare;
    case Tb710fuGraphPlaybackPrepare: return Tb710fuGraphSpeakerStart;
    case Tb710fuGraphSpeakerStart: return Tb710fuGraphPlaybackStart;
    case Tb710fuGraphPlaybackStart:
        return g->config.open_capture ? Tb710fuGraphMicPrepare : Tb710fuGraphRunning;
    case Tb710fuGraphMicPrepare: return Tb710fuGraphCapturePrepare;
    case Tb710fuGraphCapturePrepare: return Tb710fuGraphMicStart;
    case Tb710fuGraphMicStart: return Tb710fuGraphCaptureStart;
    case Tb710fuGraphCaptureStart: return Tb710fuGraphRunning;
    default: return Tb710fuGraphFailed;
    }
}

/* What the step asks the APM for; also what a valid answer must be. */
static uint32_t step_opcode(uint32_t step, uint32_t *out_dst)
{
    if (out_dst) *out_dst = TB710FU_GPR_PORT_APM;
    switch (step) {
    case Tb710fuGraphSpfProbe: return TB710FU_GPR_OP_APM_GET_SPF_STATE;
    case Tb710fuGraphSpeakerOpen: return TB710FU_AR_OP_GRAPH_OPEN;
    case Tb710fuGraphPlaybackOpen: return TB710FU_AR_OP_GRAPH_OPEN;
    case Tb710fuGraphSpeakerCfg: return TB710FU_AR_OP_SET_CFG;
    case Tb710fuGraphPlaybackCfg: return TB710FU_AR_OP_SET_CFG;
    case Tb710fuGraphShmemCfg: return TB710FU_AR_OP_SET_CFG;
    case Tb710fuGraphSpeakerPrepare: return TB710FU_AR_OP_GRAPH_PREPARE;
    case Tb710fuGraphPlaybackPrepare: return TB710FU_AR_OP_GRAPH_PREPARE;
    case Tb710fuGraphSpeakerStart: return TB710FU_AR_OP_GRAPH_START;
    case Tb710fuGraphPlaybackStart: return TB710FU_AR_OP_GRAPH_START;
    case Tb710fuGraphMicOpen: return TB710FU_AR_OP_GRAPH_OPEN;
    case Tb710fuGraphCaptureOpen: return TB710FU_AR_OP_GRAPH_OPEN;
    case Tb710fuGraphMicCfg: return TB710FU_AR_OP_SET_CFG;
    case Tb710fuGraphCaptureCfg: return TB710FU_AR_OP_SET_CFG;
    case Tb710fuGraphMicPrepare: return TB710FU_AR_OP_GRAPH_PREPARE;
    case Tb710fuGraphCapturePrepare: return TB710FU_AR_OP_GRAPH_PREPARE;
    case Tb710fuGraphMicStart: return TB710FU_AR_OP_GRAPH_START;
    case Tb710fuGraphCaptureStart: return TB710FU_AR_OP_GRAPH_START;
    case Tb710fuGraphMap: return TB710FU_AR_OP_MEM_MAP;
    default: return 0;
    }
}

/* A subgraph command carries the subgraph id; the SET_CFG of the shared-memory endpoint goes to
 * the endpoint's own port, which is why dst is an output here. */
static uint32_t step_subgraph(uint32_t step)
{
    switch (step) {
    case Tb710fuGraphSpeakerPrepare:
    case Tb710fuGraphSpeakerStart: return TB710FU_AR_SG_SPEAKER;
    case Tb710fuGraphPlaybackPrepare:
    case Tb710fuGraphPlaybackStart: return TB710FU_AR_SG_PLAY;
    case Tb710fuGraphMicPrepare:
    case Tb710fuGraphMicStart: return TB710FU_AR_SG_MIC;
    case Tb710fuGraphCapturePrepare:
    case Tb710fuGraphCaptureStart: return TB710FU_AR_SG_CAPTURE;
    default: return 0;
    }
}

void tb710fu_graph_init(Tb710fuAudioGraph *graph, const Tb710fuAudioPort *port, const Tb710fuGraphConfig *config)
{
    if (!graph) return;
    memset(graph, 0, sizeof *graph);
    if (port) graph->port = *port;
    if (config) graph->config = *config;
    tb710fu_gpr_init(&graph->gpr, config ? config->gpr_src_domain : TB710FU_GPR_DOMAIN_APPS,
                     config ? config->gpr_dst_domain : TB710FU_GPR_DOMAIN_ADSP, TB710FU_GPR_PORT_CLIENT);
    graph->step = Tb710fuGraphSpfProbe;
    graph->state = Tb710fuAudioGraphOpen;
    graph->buffer_address = graph->config.buffer_address;
    graph->buffer_bytes = graph->config.buffer_bytes;
}

static int emit(Tb710fuAudioGraph *g, uint64_t now_us, uint8_t *packet)
{
    uint32_t dst = TB710FU_GPR_PORT_APM;
    const uint32_t opcode = step_opcode(g->step, &dst);
    uint32_t token = 0;
    uint32_t size;
    Tb710fuFormat client = g->config.speaker;
    /* The stream side stays the stereo 16-bit format the HAL writes (4096 B = 1024 frames at
     * 2ch/16-bit); the PCM converter turns it into the speaker format, which is the four-slot
     * 32-bit TDM frame the amplifiers sit on. */
    client.bits = TB710FU_AUDIO_CLIENT_PCM_BITS;
    client.channels = TB710FU_AUDIO_CLIENT_PCM_CHANNELS;

    switch (g->step) {
    case Tb710fuGraphSpfProbe: {
        /* The probe has no payload: an empty APM command header. */
        uint8_t payload[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        size = tb710fu_gpr_encode(&g->gpr, packet, TB710FU_GPR_MAX_PACKET, dst, opcode, payload, sizeof payload,
                                  &token);
        break;
    }
    case Tb710fuGraphSpeakerOpen:
        size = tb710fu_ar_open_speaker(packet, TB710FU_GPR_MAX_PACKET, &g->gpr, 0, g->config.tdm.use_tdm);
        break;
    case Tb710fuGraphPlaybackOpen:
        size = tb710fu_ar_open_playback(packet, TB710FU_GPR_MAX_PACKET, &g->gpr, 0, g->config.tdm.use_tdm);
        break;
    case Tb710fuGraphSpeakerCfg:
        size = tb710fu_ar_config_speaker(packet, TB710FU_GPR_MAX_PACKET, &g->gpr, 0, &g->config.speaker,
                                         &g->config.tdm);
        break;
    case Tb710fuGraphPlaybackCfg:
        size = tb710fu_ar_config_playback(packet, TB710FU_GPR_MAX_PACKET, &g->gpr, 0, &client,
                                          &g->config.speaker, g->config.tdm.use_tdm);
        break;
    case Tb710fuGraphShmemCfg:
        size = tb710fu_ar_config_playback_shmem(packet, TB710FU_GPR_MAX_PACKET, &g->gpr, 0, &client);
        break;
    case Tb710fuGraphSpeakerPrepare:
    case Tb710fuGraphPlaybackPrepare:
    case Tb710fuGraphSpeakerStart:
    case Tb710fuGraphPlaybackStart:
    case Tb710fuGraphMicPrepare:
    case Tb710fuGraphCapturePrepare:
    case Tb710fuGraphMicStart:
    case Tb710fuGraphCaptureStart:
        size = tb710fu_ar_graph_command(packet, TB710FU_GPR_MAX_PACKET, &g->gpr, 0, opcode, step_subgraph(g->step));
        break;
    case Tb710fuGraphMicOpen: size = tb710fu_ar_open_microphone(packet, TB710FU_GPR_MAX_PACKET, &g->gpr, 0); break;
    case Tb710fuGraphCaptureOpen: size = tb710fu_ar_open_capture(packet, TB710FU_GPR_MAX_PACKET, &g->gpr, 0); break;
    case Tb710fuGraphMicCfg:
        size = tb710fu_ar_config_microphone(packet, TB710FU_GPR_MAX_PACKET, &g->gpr, 0, &g->config.capture,
                                            &g->config.mic);
        break;
    case Tb710fuGraphCaptureCfg:
        size = tb710fu_ar_config_capture(packet, TB710FU_GPR_MAX_PACKET, &g->gpr, 0, &g->config.capture);
        break;
    case Tb710fuGraphMap:
        size = tb710fu_ar_map(packet, TB710FU_GPR_MAX_PACKET, &g->gpr, 0, g->buffer_address, g->buffer_bytes);
        break;
    default:
        return -1;
    }
    if (!size) return -1;

    /* Every builder above wrote token 0; the graph owns the real token so answers can be matched,
     * and rewrites the header's token field in place. */
    token = g->gpr.next_token + 1u;
    g->gpr.next_token = token;
    g->token = token;
    packet[16] = (uint8_t)token;
    packet[17] = (uint8_t)(token >> 8);
    packet[18] = (uint8_t)(token >> 16);
    packet[19] = (uint8_t)(token >> 24);
    g->gpr.sent++;
    /* Arm before the send: a completion that arrives while the transport is still inside send()
     * (or before it returns on another core) must find the sequence waiting for exactly this token. */
    g->waiting = 1;
    g->deadline_us = now_us + (uint64_t)TB710FU_GRAPH_STEP_MS * 1000u;
    if (!g->port.send || g->port.send(g->port.context, packet, size)) {
        g->waiting = 0;
        return -1;
    }
    return 0;
}

int tb710fu_graph_pump(Tb710fuAudioGraph *graph, uint64_t now_us)
{
    if (!graph) return -1;
    if (graph->step == Tb710fuGraphRunning) return 1;
    if (graph->step == Tb710fuGraphFailed) return -1;
    if (graph->waiting) return 0;
    uint8_t packet[TB710FU_GPR_MAX_PACKET];
    if (emit(graph, now_us, packet)) {
        graph->last_error = Tb710fuAudioErrorGraph;
        graph->step = Tb710fuGraphFailed;
        graph->failures++;
        return -1;
    }
    return 0;
}

int tb710fu_graph_packet(Tb710fuAudioGraph *graph, const uint8_t *data, uint32_t bytes)
{
    if (!graph || !data) return 0;
    Tb710fuArAnswer answer;
    const int kind = tb710fu_ar_parse(data, bytes, &answer);
    if (kind < 0) {
        graph->foreign++;
        return 0;
    }
    graph->gpr.received++;
    if (graph->step != Tb710fuGraphRunning &&
        (answer.token != graph->token || !graph->waiting)) {
        graph->foreign++;
        return 0;
    }
    if (graph->step == Tb710fuGraphRunning) {
        /* A completion must name one of the outstanding commands exactly: the token it carries and
         * the address and handle it was sent with. Anything else is not ours. A free slot holds
         * token 0, which no command ever carries, so it can never be mistaken for a match. */
        unsigned slot = 0;
        for (; slot < TB710FU_GRAPH_DATA_DEPTH; ++slot)
            if (graph->data[slot].token && graph->data[slot].token == answer.token) break;
        if (slot == TB710FU_GRAPH_DATA_DEPTH || kind != graph->data[slot].completion ||
            answer.address != graph->data[slot].address || answer.handle != graph->handle ||
            (kind == Tb710fuArReadDone && !answer.status &&
             (answer.offset > graph->data[slot].bytes ||
              answer.data_bytes > graph->data[slot].bytes - answer.offset))) {
            graph->foreign++;
            return 0;
        }
        graph->discard_completed = (graph->discard_reads >> slot) & 1u;
        graph->discard_reads &= ~(1u << slot);
        graph->data[slot].token = 0;
        if (graph->data_count) --graph->data_count;
        if (graph->data_count) {
            /* Report the oldest command still outstanding. */
            for (unsigned i = 0; i < TB710FU_GRAPH_DATA_DEPTH; ++i) {
                if (!graph->data[i].token) continue;
                graph->data_address = graph->data[i].address;
                graph->data_bytes = graph->data[i].bytes;
                graph->data_completion = graph->data[i].completion;
                graph->token = graph->data[i].token;
                break;
            }
        } else {
            graph->data_completion = 0;
        }
    } else if (kind == Tb710fuArWriteDone || kind == Tb710fuArReadDone) {
        graph->foreign++;
        return 0;
    }

    uint32_t status = 0;
    int ok = 0;
    switch (kind) {
    case Tb710fuArBasicResult:
        if (answer.result_opcode != step_opcode(graph->step, NULL)) {
            graph->foreign++;
            return 0;
        }
        status = answer.status;
        ok = status == 0;
        // A successful acknowledgement does not supply readiness or a map handle.
        if (ok && (graph->step == Tb710fuGraphSpfProbe || graph->step == Tb710fuGraphMap)) return 0;
        break;
    case Tb710fuArFrameworkState:
        if (graph->step != Tb710fuGraphSpfProbe) {
            graph->foreign++;
            return 0;
        }
        /* The APM answers 1 when AudioReach is up and 0 while it is still loading. */
        status = answer.status;
        ok = status == 1;
        break;
    case Tb710fuArMapped:
        if (graph->step != Tb710fuGraphMap) {
            graph->foreign++;
            return 0;
        }
        graph->handle = answer.handle;
        ok = answer.handle != 0;
        break;
    case Tb710fuArWriteDone:
        graph->write_done++;
        status = answer.status;
        ok = status == 0;
        break;
    case Tb710fuArReadDone:
        graph->read_done++;
        status = answer.status;
        ok = status == 0;
        break;
    default:
        graph->foreign++;
        return 0;
    }
    graph->answers++;
    graph->last_status = status;
    if (!ok) {
        graph->waiting = 0;
        graph->last_error = Tb710fuAudioErrorGraph;
        graph->failures++;
        graph->step = Tb710fuGraphFailed;
        return -1;
    }
    if (graph->step == Tb710fuGraphRunning) return 1;
    graph->waiting = 0;
    /* Once the sequence is done, only data completions come back: they free the endpoint, they
     * do not advance the sequence. */
    if (graph->step == Tb710fuGraphRunning) return 1;
    graph->retries = 0;
    const uint32_t from = step_of(graph);
    graph->step = next_step(graph, from);
    if (graph->step == Tb710fuGraphRunning)
        graph->state = graph->config.map_buffer ? Tb710fuAudioStreaming : Tb710fuAudioGraphOpen;
    return 1;
}

int tb710fu_graph_timeout(Tb710fuAudioGraph *graph, uint64_t now_us)
{
    if (!graph) return 0;
    if (graph->step == Tb710fuGraphRunning) {
        /* The DSP owns the outstanding periods until it answers them. A deadline that passes with
         * the queue non-empty means the endpoint stopped consuming, so the stream is over. */
        if (!graph->data_count) return 0;
        uint64_t earliest = UINT64_MAX;
        for (unsigned i = 0; i < TB710FU_GRAPH_DATA_DEPTH; ++i)
            if (graph->data[i].token && graph->data[i].deadline_us < earliest)
                earliest = graph->data[i].deadline_us;
        if (now_us < earliest) return 0;
    } else if (!graph->waiting || now_us < graph->deadline_us) {
        return 0;
    }
    // A timed-out stream command may still own the buffer on the DSP.
    if (graph->step != Tb710fuGraphRunning && graph->retries < 2) {
        graph->retries++;
        graph->timeouts++;
        graph->waiting = 0;
        graph->token = 0;   /* the late answer must not be taken for the retry's */
        graph->deadline_us = now_us + (uint64_t)TB710FU_GRAPH_STEP_MS * 1000u;
        return 0;
    }
    graph->timeouts++;
    graph->waiting = 0;
    graph->last_error = Tb710fuAudioErrorTimeout;
    graph->failures++;
    graph->step = Tb710fuGraphFailed;
    return 1;
}

unsigned tb710fu_graph_free_slot(const Tb710fuAudioGraph *graph)
{
    unsigned slot = 0;
    while (slot < TB710FU_GRAPH_DATA_DEPTH && graph->data[slot].token) ++slot;
    return slot;
}

/* A command slot is not a DMA address. Check all active byte ranges, including
 * requests that predate a stream restart. No addition past UINT64_MAX. */
static int in_use(const Tb710fuAudioGraph *g, uint64_t address, uint32_t bytes)
{
    for (unsigned i = 0; i < TB710FU_GRAPH_DATA_DEPTH; ++i) {
        if (!g->data[i].token) continue;
        const uint64_t start = g->data[i].address;
        if (address >= start ? address - start < g->data[i].bytes : start - address < bytes)
            return 1;
    }
    return 0;
}

int tb710fu_graph_period(const Tb710fuAudioGraph *g, int capture, uint32_t *offset)
{
    if (!g || !offset || g->step != Tb710fuGraphRunning || !g->handle ||
        (capture && !g->config.open_capture) || g->buffer_bytes < 2u * TB710FU_AUDIO_SHARED_BYTES ||
        g->buffer_address > UINT64_MAX - (2u * TB710FU_AUDIO_SHARED_BYTES - 1u)) return -1;
    if (tb710fu_graph_free_slot(g) == TB710FU_GRAPH_DATA_DEPTH) return 1;
    const uint32_t base = capture ? TB710FU_AUDIO_SHARED_BYTES : 0;
    for (unsigned i = 0; i < TB710FU_AUDIO_CHUNKS; ++i) {
        const uint32_t pos = base + i * TB710FU_AUDIO_CHUNK_BYTES;
        if (!in_use(g, g->buffer_address + pos, TB710FU_AUDIO_CHUNK_BYTES)) {
            *offset = pos;
            return 0;
        }
    }
    return 1;
}

void tb710fu_graph_retire_reads(Tb710fuAudioGraph *g)
{
    for (unsigned i = 0; i < TB710FU_GRAPH_DATA_DEPTH; ++i)
        if (g->data[i].token && g->data[i].completion == Tb710fuArReadDone)
            g->discard_reads |= 1u << i;
}

/* ARM Device mappings must not receive unaligned loads or bulk bzero. Read
 * little-endian PCM samples as bytes. The HAL always receives stereo S16. */
int tb710fu_capture_publish(Tb710fuAudioSharedHeader *ring, const volatile uint8_t *dma,
                            uint32_t offset, uint32_t bytes, uint32_t channels, uint32_t bits)
{
    if (!ring || !dma || !bytes || (channels != 1 && channels != 2) ||
        (bits != 16 && bits != 32) || offset > TB710FU_AUDIO_CHUNK_BYTES ||
        bytes > TB710FU_AUDIO_CHUNK_BYTES - offset) return -1;
    const uint32_t width = bits / 8u;
    const uint32_t frame = width * channels;
    if (bytes % frame || bytes / frame > TB710FU_AUDIO_PERIOD_FRAMES) return -1;
    const uint32_t head = __atomic_load_n(&ring->captured, __ATOMIC_RELAXED);
    const uint32_t tail = __atomic_load_n(&ring->fetched, __ATOMIC_ACQUIRE);
    if (head - tail >= TB710FU_AUDIO_CHUNKS) return 1;
    volatile uint16_t *dst = (volatile uint16_t *)((uint8_t *)ring + TB710FU_AUDIO_SHARED_HEADER +
        TB710FU_AUDIO_SHARED_BYTES + (head % TB710FU_AUDIO_CHUNKS) * TB710FU_AUDIO_CHUNK_BYTES);
    uint32_t n = 0;
    for (uint32_t i = 0; i < bytes; i += frame) {
        for (unsigned c = 0; c < 2; ++c) {
            const volatile uint8_t *p = dma + offset + i + (channels == 1 ? 0 : c * width) + width - 2u;
            dst[n++] = (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
        }
    }
    while (n < TB710FU_AUDIO_CHUNK_BYTES / 2u) dst[n++] = 0;
    __atomic_store_n(&ring->captured, head + 1u, __ATOMIC_RELEASE);
    return 0;
}

int tb710fu_capture_consume(Tb710fuAudioSharedHeader *ring, uint32_t chunk)
{
    if (!ring) return -1;
    const uint32_t tail = __atomic_load_n(&ring->fetched, __ATOMIC_RELAXED);
    const uint32_t head = __atomic_load_n(&ring->captured, __ATOMIC_ACQUIRE);
    if (head == tail || head - tail > TB710FU_AUDIO_CHUNKS || chunk != tail % TB710FU_AUDIO_CHUNKS)
        return -1;
    __atomic_store_n(&ring->fetched, tail + 1u, __ATOMIC_RELEASE);
    return 0;
}

static int submit_data(Tb710fuAudioGraph *graph, uint64_t offset, uint32_t bytes, uint64_t now_us,
                       int capture)
{
    if (!graph || graph->step != Tb710fuGraphRunning || !graph->handle ||
        (capture && !graph->config.open_capture) || !bytes ||
        offset > graph->buffer_bytes || bytes > graph->buffer_bytes - offset ||
        graph->buffer_address > UINT64_MAX - offset ||
        graph->buffer_address + offset > UINT64_MAX - (bytes - 1u)) return -1;
    /* The queue, not the single command in flight, is what limits a stream: the endpoint needs
     * several periods outstanding before it renders. */
    const unsigned slot = tb710fu_graph_free_slot(graph);
    if (slot == TB710FU_GRAPH_DATA_DEPTH) return 1;

    uint8_t packet[TB710FU_GPR_MAX_PACKET];
    const uint64_t address = graph->buffer_address + offset;
    if (in_use(graph, address, bytes)) return 1;
    const uint32_t token = graph->gpr.next_token + 1u;
    const uint32_t size = capture
        ? tb710fu_ar_read(packet, sizeof packet, &graph->gpr, token, address, graph->handle, bytes)
        : tb710fu_ar_write(packet, sizeof packet, &graph->gpr, token, address, graph->handle, bytes);
    if (!size || !graph->port.send) return -1;

    graph->gpr.next_token = token;
    graph->gpr.sent++;
    graph->data[slot].token = token;
    graph->data[slot].address = address;
    graph->data[slot].bytes = bytes;
    graph->data[slot].completion = capture ? Tb710fuArReadDone : Tb710fuArWriteDone;
    graph->data[slot].deadline_us = now_us + (uint64_t)TB710FU_GRAPH_STEP_MS * 1000u;
    ++graph->data_count;
    if (graph->data_count == 1) {
        graph->token = token;
        graph->data_address = address;
        graph->data_bytes = bytes;
        graph->data_completion = graph->data[slot].completion;
    }
    uint32_t *started = capture ? &graph->read_started : &graph->write_started;
    ++*started;
    if (graph->port.send(graph->port.context, packet, size)) {
        // A synchronous completion may already have consumed the request.
        if (!graph->data[slot].token) return graph->step == Tb710fuGraphFailed ? -1 : 0;
        graph->data[slot].token = 0;
        if (graph->data_count) --graph->data_count;
        if (!graph->data_count) graph->data_completion = 0;
        --*started;
        return -1;
    }
    return 0;
}

uint32_t tb710fu_graph_data_count(const Tb710fuAudioGraph *graph)
{
    return graph ? graph->data_count : 0u;
}

int tb710fu_graph_write(Tb710fuAudioGraph *graph, uint64_t buffer_offset, uint32_t bytes, uint64_t now_us)
{
    return submit_data(graph, buffer_offset, bytes, now_us, 0);
}

int tb710fu_graph_read(Tb710fuAudioGraph *graph, uint64_t buffer_offset, uint32_t bytes, uint64_t now_us)
{
    return submit_data(graph, buffer_offset, bytes, now_us, 1);
}
