/**
 * @file kws_engine.c
 * @brief Ultra-lightweight pure-C99 streaming Keyword Spotting (KWS) engine
 *        for "你好小智" (Ni Hao Xiao Zhi) on ARMv7 Cortex-A5 (56MB RAM).
 *
 * Zero external ML runtime dependencies:
 * - Frontend: 16kHz mono -> pre-emphasis(0.97) -> 400-sample Hamming window (hop 160)
 *             -> 512-pt Radix-2 FFT -> 32 HTK log-Mel bins (80..7600Hz) -> per-window CMVN
 * - Network:  Conv1d(32->48,k5,s2) + 4x Depthwise-Separable Conv1d(->64) + Avg/MaxPool + Linear(128->2)
 * - Memory:   ~240 KB total RAM (weights ~97 KB + activations ~32 KB + ring buffer ~16 KB)
 */

#include "kws_engine.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Self-contained math helpers: zero libm.so symbol dependency on stripped uClibc rootfs */
static double kws_sin_d(double x)
{
    const double two_pi = 2.0 * M_PI;
    while (x > M_PI) x -= two_pi;
    while (x < -M_PI) x += two_pi;
    double x2 = x * x;
    double term = x, sum = x;
    for (int k = 1; k <= 9; k++) {
        term = -term * x2 / (double)((2 * k) * (2 * k + 1));
        sum += term;
    }
    return sum;
}

static double kws_cos_d(double x)
{
    return kws_sin_d(x + 0.5 * M_PI);
}

static float kws_sqrtf(float x)
{
    if (x <= 0.0f) return 0.0f;
    union { float f; uint32_t u; } v = { x };
    v.u = (v.u >> 1) + 0x1fc00000u;
    float r = v.f;
    r = 0.5f * (r + x / r);
    r = 0.5f * (r + x / r);
    r = 0.5f * (r + x / r);
    r = 0.5f * (r + x / r);
    return r;
}

static float kws_logf(float x)
{
    if (x <= 1e-12f) return -27.631021f;
    union { float f; uint32_t u; } v = { x };
    int e = (int)((v.u >> 23) & 0xffu) - 127;
    v.u = (v.u & 0x007fffffu) | 0x3f800000u; /* m in [1, 2) */
    float m = v.f;
    if (m > 1.41421356f) { m *= 0.5f; e += 1; }
    float y = (m - 1.0f) / (m + 1.0f);
    float y2 = y * y;
    float p = y * (2.0f + y2 * (0.66666667f + y2 * (0.4f + y2 * (0.28571429f + y2 * 0.22222222f))));
    return p + (float)e * 0.69314718056f;
}

static float kws_expf(float x)
{
    if (x > 40.0f) return 2.3538527e17f;
    if (x < -40.0f) return 0.0f;
    float z = x * 1.44269504089f;
    int k = (z >= 0.0f) ? (int)(z + 0.5f) : (int)(z - 0.5f);
    float r = x - (float)k * 0.69314718056f;
    float poly = 1.0f + r * (1.0f + r * (0.5f + r * (0.16666667f + r * (0.04166667f + r * 0.00833333f))));
    union { float f; uint32_t u; } sc;
    int ek = k + 127;
    if (ek < 1) return 0.0f;
    if (ek > 254) ek = 254;
    sc.u = (uint32_t)ek << 23;
    return poly * sc.f;
}

#define KWS_SR           16000
#define KWS_N_FFT        512
#define KWS_N_BINS       (KWS_N_FFT / 2 + 1) /* 257 */
#define KWS_WIN_LEN      400
#define KWS_HOP_LEN      160
#define KWS_N_MELS       32
#define KWS_WIN_FRAMES   128
#define KWS_INFER_STRIDE 8    /* 80 ms per inference (2x lower latency) */
#define KWS_COOLDOWN_INF 24   /* 24 * 80ms = 1.92 s refractory cooldown */

