/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Tb710fuAudioReach.h"

#include <stdbool.h>
#include <stddef.h>

#define PARAM_HEADER 16u
#define CMD_HEADER 16u
#define PARAM_SG_CONFIG 0x08001001u
#define PARAM_CONTAINER_CONFIG 0x08001000u
#define PARAM_MODULE_LIST 0x08001002u
#define PARAM_MODULE_PROP 0x08001003u
#define PARAM_MODULE_CONN 0x08001004u
#define PARAM_SG_LIST 0x08001005u
#define PROP_SG_PERF 0x0800100Eu
#define PROP_SG_DIRECTION 0x0800100Fu
#define PROP_SG_SCENARIO 0x08001010u
#define PROP_CONT_CAPS 0x08001011u
#define PROP_CONT_POS 0x08001012u
#define PROP_CONT_STACK 0x08001013u
#define PROP_CONT_DOMAIN 0x08001014u
#define PROP_PORT_INFO 0x08001015u
#define PARAM_I2S_INTF 0x08001019u
#define PARAM_TDM_INTF 0x0800101Bu
#define PARAM_MFC_OUTPUT 0x08001024u
#define PARAM_HW_EP_MF 0x08001017u
#define PARAM_FRAME_SIZE_FACTOR 0x08001018u
/* The hardware endpoint's DMA alignment. The board's own AudioReach client (caihong's OPD2404
 * PadAudioReach.c) sends this after the frame-size factor with the value 2, "MSB aligned
 * (32-bit TDM)". Without it the sink accepted the graph and never rendered a period, so the
 * shared-memory writer never answered a WRITE_DATA. */
#define PARAM_DMA_DATA_ALIGN 0x0800106Au
#define PARAM_PCM_OUTPUT 0x08001008u
#define PARAM_MEDIA_FORMAT 0x0800100Cu
#define PARAM_CODEC_DMA_INTF 0x08001063u
#define PARAM_HW_EP_POWER_MODE 0x08001176u
#define PARAM_CLOCK_ATTR 0x0800102Cu
#define PARAM_HW_CORE 0x08001032u
#define CONTAINER_GC 0x0B001001u
#define MEDIA_PCM 0x09001000u
#define PERF_LOW_LATENCY 2u
#define DIR_TX 1u
#define DIR_RX 2u
#define SCENARIO_PLAYBACK 1u
#define SCENARIO_RECORD 2u
#define POS_STREAM 1u
#define POS_GLOBAL_DEV 4u
#define DOMAIN_ADSP 2u
#define STACK 8192u
#define OUT_PORT 1u
#define IN_PORT 2u
#define INTERLEAVED 1u
#define DEINTERLEAVED_UNPACKED 3u

typedef struct {
    uint8_t *p;
    uint32_t n, cap;
    int bad;
} W;

static void put8(W *w, uint32_t v)
{
    if (w->n + 1 > w->cap) { w->bad = 1; return; }
    w->p[w->n++] = (uint8_t)v;
}

static void put16(W *w, uint32_t v)
{
    put8(w, v);
    put8(w, v >> 8);
}

static void put32(W *w, uint32_t v)
{
    put16(w, v);
    put16(w, v >> 16);
}

static void pad_to(W *w, uint32_t end)
{
    while (!w->bad && w->n < end) put8(w, 0);
}

static uint32_t align8(uint32_t v) {return (v + 7u) & ~7u;}

