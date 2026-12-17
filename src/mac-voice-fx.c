/*
 * mac-voice-fx.c - 1984 Macintosh "MacinTalk / Keynote" Voice DSP Processor
 *
 * Transforms DeepSeek TTS WAV (24 kHz 16-bit mono, including streaming 0xFFFFFFFF headers)
 * into either:
 *   - "mac1984": Authentic 1984 Macintosh 128K MacinTalk/Fred robotic formant voice
 *                (18-band channel vocoder + glottal pulse carrier + voiced/unvoiced
 *                 consonant preservation + 1984 Mac speaker EQ + 12 kHz 8-bit DAC)
 *   - "clean":   Clean WAV with fixed RIFF/data chunk sizes for ALSA aplay
 *
 * Usage: mac-voice-fx <mac1984|clean> <in.wav> <out.wav>
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

typedef struct {
    float b0, b1, b2, a1, a2;
    float z1, z2;
} Biquad;

static void bq_reset(Biquad *q) {
    q->z1 = 0.0f;
    q->z2 = 0.0f;
}

static inline float bq_step(Biquad *q, float x) {
    float y = q->b0 * x + q->z1;
    q->z1 = q->b1 * x - q->a1 * y + q->z2;
    q->z2 = q->b2 * x - q->a2 * y;
    return y;
}

static void bq_bandpass(Biquad *q, float fs, float fc, float Q) {
    float w0 = 2.0f * (float)M_PI * fc / fs;
    float cs = cosf(w0);
    float sn = sinf(w0);
    float alpha = sn / (2.0f * Q);
    float a0 = 1.0f + alpha;
    q->b0 = alpha / a0;
    q->b1 = 0.0f;
    q->b2 = -alpha / a0;
    q->a1 = (-2.0f * cs) / a0;
    q->a2 = (1.0f - alpha) / a0;
    bq_reset(q);
}

static void bq_highpass(Biquad *q, float fs, float fc, float Q) {
    float w0 = 2.0f * (float)M_PI * fc / fs;
    float cs = cosf(w0);
    float sn = sinf(w0);
    float alpha = sn / (2.0f * Q);
    float a0 = 1.0f + alpha;
    q->b0 = ((1.0f + cs) * 0.5f) / a0;
    q->b1 = -(1.0f + cs) / a0;
    q->b2 = ((1.0f + cs) * 0.5f) / a0;
    q->a1 = (-2.0f * cs) / a0;
    q->a2 = (1.0f - alpha) / a0;
    bq_reset(q);
}

static void bq_lowpass(Biquad *q, float fs, float fc, float Q) {
    float w0 = 2.0f * (float)M_PI * fc / fs;
    float cs = cosf(w0);
    float sn = sinf(w0);
    float alpha = sn / (2.0f * Q);
    float a0 = 1.0f + alpha;
    q->b0 = ((1.0f - cs) * 0.5f) / a0;
    q->b1 = (1.0f - cs) / a0;
    q->b2 = ((1.0f - cs) * 0.5f) / a0;
    q->a1 = (-2.0f * cs) / a0;
    q->a2 = (1.0f - alpha) / a0;
    bq_reset(q);
}

static void bq_peak(Biquad *q, float fs, float fc, float Q, float gain_db) {
    float A = powf(10.0f, gain_db / 40.0f);
    float w0 = 2.0f * (float)M_PI * fc / fs;
    float cs = cosf(w0);
    float sn = sinf(w0);
    float alpha = sn / (2.0f * Q);
    float a0 = 1.0f + alpha / A;
    q->b0 = (1.0f + alpha * A) / a0;
    q->b1 = (-2.0f * cs) / a0;
    q->b2 = (1.0f - alpha * A) / a0;
    q->a1 = (-2.0f * cs) / a0;
    q->a2 = (1.0f - alpha / A) / a0;
    bq_reset(q);
}

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static int write_wav_s16_mono(const char *path, uint32_t sr, const int16_t *pcm, size_t nsamp) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    uint32_t data_bytes = (uint32_t)(nsamp * 2);
    uint8_t hdr[44];
    memcpy(hdr + 0,  "RIFF", 4);
    wr32(hdr + 4,  36 + data_bytes);
    memcpy(hdr + 8,  "WAVE", 4);
    memcpy(hdr + 12, "fmt ", 4);
    wr32(hdr + 16, 16);
    wr16(hdr + 20, 1);          /* PCM */
    wr16(hdr + 22, 1);          /* Mono */
    wr32(hdr + 24, sr);
    wr32(hdr + 28, sr * 2);
    wr16(hdr + 32, 2);
    wr16(hdr + 34, 16);
    memcpy(hdr + 36, "data", 4);
    wr32(hdr + 40, data_bytes);
    if (fwrite(hdr, 1, 44, f) != 44) { fclose(f); return -1; }
    if (nsamp > 0 && fwrite(pcm, 2, nsamp, f) != nsamp) { fclose(f); return -1; }
    fclose(f);
    return 0;
}