#define KWS_MAGIC        0x53574B5Au /* "ZKWS" little-endian */
#define KWS_MODEL_VER    2u          /* v2 = 3-class (0=bg, 1=智伴智伴, 2=你好小智) */
#define KWS_NUM_CLASSES  3
#define KWS_EXPECT_FLOATS 25043u

struct kws_engine {
    /* Model weights (all BN folded into conv w/b) */
    float *weights;
    float threshold;

    /* Layer weight/bias pointers into weights[] */
    const float *stem_w, *stem_b;
    const float *b1_dw, *b1_db, *b1_pw, *b1_pb;
    const float *b2_dw, *b2_db, *b2_pw, *b2_pb;
    const float *b3_dw, *b3_db, *b3_pw, *b3_pb;
    const float *b4_dw, *b4_db, *b4_pw, *b4_pb;
    const float *fc_w, *fc_b;

    /* Precomputed frontend tables */
    float hamming[KWS_WIN_LEN];
    float mel_fb[KWS_N_MELS][KWS_N_BINS];
    float fft_cos[KWS_N_FFT / 2];
    float fft_sin[KWS_N_FFT / 2];
    uint16_t bitrev[KWS_N_FFT];

    /* Streaming PCM & log-Mel ring buffer */
    float pcm_buf[KWS_WIN_LEN];
    int pcm_fill;
    float prev_sample;
    int32_t win_peak_abs; /* Peak int16 amplitude in recent stride for dead-silence gating */

    float mel_ring[KWS_WIN_FRAMES][KWS_N_MELS];
    int ring_pos;
    int frames_seen;
    int hop_accum;

    /* Trigger debounce & cooldown */
    int consec_hits;
    int last_cls;
    int cooldown_steps;

    /* Scratch activation buffers (static inside struct -> zero malloc during audio callback) */
    float feat_in[KWS_N_MELS * KWS_WIN_FRAMES]; /* [32, 128] */
    float act_a[64 * 64];                        /* max [48, 64] or [64, 32] */
    float act_b[64 * 64];
};

static void init_frontend_tables(kws_engine_t *eng)
{
    for (int i = 0; i < KWS_WIN_LEN; i++) {
        eng->hamming[i] = (float)(0.54 - 0.46 * kws_cos_d(2.0 * M_PI * (double)i / (double)(KWS_WIN_LEN - 1)));
    }

    /* Bit-reversal & twiddle factors for 512-pt radix-2 FFT */
    for (int i = 0; i < KWS_N_FFT; i++) {
        uint16_t x = (uint16_t)i, r = 0;
        for (int b = 0; b < 9; b++) {
            r = (uint16_t)((r << 1) | (x & 1u));
            x >>= 1;
        }
        eng->bitrev[i] = r;
    }
    for (int i = 0; i < KWS_N_FFT / 2; i++) {
        double ang = -2.0 * M_PI * (double)i / (double)KWS_N_FFT;
        eng->fft_cos[i] = (float)kws_cos_d(ang);
        eng->fft_sin[i] = (float)kws_sin_d(ang);
    }

    /* Exact precomputed HTK Mel filterbank bin edges: 32 bins from 80Hz to 7600Hz (SR=16000, N_FFT=512) */
    memset(eng->mel_fb, 0, sizeof(eng->mel_fb));
    static const int bins[KWS_N_MELS + 2] = {
        2, 4, 6, 8, 10, 13, 15, 18, 21, 25, 28, 32, 36, 41, 45, 50,
        56, 62, 68, 75, 82, 90, 98, 107, 117, 127, 138, 150, 163, 177, 192, 208, 225, 243
    };
    for (int m = 0; m < KWS_N_MELS; m++) {
        int b0 = bins[m], b1 = bins[m + 1], b2 = bins[m + 2];
        if (b1 <= b0) b1 = b0 + 1;
        if (b2 <= b1) b2 = b1 + 1;
        for (int k = b0; k < b1 && k < KWS_N_BINS; k++) {
            if (k >= 0) eng->mel_fb[m][k] = (float)(k - b0) / (float)(b1 - b0);
        }
        for (int k = b1; k < b2 && k < KWS_N_BINS; k++) {
            if (k >= 0) eng->mel_fb[m][k] = (float)(b2 - k) / (float)(b2 - b1);
        }
    }
}