static void set32(W *w, uint32_t at, uint32_t v)
{
    if (at + 4 <= w->n) {
        w->p[at] = (uint8_t)v;
        w->p[at + 1] = (uint8_t)(v >> 8);
        w->p[at + 2] = (uint8_t)(v >> 16);
        w->p[at + 3] = (uint8_t)(v >> 24);
    }
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* The GPR header of an APM packet; the size field is patched when the packet is complete. */
static void begin(W *w, uint8_t *out, uint32_t capacity, const Tb710fuGpr *gpr, uint32_t dst_port,
                  uint32_t token, uint32_t opcode)
{
    w->p = out;
    w->n = 0;
    w->cap = capacity < TB710FU_GPR_MAX_PACKET ? capacity : TB710FU_GPR_MAX_PACKET;
    w->bad = 0;
    put32(w, 0);
    put32(w, gpr->dst_domain | gpr->src_domain << 8);
    put32(w, gpr->port);
    put32(w, dst_port);
    put32(w, token);
    put32(w, opcode);
}

static uint32_t finish(W *w)
{
    if (w->bad) return 0;
    set32(w, 0, (TB710FU_GPR_VERSION & 0xfu) | (TB710FU_GPR_HEADER_BYTES / 4) << 4 | w->n << 8);
    return w->n;
}

static void cmd_header(W *w, uint32_t payload)
{
    put32(w, 0);
    put32(w, 0);
    put32(w, 0);
    put32(w, payload);
}

static uint32_t cmd_payload_start(W *w)
{
    const uint32_t at = w->n;
    cmd_header(w, 0);
    return at;
}

static void cmd_payload_end(W *w, uint32_t at) {set32(w, at + 12, w->n - at - CMD_HEADER);}

/* One parameter block: 16-byte header, body, padded to 8 bytes; the size counts body and padding. */
static uint32_t param_begin(W *w, uint32_t iid, uint32_t id)
{
    const uint32_t at = w->n;
    put32(w, iid);
    put32(w, id);
    put32(w, 0);
    put32(w, 0);
    return at;
}

static void param_end(W *w, uint32_t at)
{
    pad_to(w, at + align8(w->n - at));
    set32(w, at + 8, w->n - at - PARAM_HEADER);
}

typedef struct { uint32_t id, perf, direction, scenario; } Sg;
typedef struct { uint32_t id, position; } Container;
typedef struct { uint32_t module, iid, inputs, outputs; } Module;
typedef struct { uint32_t from, to; } Link;

static uint32_t graph_open(uint8_t *out, uint32_t capacity, const Tb710fuGpr *gpr, uint32_t token,
                           const Sg *sg, const Container *c, const Module *m, unsigned modules, const Link *l,
                           unsigned links)
{
    W w;
    begin(&w, out, capacity, gpr, TB710FU_AR_APM_IID, token, TB710FU_AR_OP_GRAPH_OPEN);
    const uint32_t cmd = cmd_payload_start(&w);
    uint32_t at = param_begin(&w, TB710FU_AR_APM_IID, PARAM_SG_CONFIG);
    put32(&w, 1);
    put32(&w, sg->id);
    put32(&w, 3);
    put32(&w, PROP_SG_PERF); put32(&w, 4); put32(&w, sg->perf);
    put32(&w, PROP_SG_DIRECTION); put32(&w, 4); put32(&w, sg->direction);
    put32(&w, PROP_SG_SCENARIO); put32(&w, 4); put32(&w, sg->scenario);
    param_end(&w, at);
    at = param_begin(&w, TB710FU_AR_APM_IID, PARAM_CONTAINER_CONFIG);
    put32(&w, 1);
    put32(&w, c->id);
    put32(&w, 4);
    put32(&w, PROP_CONT_CAPS); put32(&w, 8); put32(&w, 1); put32(&w, CONTAINER_GC);
    put32(&w, PROP_CONT_POS); put32(&w, 4); put32(&w, c->position);
    put32(&w, PROP_CONT_STACK); put32(&w, 4); put32(&w, STACK);
    put32(&w, PROP_CONT_DOMAIN); put32(&w, 4); put32(&w, DOMAIN_ADSP);
    param_end(&w, at);
    at = param_begin(&w, TB710FU_AR_APM_IID, PARAM_MODULE_LIST);
    put32(&w, 1);
    put32(&w, sg->id);
    put32(&w, c->id);
    put32(&w, modules);
    for (unsigned i = 0; i < modules; ++i) { put32(&w, m[i].module); put32(&w, m[i].iid); }
    param_end(&w, at);
    at = param_begin(&w, TB710FU_AR_APM_IID, PARAM_MODULE_PROP);
    put32(&w, modules);
    for (unsigned i = 0; i < modules; ++i) {
        put32(&w, m[i].iid); put32(&w, 1);
        put32(&w, PROP_PORT_INFO); put32(&w, 8); put32(&w, m[i].inputs); put32(&w, m[i].outputs);
    }
    param_end(&w, at);
    at = param_begin(&w, TB710FU_AR_APM_IID, PARAM_MODULE_CONN);
    put32(&w, links);
    for (unsigned i = 0; i < links; ++i) {
        put32(&w, l[i].from); put32(&w, OUT_PORT); put32(&w, l[i].to); put32(&w, IN_PORT);
    }
    param_end(&w, at);
    cmd_payload_end(&w, cmd);
    return finish(&w);
}

uint32_t tb710fu_ar_open_speaker(uint8_t *out, uint32_t capacity, const Tb710fuGpr *gpr, uint32_t token, int use_tdm)
{
    static const Sg sg = {TB710FU_AR_SG_SPEAKER, PERF_LOW_LATENCY, DIR_TX, SCENARIO_PLAYBACK};
    static const Container c = {TB710FU_AR_SG_SPEAKER, POS_STREAM};
    const Module m[] = {{use_tdm ? TB710FU_AR_MOD_TDM_SINK : TB710FU_AR_MOD_I2S_SINK,
                         TB710FU_AR_IID_SPEAKER_I2S, 1, 0}};
    return graph_open(out, capacity, gpr, token, &sg, &c, m, 1, NULL, 0);
}

uint32_t tb710fu_ar_open_playback(uint8_t *out, uint32_t capacity, const Tb710fuGpr *gpr, uint32_t token, int use_tdm)
{
    static const Sg sg = {TB710FU_AR_SG_PLAY, PERF_LOW_LATENCY, DIR_RX, SCENARIO_PLAYBACK};
    static const Container c = {TB710FU_AR_SG_PLAY, POS_STREAM};
    static const Module m[] = {{TB710FU_AR_MOD_WR_SHMEM, TB710FU_AR_IID_PLAY_SHMEM, 0, 1},
                               {TB710FU_AR_MOD_PCM_DEC, TB710FU_AR_IID_PLAY_DEC, 1, 1},
                               {TB710FU_AR_MOD_PCM_CNV, TB710FU_AR_IID_PLAY_CNV, 1, 1},
                               {TB710FU_AR_MOD_MFC, TB710FU_AR_IID_PLAY_MFC, 1, 1}};
    const Link l[] = {{TB710FU_AR_IID_PLAY_SHMEM, TB710FU_AR_IID_PLAY_DEC},
                      {TB710FU_AR_IID_PLAY_DEC, TB710FU_AR_IID_PLAY_CNV},
                      {TB710FU_AR_IID_PLAY_CNV, use_tdm ? TB710FU_AR_IID_PLAY_MFC : TB710FU_AR_IID_SPEAKER_I2S},
                      {TB710FU_AR_IID_PLAY_MFC, TB710FU_AR_IID_SPEAKER_I2S}};
    const unsigned modules = use_tdm ? 4u : 3u;
    return graph_open(out, capacity, gpr, token, &sg, &c, m, modules, l, modules);
}

uint32_t tb710fu_ar_open_microphone(uint8_t *out, uint32_t capacity, const Tb710fuGpr *gpr, uint32_t token)
{
    static const Sg sg = {TB710FU_AR_SG_MIC, PERF_LOW_LATENCY, DIR_TX, SCENARIO_RECORD};
    static const Container c = {TB710FU_AR_SG_MIC, POS_GLOBAL_DEV};
    static const Module m[] = {{TB710FU_AR_MOD_CODEC_DMA_SOURCE, TB710FU_AR_IID_MIC_DMA, 0, 1}};
    return graph_open(out, capacity, gpr, token, &sg, &c, m, 1, NULL, 0);
}

uint32_t tb710fu_ar_open_capture(uint8_t *out, uint32_t capacity, const Tb710fuGpr *gpr, uint32_t token)
{
    static const Sg sg = {TB710FU_AR_SG_CAPTURE, PERF_LOW_LATENCY, DIR_TX, SCENARIO_RECORD};
    static const Container c = {TB710FU_AR_SG_CAPTURE, POS_GLOBAL_DEV};
    static const Module m[] = {{TB710FU_AR_MOD_PCM_CNV, TB710FU_AR_IID_CAP_CNV, 1, 1},
                               {TB710FU_AR_MOD_PCM_ENC, TB710FU_AR_IID_CAP_ENC, 1, 1},
                               {TB710FU_AR_MOD_RD_SHMEM, TB710FU_AR_IID_CAP_SHMEM, 1, 0}};
    static const Link l[] = {{TB710FU_AR_IID_MIC_DMA, TB710FU_AR_IID_CAP_CNV},
                             {TB710FU_AR_IID_CAP_CNV, TB710FU_AR_IID_CAP_ENC},
                             {TB710FU_AR_IID_CAP_ENC, TB710FU_AR_IID_CAP_SHMEM}};
    return graph_open(out, capacity, gpr, token, &sg, &c, m, 3, l, 3);
}

static void hw_ep_mf(W *w, uint32_t iid, const Tb710fuFormat *f)
{
    const uint32_t at = param_begin(w, iid, PARAM_HW_EP_MF);
    put32(w, f->rate);
    put16(w, f->bits);
    put16(w, f->channels);
    put32(w, 1);
    param_end(w, at);
}

static void frame_size_factor(W *w, uint32_t iid)
{
    const uint32_t at = param_begin(w, iid, PARAM_FRAME_SIZE_FACTOR);
    put32(w, 1);
    param_end(w, at);
}

static void channel_map(W *w, unsigned channels)
{
    /* The board's four AW88461 parts hang off TDM slots 0..3 in the order left, right, left,
     * right (sm8650-lenovo-tb710fu.dts: awinic,audio-channel 0..3 with dai-tdm-slot-rx-mask
     * <1 1 1 1>). The default FL, FR, LS, RS mapping silences slots 2 and 3, so a four-channel
     * backend must repeat the front pair instead. */
    for (unsigned i = 0; i < channels; ++i) put8(w, i + 1u);
}

uint32_t tb710fu_ar_config_speaker(uint8_t *out, uint32_t capacity, const Tb710fuGpr *gpr, uint32_t token,
                                   const Tb710fuFormat *format, const Tb710fuTdmConfig *tdm)
{
    W w;
    begin(&w, out, capacity, gpr, TB710FU_AR_APM_IID, token, TB710FU_AR_OP_SET_CFG);
    const uint32_t cmd = cmd_payload_start(&w);
    if (tdm->use_tdm) {
        if (!format->channels || format->channels > tdm->slots || tdm->slots > 8u) return 0;
        const uint32_t at = param_begin(&w, TB710FU_AR_IID_SPEAKER_I2S, PARAM_TDM_INTF);
        put32(&w, tdm->lpaif);
        put32(&w, tdm->interface);
        put16(&w, tdm->ws_source);
        put16(&w, 1u);  /* drive data out */
        put32(&w, (1u << format->channels) - 1u);
        put16(&w, tdm->slots);
        put16(&w, tdm->slot_bits);
        put16(&w, 0u);  /* short sync */
        put16(&w, 0u);  /* active-high frame sync */
        put16(&w, 0u);  /* DSP_B data starts with frame sync */
        put16(&w, 0u);
        const uint32_t payload = w.n - at - PARAM_HEADER;
        param_end(&w, at);
        set32(&w, at + 8, payload);
    } else {
        const uint32_t at = param_begin(&w, TB710FU_AR_IID_SPEAKER_I2S, PARAM_I2S_INTF);
        put32(&w, tdm->lpaif);
        put32(&w, tdm->interface);
        put16(&w, tdm->sd_line);
        put16(&w, tdm->ws_source);
        param_end(&w, at);
    }
    hw_ep_mf(&w, TB710FU_AR_IID_SPEAKER_I2S, format);
    frame_size_factor(&w, TB710FU_AR_IID_SPEAKER_I2S);
    if (tdm->use_tdm) {
        /* 2 = MSB aligned. The endpoint refuses to render a 32-bit TDM frame without it, so no
         * WRITE_DATA ever completed and the amplifiers stayed muted. */
        const uint32_t align = param_begin(&w, TB710FU_AR_IID_SPEAKER_I2S, PARAM_DMA_DATA_ALIGN);
        put32(&w, 2u);
        param_end(&w, align);
    }
    cmd_payload_end(&w, cmd);
    return finish(&w);
}

uint32_t tb710fu_ar_config_microphone(uint8_t *out, uint32_t capacity, const Tb710fuGpr *gpr, uint32_t token,
                                      const Tb710fuFormat *format, const Tb710fuCaptureConfig *capture)
{
    W w;
    begin(&w, out, capacity, gpr, TB710FU_AR_APM_IID, token, TB710FU_AR_OP_SET_CFG);
    const uint32_t cmd = cmd_payload_start(&w);
    hw_ep_mf(&w, TB710FU_AR_IID_MIC_DMA, format);
    frame_size_factor(&w, TB710FU_AR_IID_MIC_DMA);
    uint32_t at = param_begin(&w, TB710FU_AR_IID_MIC_DMA, PARAM_CODEC_DMA_INTF);
    put32(&w, capture->lpaif);
    put32(&w, capture->codec_dma_index);
    put32(&w, capture->channel_mask);
    param_end(&w, at);
    at = param_begin(&w, TB710FU_AR_IID_MIC_DMA, PARAM_HW_EP_POWER_MODE);
    put32(&w, 0);
    param_end(&w, at);
    cmd_payload_end(&w, cmd);
    return finish(&w);
}

static void pcm_output(W *w, uint32_t iid, const Tb710fuFormat *f, uint32_t interleaving)
{
    const uint32_t at = param_begin(w, iid, PARAM_PCM_OUTPUT);
    put32(w, 1);
    put32(w, MEDIA_PCM);
    put32(w, (16u + f->channels + 3u) & ~3u);
    put16(w, f->bits);
    put16(w, 1);
    put16(w, f->bits);
    put16(w, f->bits - 1u);
    put16(w, 1);
    put16(w, interleaving);
    put16(w, 0);
    put16(w, f->channels);
    channel_map(w, f->channels);
    param_end(w, at);
}

uint32_t tb710fu_ar_config_playback(uint8_t *out, uint32_t capacity, const Tb710fuGpr *gpr, uint32_t token,
                                    const Tb710fuFormat *client, const Tb710fuFormat *speaker, int use_tdm)
{
    W w;
    begin(&w, out, capacity, gpr, TB710FU_AR_APM_IID, token, TB710FU_AR_OP_SET_CFG);
    const uint32_t cmd = cmd_payload_start(&w);
    pcm_output(&w, TB710FU_AR_IID_PLAY_DEC, client, INTERLEAVED);
    if (use_tdm) {
        /* The TB710FU topology converts interleaved PCM to planar PCM before the MFC upmix. */
        pcm_output(&w, TB710FU_AR_IID_PLAY_CNV, client, DEINTERLEAVED_UNPACKED);
        const uint32_t at = param_begin(&w, TB710FU_AR_IID_PLAY_MFC, PARAM_MFC_OUTPUT);
        put32(&w, speaker->rate);
        put16(&w, speaker->bits);
        put16(&w, speaker->channels);
        for (unsigned slot = 0; slot < speaker->channels; ++slot)
            put16(&w, 1u + (slot & 1u));
        param_end(&w, at);
    } else {
        pcm_output(&w, TB710FU_AR_IID_PLAY_CNV, speaker, DEINTERLEAVED_UNPACKED);
    }
    cmd_payload_end(&w, cmd);
    return finish(&w);
}

uint32_t tb710fu_ar_config_capture(uint8_t *out, uint32_t capacity, const Tb710fuGpr *gpr, uint32_t token,
                                   const Tb710fuFormat *format)
{
    W w;
    begin(&w, out, capacity, gpr, TB710FU_AR_APM_IID, token, TB710FU_AR_OP_SET_CFG);
    const uint32_t cmd = cmd_payload_start(&w);
    pcm_output(&w, TB710FU_AR_IID_CAP_CNV, format, INTERLEAVED);
    pcm_output(&w, TB710FU_AR_IID_CAP_ENC, format, INTERLEAVED);
    cmd_payload_end(&w, cmd);
    return finish(&w);
}

uint32_t tb710fu_ar_config_playback_shmem(uint8_t *out, uint32_t capacity, const Tb710fuGpr *gpr,
                                          uint32_t token, const Tb710fuFormat *format)
{
    W w;
    begin(&w, out, capacity, gpr, TB710FU_AR_IID_PLAY_SHMEM, token, TB710FU_AR_OP_SET_CFG);
    const uint32_t cmd = cmd_payload_start(&w);
    const uint32_t at = param_begin(&w, TB710FU_AR_IID_PLAY_SHMEM, PARAM_MEDIA_FORMAT);
    const uint32_t body = align8(12u + 16u + format->channels);
    put32(&w, 1);
    put32(&w, MEDIA_PCM);
    put32(&w, body + PARAM_HEADER - 12u);
    put32(&w, format->rate);
    put16(&w, format->bits);
    put16(&w, 1);
    put16(&w, format->bits);
    put16(&w, format->bits - 1u);
    put16(&w, 1);
    put16(&w, format->channels);
    channel_map(&w, format->channels);
    param_end(&w, at);
    cmd_payload_end(&w, cmd);
    return finish(&w);
}

uint32_t tb710fu_ar_graph_command(uint8_t *out, uint32_t capacity, const Tb710fuGpr *gpr, uint32_t token,
                                  uint32_t opcode, uint32_t subgraph)
{
    W w;
    begin(&w, out, capacity, gpr, TB710FU_AR_APM_IID, token, opcode);
    const uint32_t cmd = cmd_payload_start(&w);
    const uint32_t at = param_begin(&w, TB710FU_AR_APM_IID, PARAM_SG_LIST);
    put32(&w, 1);
    put32(&w, subgraph);
    param_end(&w, at);
    cmd_payload_end(&w, cmd);
    return finish(&w);
}

uint32_t tb710fu_ar_map(uint8_t *out, uint32_t capacity, const Tb710fuGpr *gpr, uint32_t token,
                        uint64_t address, uint32_t bytes)
{
    W w;
    begin(&w, out, capacity, gpr, TB710FU_AR_APM_IID, token, TB710FU_AR_OP_MEM_MAP);
    put16(&w, 3);              /* shared, 8-byte aligned, 4 KiB pool */
    put16(&w, 1);              /* one region */
    put32(&w, 0);              /* no flags */
    put32(&w, (uint32_t)address);
    put32(&w, (uint32_t)(address >> 32));
    put32(&w, (bytes + 4095u) & ~4095u);
    pad_to(&w, w.n + CMD_HEADER);
    return finish(&w);
}

uint32_t tb710fu_ar_unmap(uint8_t *out, uint32_t capacity, const Tb710fuGpr *gpr, uint32_t token,
                          uint32_t handle)
{
    W w;
    begin(&w, out, capacity, gpr, TB710FU_AR_APM_IID, token, TB710FU_AR_OP_MEM_UNMAP);
    put32(&w, handle);
    pad_to(&w, w.n + CMD_HEADER);
    return finish(&w);
}

uint32_t tb710fu_ar_write(uint8_t *out, uint32_t capacity, const Tb710fuGpr *gpr, uint32_t token,
                          uint64_t address, uint32_t handle, uint32_t bytes)
{
    W w;
    begin(&w, out, capacity, gpr, TB710FU_AR_IID_PLAY_SHMEM, token, TB710FU_AR_OP_WRITE);
    put32(&w, (uint32_t)address);
    put32(&w, (uint32_t)(address >> 32));
    put32(&w, handle);
    put32(&w, bytes);
    put32(&w, 0); put32(&w, 0); put32(&w, 0);                  /* no time stamp, no flags */
    put32(&w, 0); put32(&w, 0); put32(&w, 0); put32(&w, 0);     /* no metadata */
    return finish(&w);
}

uint32_t tb710fu_ar_read(uint8_t *out, uint32_t capacity, const Tb710fuGpr *gpr, uint32_t token,
                         uint64_t address, uint32_t handle, uint32_t bytes)
{
    W w;
    begin(&w, out, capacity, gpr, TB710FU_AR_IID_CAP_SHMEM, token, TB710FU_AR_OP_READ);
    put32(&w, (uint32_t)address);
    put32(&w, (uint32_t)(address >> 32));
    put32(&w, handle);
    put32(&w, bytes);
    put32(&w, 0); put32(&w, 0); put32(&w, 0); put32(&w, 0);
    return finish(&w);
}

static uint32_t prm_clock_attr(uint8_t *out, uint32_t capacity, const Tb710fuGpr *gpr, uint32_t token,
                               uint32_t clock_id, uint32_t hz, uint32_t attribute)
{
    W w;
    begin(&w, out, capacity, gpr, TB710FU_GPR_PORT_PRM, token,
          hz ? TB710FU_AR_OP_PRM_REQUEST : TB710FU_AR_OP_PRM_RELEASE);
    const uint32_t cmd = cmd_payload_start(&w);
    const uint32_t at = param_begin(&w, TB710FU_GPR_PORT_PRM, PARAM_CLOCK_ATTR);
    put32(&w, 1);
    put32(&w, clock_id);
    if (hz) {
        put32(&w, hz);
        put32(&w, attribute);
        put32(&w, 0);
    }
    set32(&w, at + 8, w.n - at - PARAM_HEADER);   /* exact size: the reference client does not pad these */
    cmd_payload_end(&w, cmd);
    return finish(&w);
}

uint32_t tb710fu_ar_prm_clock(uint8_t *out, uint32_t capacity, const Tb710fuGpr *gpr, uint32_t token,
                              uint32_t clock_id, uint32_t hz)
{
    return prm_clock_attr(out, capacity, gpr, token, clock_id, hz, 1);
}

uint32_t tb710fu_ar_prm_vote(uint8_t *out, uint32_t capacity, const Tb710fuGpr *gpr, uint32_t token,
                             uint32_t block, int enable)
{
    W w;
    begin(&w, out, capacity, gpr, TB710FU_GPR_PORT_PRM, token,
          enable ? TB710FU_AR_OP_PRM_REQUEST : TB710FU_AR_OP_PRM_RELEASE);
    const uint32_t cmd = cmd_payload_start(&w);
    const uint32_t at = param_begin(&w, TB710FU_GPR_PORT_PRM, PARAM_HW_CORE);
    put32(&w, block);
    set32(&w, at + 8, w.n - at - PARAM_HEADER);
    cmd_payload_end(&w, cmd);
    return finish(&w);
}

int tb710fu_ar_parse(const uint8_t *in, uint32_t length, Tb710fuArAnswer *a)
{
    Tb710fuGprPacket p;
    for (unsigned i = 0; i < sizeof *a; ++i) ((uint8_t *)a)[i] = 0;
    if (tb710fu_gpr_decode(in, length, &p) != Tb710fuGprOk) return Tb710fuArBad;
    a->opcode = p.opcode;
    a->token = p.token;
    a->src_port = p.src_port;
    const uint8_t *d = p.payload;
    switch (p.opcode) {
    case TB710FU_GPR_OP_BASIC_RESULT:
        if (p.payload_bytes < 8) return Tb710fuArBad;
        a->result_opcode = le32(d);
        a->status = le32(d + 4);
        return Tb710fuArBasicResult;
    case TB710FU_AR_OP_PRM_REQUEST_DONE:
    case TB710FU_AR_OP_PRM_RELEASE_DONE:
        if (p.payload_bytes < 4) return Tb710fuArBad;
        a->status = le32(d + (p.payload_bytes >= 8 ? 4 : 0));
        return Tb710fuArPrmDone;
    case TB710FU_GPR_OP_APM_SPF_STATE:
        if (p.payload_bytes < 4) return Tb710fuArBad;
        a->status = le32(d);
        return Tb710fuArFrameworkState;
    case TB710FU_AR_OP_MEM_MAP_DONE:
        if (p.payload_bytes < 4) return Tb710fuArBad;
        a->handle = le32(d);
        return Tb710fuArMapped;
    case TB710FU_AR_OP_WRITE_DONE:
        if (p.payload_bytes < 16) return Tb710fuArBad;
        a->address = le32(d) | (uint64_t)le32(d + 4) << 32;
        a->handle = le32(d + 8);
        a->status = le32(d + 12);
        return Tb710fuArWriteDone;
    case TB710FU_AR_OP_READ_DONE:
        if (p.payload_bytes < 56) return Tb710fuArBad;
        a->status = le32(d);
        a->address = le32(d + 4) | (uint64_t)le32(d + 8) << 32;
        a->handle = le32(d + 12);
        a->data_bytes = le32(d + 16);
        /* Real SM8650 ADSP sends a 56-byte READ_DONE_V2 (d+20 is timestamp_lsw, no offset field). */
        a->offset = (p.payload_bytes >= 60) ? le32(d + 20) : 0u;
        return Tb710fuArReadDone;
    default:
        return Tb710fuArUnknown;
    }
}