#define NBANDS 18

static void process_mac1984(const int16_t *in_pcm, size_t in_n, uint32_t in_sr,
                            int16_t **out_pcm, size_t *out_n, uint32_t *out_sr) {
    /* Decimate 24kHz -> 12kHz (matches authentic 1984 Mac Sound Manager 11.127kHz bandwidth & 2x faster on Geode) */
    int decim = (in_sr >= 22000) ? 2 : 1;
    size_t n = in_n / (size_t)decim;
    float fs = (float)in_sr / (float)decim;
    if (n < 16) {
        *out_pcm = (int16_t *)calloc(16, sizeof(int16_t));
        *out_n = 16;
        *out_sr = (uint32_t)fs;
        return;
    }

    float *x = (float *)malloc(n * sizeof(float));
    float *y = (float *)calloc(n, sizeof(float));
    if (!x || !y) { free(x); free(y); *out_pcm = NULL; *out_n = 0; return; }

    for (size_t i = 0; i < n; i++) {
        if (decim == 2) {
            x[i] = ((float)in_pcm[i * 2] + (float)in_pcm[i * 2 + 1]) * (0.5f / 32768.0f);
        } else {
            x[i] = (float)in_pcm[i] / 32768.0f;
        }
    }

    /* Setup 18-band logarithmic formant vocoder (180 Hz .. 4900 Hz) */
    Biquad ana[NBANDS], syn[NBANDS];
    float env[NBANDS];
    float f_lo = 180.0f;
    float f_hi = fs * 0.41f;
    if (f_hi > 4900.0f) f_hi = 4900.0f;
    for (int b = 0; b < NBANDS; b++) {
        float frac = (float)b / (float)(NBANDS - 1);
        float fc = f_lo * powf(f_hi / f_lo, frac);
        float Q = 4.6f + 0.8f * frac;
        bq_bandpass(&ana[b], fs, fc, Q);
        bq_bandpass(&syn[b], fs, fc, Q);
        env[b] = 0.0f;
    }

    /* Voiced vs unvoiced & consonant clarity filters */
    Biquad lo_det, hi_det, dry_hp, spk_hp, spk_pk, spk_lp;
    bq_lowpass(&lo_det, fs, 950.0f, 0.707f);
    bq_highpass(&hi_det, fs, 2600.0f, 0.707f);
    bq_highpass(&dry_hp, fs, 1100.0f, 0.707f);

    /* Balanced 1984 Macintosh 2-inch internal speaker EQ (distinct retro timbre, clear Chinese & English) */
    bq_highpass(&spk_hp, fs, 195.0f, 0.74f);
    bq_peak(&spk_pk, fs, 1550.0f, 1.2f, 2.8f);
    bq_lowpass(&spk_lp, fs, 4800.0f, 0.78f);

    float atk = 1.0f - expf(-1.0f / (0.0055f * fs));
    float rel = 1.0f - expf(-1.0f / (0.020f * fs));
    float det_a = 1.0f - expf(-1.0f / (0.012f * fs));

    float lo_env = 0.0f, hi_env = 0.0f, tot_env = 0.0f;
    float phase = 0.0f;
    float phrase_sec = 0.0f;
    int in_phrase = 0;
    uint32_t rng = 0x19840124u;
    float peak_out = 0.001f;

    for (size_t i = 0; i < n; i++) {
        float s = x[i];

        float sl = fabsf(bq_step(&lo_det, s));
        float sh = fabsf(bq_step(&hi_det, s));
        float st = fabsf(s);
        lo_env  += det_a * (sl - lo_env);
        hi_env  += det_a * (sh - hi_env);
        tot_env += det_a * (st - tot_env);

        /* Phrase pitch contour: subtle MacinTalk/Fred robotic intonation (~125Hz -> ~111Hz) */
        if (tot_env > 0.016f) {
            if (!in_phrase) { in_phrase = 1; phrase_sec = 0.0f; }
            phrase_sec += 1.0f / fs;
        } else if (tot_env < 0.007f) {
            in_phrase = 0;
            phrase_sec = 0.0f;
        }

        float droop = phrase_sec * 4.5f;
        if (droop > 14.0f) droop = 14.0f;
        float f0 = 125.0f - floorf(droop * 0.5f) * 2.0f;
        if (f0 < 108.0f) f0 = 108.0f;

        /* Glottal buzz carrier: sawtooth + narrow pulse (classic 1984 MacinTalk sheen) */
        phase += f0 / fs;
        if (phase >= 1.0f) phase -= 1.0f;
        float saw = 2.0f * phase - 1.0f;
        float pulse = (phase < 0.16f) ? 1.4f : -0.26f;
        float voiced_car = 0.55f * saw + 0.45f * pulse;

        rng = rng * 1664525u + 1013904223u;
        float noise = ((float)((int32_t)rng) / 2147483648.0f);

        float denom = lo_env + hi_env + 1e-6f;
        float voiced_w = (lo_env / denom - 0.30f) * 2.2f;
        if (voiced_w < 0.0f) voiced_w = 0.0f;
        if (voiced_w > 1.0f) voiced_w = 1.0f;

        float gate = (tot_env > 0.0045f) ? 1.0f : (tot_env / 0.0045f);
        float carrier = (voiced_w * voiced_car + (1.0f - voiced_w) * noise * 1.15f) * gate;

        float voc = 0.0f;
        for (int b = 0; b < NBANDS; b++) {
            float a = fabsf(bq_step(&ana[b], s));
            float k = (a > env[b]) ? atk : rel;
            env[b] += k * (a - env[b]);
            float cband = bq_step(&syn[b], carrier);
            float bw = (b >= 4 && b <= 13) ? 1.25f : 0.95f;
            voc += cband * env[b] * bw;
        }

        float dry_hi = bq_step(&dry_hp, s);
        /* Medium-rich 1984 MacinTalk blend: ~48% natural speech (preserves Chinese tones)
         * + ~52% robotic vocoder sheen for unmistakable 1984 Macintosh voice flavor */
        float mix = s * 0.48f + voc * 2.75f + dry_hi * 0.16f;

        mix = bq_step(&spk_hp, mix);
        mix = bq_step(&spk_pk, mix);
        mix = bq_step(&spk_lp, mix);

        y[i] = mix;
        float am = fabsf(mix);
        if (am > peak_out) peak_out = am;
    }

    float norm = 0.84f / peak_out;
    if (norm > 6.0f) norm = 6.0f;

    size_t out_len = n * (size_t)decim;
    int16_t *out = (int16_t *)malloc(out_len * sizeof(int16_t));
    if (!out) { free(x); free(y); *out_pcm = NULL; *out_n = 0; return; }

    int16_t prev_smp = 0;
    for (size_t i = 0; i < n; i++) {
        float v = y[i] * norm;
        v = tanhf(v * 1.10f) * 0.93f;
        /* Classic ~9-bit Macintosh DAC quantization (~440 levels) with light TPDF dither */
        rng = rng * 1664525u + 1013904223u;
        float d1 = ((float)(rng >> 16) / 65536.0f) - 0.5f;
        rng = rng * 1664525u + 1013904223u;
        float d2 = ((float)(rng >> 16) / 65536.0f) - 0.5f;
        float q9 = floorf((v * 220.0f) + 0.5f + (d1 + d2) * 0.30f) / 220.0f;
        if (q9 > 0.98f) q9 = 0.98f;
        if (q9 < -0.98f) q9 = -0.98f;
        int16_t smp = (int16_t)(q9 * 32000.0f);
        /* Mild stairstep 24kHz upsample: subtle 1984 11kHz Mac DAC sheen without harsh aliasing */
        if (decim == 2) {
            out[i * 2] = (i == 0) ? smp : (int16_t)(((int32_t)prev_smp + 3 * (int32_t)smp) >> 2);
            out[i * 2 + 1] = smp;
            prev_smp = smp;
        } else {
            out[i] = smp;
        }
    }

    free(x);
    free(y);
    *out_pcm = out;
    *out_n = out_len;
    *out_sr = in_sr;
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "Usage: %s <mac1984|clean> <in.wav> <out.wav>\n", argv[0]);
        return 1;
    }
    const char *mode = argv[1];
    const char *in_path = argv[2];
    const char *out_path = argv[3];

    FILE *f = fopen(in_path, "rb");
    if (!f) { perror("fopen in"); return 1; }
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz < 44) { fclose(f); return 1; }

    uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
    if (!buf) { fclose(f); return 1; }
    if (fread(buf, 1, (size_t)fsz, f) != (size_t)fsz) { free(buf); fclose(f); return 1; }
    fclose(f);

    if (memcmp(buf, "RIFF", 4) != 0 || memcmp(buf + 8, "WAVE", 4) != 0) {
        free(buf);
        return 1;
    }

    /* Parse chunks (supports streaming 0xFFFFFFFF data size from DeepSeek TTS) */
    uint32_t sr = 24000;
    uint16_t ch = 1, bps = 16;
    size_t pos = 12;
    const uint8_t *data_ptr = NULL;
    size_t data_len = 0;

    while (pos + 8 <= (size_t)fsz) {
        uint32_t csz = rd32(buf + pos + 4);
        if (memcmp(buf + pos, "fmt ", 4) == 0 && pos + 8 + 16 <= (size_t)fsz) {
            ch  = rd16(buf + pos + 10);
            sr  = rd32(buf + pos + 12);
            bps = rd16(buf + pos + 22);
        } else if (memcmp(buf + pos, "data", 4) == 0) {
            data_ptr = buf + pos + 8;
            size_t avail = (size_t)fsz - (pos + 8);
            data_len = (csz == 0xFFFFFFFFu || csz > avail) ? avail : (size_t)csz;
            break;
        }
        if (csz == 0xFFFFFFFFu) break;
        pos += 8 + csz + (csz & 1);
    }

    if (!data_ptr || data_len < 2 || bps != 16 || ch < 1) {
        free(buf);
        return 1;
    }

    size_t nsamp = data_len / (2 * ch);
    int16_t *mono = (int16_t *)malloc(nsamp * sizeof(int16_t));
    if (!mono) { free(buf); return 1; }
    for (size_t i = 0; i < nsamp; i++) {
        const uint8_t *p = data_ptr + i * 2 * ch;
        mono[i] = (int16_t)rd16(p);
    }
    free(buf);

    int rc = 0;
    if (strcmp(mode, "mac1984") == 0) {
        int16_t *fx = NULL;
        size_t fx_n = 0;
        uint32_t fx_sr = sr;
        process_mac1984(mono, nsamp, sr, &fx, &fx_n, &fx_sr);
        free(mono);
        if (!fx) return 1;
        rc = write_wav_s16_mono(out_path, fx_sr, fx, fx_n);
        free(fx);
    } else {
        rc = write_wav_s16_mono(out_path, sr, mono, nsamp);
        free(mono);
    }
    return rc == 0 ? 0 : 1;
}