/* Compute 32 log-Mel features from one 400-sample pre-emphasized frame */
static void compute_frame_log_mel(const kws_engine_t *eng, const float *frame400, float out_mel[KWS_N_MELS])
{
    float re[KWS_N_FFT];
    float im[KWS_N_FFT];

    for (int i = 0; i < KWS_WIN_LEN; i++) {
        int r = eng->bitrev[i];
        re[r] = frame400[i] * eng->hamming[i];
        im[r] = 0.0f;
    }
    for (int i = KWS_WIN_LEN; i < KWS_N_FFT; i++) {
        int r = eng->bitrev[i];
        re[r] = 0.0f;
        im[r] = 0.0f;
    }

    /* Iterative radix-2 Cooley-Tukey FFT */
    for (int len = 2; len <= KWS_N_FFT; len <<= 1) {
        int half = len >> 1;
        int step = KWS_N_FFT / len;
        for (int i = 0; i < KWS_N_FFT; i += len) {
            for (int j = 0; j < half; j++) {
                int tw = j * step;
                float wr = eng->fft_cos[tw];
                float wi = eng->fft_sin[tw];
                int u = i + j;
                int v = u + half;
                float tr = wr * re[v] - wi * im[v];
                float ti = wr * im[v] + wi * re[v];
                re[v] = re[u] - tr;
                im[v] = im[u] - ti;
                re[u] += tr;
                im[u] += ti;
            }
        }
    }

    float power[KWS_N_BINS];
    for (int k = 0; k < KWS_N_BINS; k++) {
        power[k] = re[k] * re[k] + im[k] * im[k];
    }

    for (int m = 0; m < KWS_N_MELS; m++) {
        float sum = 0.0f;
        const float *fb = eng->mel_fb[m];
        for (int k = 0; k < KWS_N_BINS; k++) {
            if (fb[k] > 0.0f) sum += power[k] * fb[k];
        }
        if (sum < 1e-10f) sum = 1e-10f;
        out_mel[m] = kws_logf(sum);
    }
}

/* Standard Conv1d [Cin, Tin] -> [Cout, Tout], pad = k/2, with ReLU */
static void conv1d_relu(const float *in, int cin, int tin,
                        const float *w, const float *b,
                        int cout, int k, int stride, float *out)
{
    int pad = k / 2;
    int tout = (tin + 2 * pad - k) / stride + 1;
    for (int oc = 0; oc < cout; oc++) {
        const float *w_oc = w + oc * cin * k;
        float bias = b[oc];
        float *o_row = out + oc * tout;
        for (int ot = 0; ot < tout; ot++) {
            int t_base = ot * stride - pad;
            float acc = bias;
            for (int ic = 0; ic < cin; ic++) {
                const float *in_row = in + ic * tin;
                const float *w_ic = w_oc + ic * k;
                for (int ki = 0; ki < k; ki++) {
                    int ti = t_base + ki;
                    if ((unsigned)ti < (unsigned)tin) {
                        acc += in_row[ti] * w_ic[ki];
                    }
                }
            }
            o_row[ot] = (acc > 0.0f) ? acc : 0.0f;
        }
    }
}

/* Depthwise Conv1d [C, Tin] -> [C, Tout], pad = k/2, with ReLU */
static void dwconv1d_relu(const float *in, int c, int tin,
                          const float *w, const float *b,
                          int k, int stride, float *out)
{
    int pad = k / 2;
    int tout = (tin + 2 * pad - k) / stride + 1;
    for (int ch = 0; ch < c; ch++) {
        const float *in_row = in + ch * tin;
        const float *w_ch = w + ch * k;
        float bias = b[ch];
        float *o_row = out + ch * tout;
        for (int ot = 0; ot < tout; ot++) {
            int t_base = ot * stride - pad;
            float acc = bias;
            for (int ki = 0; ki < k; ki++) {
                int ti = t_base + ki;
                if ((unsigned)ti < (unsigned)tin) {
                    acc += in_row[ti] * w_ch[ki];
                }
            }
            o_row[ot] = (acc > 0.0f) ? acc : 0.0f;
        }
    }
}

/* Pointwise Conv1d (k=1, stride=1) [Cin, T] -> [Cout, T], with ReLU */
static void pwconv1d_relu(const float *in, int cin, int tlen,
                          const float *w, const float *b,
                          int cout, float *out)
{
    for (int oc = 0; oc < cout; oc++) {
        const float *w_oc = w + oc * cin;
        float bias = b[oc];
        float *o_row = out + oc * tlen;
        for (int t = 0; t < tlen; t++) {
            o_row[t] = bias;
        }
        for (int ic = 0; ic < cin; ic++) {
            float wt = w_oc[ic];
            const float *in_row = in + ic * tlen;
            for (int t = 0; t < tlen; t++) {
                o_row[t] += in_row[t] * wt;
            }
        }
        for (int t = 0; t < tlen; t++) {
            if (o_row[t] < 0.0f) o_row[t] = 0.0f;
        }
    }
}

/* Run neural network on normalized eng->feat_in [32, 128]
 * Returns max wake-word probability across classes 1 ("智伴智伴") and 2 ("你好小智"),
 * and writes winning class id (1 or 2) into *out_cls if non-NULL. */
static float run_network(kws_engine_t *eng, int *out_cls)
{
    /* Stem: [32, 128] -> [48, 64] */
    conv1d_relu(eng->feat_in, 32, 128, eng->stem_w, eng->stem_b, 48, 5, 2, eng->act_a);

    /* Block 1: [48, 64] -> [48, 32] -> [64, 32] */
    dwconv1d_relu(eng->act_a, 48, 64, eng->b1_dw, eng->b1_db, 5, 2, eng->act_b);
    pwconv1d_relu(eng->act_b, 48, 32, eng->b1_pw, eng->b1_pb, 64, eng->act_a);

    /* Block 2: [64, 32] -> [64, 16] -> [64, 16] */
    dwconv1d_relu(eng->act_a, 64, 32, eng->b2_dw, eng->b2_db, 5, 2, eng->act_b);
    pwconv1d_relu(eng->act_b, 64, 16, eng->b2_pw, eng->b2_pb, 64, eng->act_a);

    /* Block 3: [64, 16] -> [64, 8] -> [64, 8] */
    dwconv1d_relu(eng->act_a, 64, 16, eng->b3_dw, eng->b3_db, 5, 2, eng->act_b);
    pwconv1d_relu(eng->act_b, 64, 8, eng->b3_pw, eng->b3_pb, 64, eng->act_a);

    /* Block 4: [64, 8] -> [64, 8] -> [64, 8] */
    dwconv1d_relu(eng->act_a, 64, 8, eng->b4_dw, eng->b4_db, 3, 1, eng->act_b);
    pwconv1d_relu(eng->act_b, 64, 8, eng->b4_pw, eng->b4_pb, 64, eng->act_a);

    /* Global AvgPool + MaxPool -> [128] */
    float pooled[128];
    for (int ch = 0; ch < 64; ch++) {
        const float *row = eng->act_a + ch * 8;
        float sum = row[0], mx = row[0];
        for (int t = 1; t < 8; t++) {
            sum += row[t];
            if (row[t] > mx) mx = row[t];
        }
        pooled[ch] = sum * 0.125f;
        pooled[64 + ch] = mx;
    }

    /* Linear(128 -> 3) + Softmax */
    float logits[KWS_NUM_CLASSES];
    for (int c = 0; c < KWS_NUM_CLASSES; c++) {
        float acc = eng->fc_b[c];
        const float *wc = eng->fc_w + c * 128;
        for (int i = 0; i < 128; i++) {
            acc += pooled[i] * wc[i];
        }
        logits[c] = acc;
    }
    float mx = logits[0];
    if (logits[1] > mx) mx = logits[1];
    if (logits[2] > mx) mx = logits[2];
    float e0 = kws_expf(logits[0] - mx);
    float e1 = kws_expf(logits[1] - mx);
    float e2 = kws_expf(logits[2] - mx);
    float inv_sum = 1.0f / (e0 + e1 + e2 + 1e-12f);
    float p1 = e1 * inv_sum; /* 智伴智伴 */
    float p2 = e2 * inv_sum; /* 你好小智 */
    if (p1 >= p2) {
        if (out_cls) *out_cls = 1;
        return p1;
    } else {
        if (out_cls) *out_cls = 2;
        return p2;
    }
}

static float run_ring_inference(kws_engine_t *eng, int *out_cls)
{
    /* Linearize mel_ring [oldest..newest] into feat_in [32, 128] and apply per-window CMVN */
    double sum = 0.0;
    for (int t = 0; t < KWS_WIN_FRAMES; t++) {
        int ridx = (eng->ring_pos + t) & (KWS_WIN_FRAMES - 1);
        const float *src = eng->mel_ring[ridx];
        for (int m = 0; m < KWS_N_MELS; m++) {
            float v = src[m];
            eng->feat_in[m * KWS_WIN_FRAMES + t] = v;
            sum += (double)v;
        }
    }
    const int total = KWS_N_MELS * KWS_WIN_FRAMES;
    float mu = (float)(sum / (double)total);
    double var_sum = 0.0;
    for (int i = 0; i < total; i++) {
        float d = eng->feat_in[i] - mu;
        var_sum += (double)(d * d);
    }
    float inv_sd = 1.0f / kws_sqrtf((float)(var_sum / (double)total) + 1e-5f);
    for (int i = 0; i < total; i++) {
        eng->feat_in[i] = (eng->feat_in[i] - mu) * inv_sd;
    }
    return run_network(eng, out_cls);
}

static kws_engine_t *kws_engine_init_from_header_and_weights(const uint32_t hdr[6], float *weights)
{
    kws_engine_t *eng = (kws_engine_t *)calloc(1, sizeof(kws_engine_t));
    if (!eng) {
        free(weights);
        return NULL;
    }
    eng->weights = weights;
    eng->threshold = (hdr[5] >= 500u && hdr[5] <= 990u) ? ((float)hdr[5] / 1000.0f) : 0.85f;

    /* Map layer pointers sequentially matching train_kws.py export order */
    const float *p = eng->weights;
    eng->stem_w = p; p += 48 * 32 * 5; eng->stem_b = p; p += 48;
    eng->b1_dw  = p; p += 48 * 5;      eng->b1_db  = p; p += 48;
    eng->b1_pw  = p; p += 64 * 48;     eng->b1_pb  = p; p += 64;
    eng->b2_dw  = p; p += 64 * 5;      eng->b2_db  = p; p += 64;
    eng->b2_pw  = p; p += 64 * 64;     eng->b2_pb  = p; p += 64;
    eng->b3_dw  = p; p += 64 * 5;      eng->b3_db  = p; p += 64;
    eng->b3_pw  = p; p += 64 * 64;     eng->b3_pb  = p; p += 64;
    eng->b4_dw  = p; p += 64 * 3;      eng->b4_db  = p; p += 64;
    eng->b4_pw  = p; p += 64 * 64;     eng->b4_pb  = p; p += 64;
    eng->fc_w   = p; p += KWS_NUM_CLASSES * 128; eng->fc_b = p; p += KWS_NUM_CLASSES;

    init_frontend_tables(eng);
    kws_engine_reset(eng);
    return eng;
}

kws_engine_t *kws_engine_create_from_mem(const void *data, size_t len)
{
    size_t need = 6u * sizeof(uint32_t) + KWS_EXPECT_FLOATS * sizeof(float);
    if (!data || len < need)
        return NULL;

    uint32_t hdr[6];
    memcpy(hdr, data, sizeof(hdr));
    if (hdr[0] != KWS_MAGIC || hdr[1] != KWS_MODEL_VER ||
        hdr[2] != KWS_N_MELS || hdr[3] != KWS_WIN_FRAMES ||
        hdr[4] != KWS_EXPECT_FLOATS) {
        return NULL;
    }

    float *weights = (float *)malloc(KWS_EXPECT_FLOATS * sizeof(float));
    if (!weights)
        return NULL;
    memcpy(weights, (const uint8_t *)data + sizeof(hdr), KWS_EXPECT_FLOATS * sizeof(float));
    return kws_engine_init_from_header_and_weights(hdr, weights);
}

kws_engine_t *kws_engine_create(const char *model_path)
{
    if (!model_path || !model_path[0])
        return NULL;
    FILE *fp = fopen(model_path, "rb");
    if (!fp)
        return NULL;

    uint32_t hdr[6];
    if (fread(hdr, sizeof(uint32_t), 6, fp) != 6) {
        fclose(fp);
        return NULL;
    }
    if (hdr[0] != KWS_MAGIC || hdr[1] != KWS_MODEL_VER ||
        hdr[2] != KWS_N_MELS || hdr[3] != KWS_WIN_FRAMES ||
        hdr[4] != KWS_EXPECT_FLOATS) {
        fclose(fp);
        return NULL;
    }

    float *weights = (float *)malloc(KWS_EXPECT_FLOATS * sizeof(float));
    if (!weights) {
        fclose(fp);
        return NULL;
    }
    if (fread(weights, sizeof(float), KWS_EXPECT_FLOATS, fp) != KWS_EXPECT_FLOATS) {
        free(weights);
        fclose(fp);
        return NULL;
    }
    fclose(fp);
    return kws_engine_init_from_header_and_weights(hdr, weights);
}

void kws_engine_destroy(kws_engine_t *eng)
{
    if (!eng) return;
    free(eng->weights);
    free(eng);
}

void kws_engine_reset(kws_engine_t *eng)
{
    if (!eng) return;
    memset(eng->pcm_buf, 0, sizeof(eng->pcm_buf));
    memset(eng->mel_ring, 0, sizeof(eng->mel_ring));
    eng->pcm_fill = 0;
    eng->prev_sample = 0.0f;
    eng->win_peak_abs = 0;
    eng->ring_pos = 0;
    eng->frames_seen = 0;
    eng->hop_accum = 0;
    eng->consec_hits = 0;
    eng->last_cls = 0;
    eng->cooldown_steps = 0;
}

void kws_engine_set_threshold(kws_engine_t *eng, float threshold)
{
    if (!eng) return;
    if (threshold >= 0.50f && threshold <= 0.99f)
        eng->threshold = threshold;
}

int kws_engine_feed_mono(kws_engine_t *eng, const int16_t *pcm, int n_samples, float *out_prob)
{
    if (!eng || !pcm || n_samples <= 0)
        return 0;

    int triggered = 0;
    float max_p = 0.0f;

    for (int i = 0; i < n_samples; i++) {
        int32_t a = (pcm[i] < 0) ? -(int32_t)pcm[i] : (int32_t)pcm[i];
        if (a > eng->win_peak_abs) eng->win_peak_abs = a;

        float x = (float)pcm[i] * (1.0f / 32768.0f);
        float emph = x - 0.97f * eng->prev_sample;
        eng->prev_sample = x;

        eng->pcm_buf[eng->pcm_fill++] = emph;
        if (eng->pcm_fill == KWS_WIN_LEN) {
            compute_frame_log_mel(eng, eng->pcm_buf, eng->mel_ring[eng->ring_pos]);
            eng->ring_pos = (eng->ring_pos + 1) & (KWS_WIN_FRAMES - 1);
            eng->frames_seen++;
            eng->hop_accum++;

            /* Slide PCM window by KWS_HOP_LEN (160 samples = 10ms) */
            memmove(eng->pcm_buf, eng->pcm_buf + KWS_HOP_LEN,
                    (KWS_WIN_LEN - KWS_HOP_LEN) * sizeof(float));
            eng->pcm_fill = KWS_WIN_LEN - KWS_HOP_LEN;

            if (eng->frames_seen >= KWS_WIN_FRAMES && eng->hop_accum >= KWS_INFER_STRIDE) {
                eng->hop_accum = 0;
                int32_t stride_peak = eng->win_peak_abs;
                eng->win_peak_abs = 0;

                if (eng->cooldown_steps > 0) {
                    eng->cooldown_steps--;
                    eng->consec_hits = 0;
                    continue;
                }
                /* Dead-silence gate (< -57 dBFS): saves CPU & prevents electrical floor noise triggers */
                if (stride_peak < 96 && eng->consec_hits == 0) {
                    continue;
                }
                int cls = 0;
                float prob = run_ring_inference(eng, &cls);
                if (prob > max_p) max_p = prob;

                if (prob >= eng->threshold) {
                    if (eng->last_cls == cls)
                        eng->consec_hits++;
                    else
                        eng->consec_hits = 1;
                    eng->last_cls = cls;
                    /* 统一要求连续 2 步 (160ms) 稳定命中，彻底杜绝单帧环境噪声毛刺误唤醒 */
                    if (eng->consec_hits >= 2) {
                        triggered = cls; /* 1=智伴智伴, 2=你好小智 */
                        eng->consec_hits = 0;
                        eng->last_cls = 0;
                        eng->cooldown_steps = KWS_COOLDOWN_INF;
                    }
                } else {
                    eng->consec_hits = 0;
                    eng->last_cls = 0;
                }
            }
        }
    }

    if (out_prob)
        *out_prob = max_p;
    return triggered;
}

int kws_engine_feed_3ch(kws_engine_t *eng, const int16_t *pcm_3ch, int n_frames, float *out_prob)
{
    if (!eng || !pcm_3ch || n_frames <= 0)
        return 0;

    int triggered = 0;
    float max_p = 0.0f;
    int16_t mono[512];
    int offset = 0;

    while (offset < n_frames) {
        int chunk = n_frames - offset;
        if (chunk > 512) chunk = 512;
        for (int i = 0; i < chunk; i++) {
            /* Dual-mic coherent average (ch0 + ch1) for +3 dB far-field SNR */
            int32_t s = ((int32_t)pcm_3ch[(offset + i) * 3] +
                         (int32_t)pcm_3ch[(offset + i) * 3 + 1]) >> 1;
            mono[i] = (int16_t)s;
        }
        float p = 0.0f;
        int hit = kws_engine_feed_mono(eng, mono, chunk, &p);
        if (hit)
            triggered = hit;
        if (p > max_p) max_p = p;
        offset += chunk;
    }

    if (out_prob)
        *out_prob = max_p;
    return triggered;
}

float kws_engine_score_window(kws_engine_t *eng, const int16_t *pcm_win, int n_samples)
{
    if (!eng || !pcm_win || n_samples <= 0)
        return 0.0f;

    const int win_samples = (KWS_WIN_FRAMES - 1) * KWS_HOP_LEN + KWS_WIN_LEN;
    float *emph = (float *)calloc((size_t)win_samples, sizeof(float));
    if (!emph)
        return 0.0f;

    int copy_n = (n_samples < win_samples) ? n_samples : win_samples;
    float prev = 0.0f;
    for (int i = 0; i < copy_n; i++) {
        float x = (float)pcm_win[i] * (1.0f / 32768.0f);
        emph[i] = (i == 0) ? x : (x - 0.97f * prev);
        prev = x;
    }

    for (int t = 0; t < KWS_WIN_FRAMES; t++) {
        compute_frame_log_mel(eng, emph + t * KWS_HOP_LEN, eng->mel_ring[t]);
    }
    free(emph);

    eng->ring_pos = 0;
    return run_ring_inference(eng, NULL);
}
