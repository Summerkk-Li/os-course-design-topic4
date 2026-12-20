#include "topic4_vibration.h"
#include <stdio.h>
#include <string.h>
#include "tcxo.h"

#define LUT_SIZE    256U
#define LUT_MASK    (LUT_SIZE - 1U)
#define PI_F        3.14159265358979323846f
#define HALF_PI_F   1.57079632679489661923f

static float g_sin_lut[LUT_SIZE];
static float g_fft_re[TOPIC4_FRAME_LEN];
static float g_fft_im[TOPIC4_FRAME_LEN];
static uint32_t g_prng_state = 0x13579BDFU;

/* 零 libm 依赖高精度正弦计算（用于启动时生成 256 点查表） */
static float poly_sin_q1(float x)
{
    float x2 = x * x;
    return x * (1.0f - x2 * (0.16666667f - x2 * (0.0083333338f - x2 * 0.0001984127f)));
}

static float approx_sin_rad(float rad)
{
    while (rad < 0.0f) {
        rad += 2.0f * PI_F;
    }
    while (rad >= 2.0f * PI_F) {
        rad -= 2.0f * PI_F;
    }
    if (rad <= HALF_PI_F) {
        return poly_sin_q1(rad);
    }
    if (rad <= PI_F) {
        return poly_sin_q1(PI_F - rad);
    }
    if (rad <= 3.0f * HALF_PI_F) {
        return -poly_sin_q1(rad - PI_F);
    }
    return -poly_sin_q1(2.0f * PI_F - rad);
}

static float fast_sqrtf(float x)
{
    if (x <= 0.0f) {
        return 0.0f;
    }
    float guess = (x > 1.0f) ? (x * 0.5f) : 1.0f;
    for (int i = 0; i < 10; i++) {
        guess = 0.5f * (guess + x / guess);
    }
    return guess;
}

static inline float lut_sin(uint32_t phase_idx)
{
    return g_sin_lut[phase_idx & LUT_MASK];
}

static inline float lut_cos(uint32_t phase_idx)
{
    return g_sin_lut[(phase_idx + (LUT_SIZE / 4U)) & LUT_MASK];
}

void topic4_vib_init(void)
{
    for (uint32_t i = 0; i < LUT_SIZE; i++) {
        float angle = (2.0f * PI_F * (float)i) / (float)LUT_SIZE;
        g_sin_lut[i] = approx_sin_rad(angle);
    }
}

int16_t topic4_vib_generate_sample(uint32_t sample_idx, uint32_t sample_rate_hz, int fault_mode)
{
    /* 1. 直流偏置 500（保证上报 mean 落在 IoTDA 0~65535 合法范围，模拟传感器零偏） */
    const float dc_offset = 500.0f;

    /* 2. 缓慢趋势变化（每 8192 点周期性漂移 ±6，模拟设备温升/负载变化） */
    uint32_t trend_phase = (sample_idx >> 5) & LUT_MASK;
    float trend_amp = 40.0f + 6.0f * lut_sin(trend_phase);

    /* 3. 50 Hz 旋转基频 + 100 Hz 二次谐波（phase = idx * f * 256 / fs） */
    uint32_t p50 = (uint32_t)(((uint64_t)sample_idx * 50U * LUT_SIZE) / sample_rate_hz);
    uint32_t p100 = p50 << 1;

    /* 4. 伪随机过程噪声（LCG，幅值约 ±3.5） */
    g_prng_state = g_prng_state * 1664525U + 1013904223U;
    int32_t n_int = (int32_t)((g_prng_state >> 24) & 0xFFU) - 128;
    float noise = (float)n_int * 0.028f;

    float val = dc_offset + trend_amp * lut_sin(p50) + 12.0f * lut_sin(p100) + noise;

    /* 5. 故障触发事件（按键中断切换）：轴承高频冲击 250 Hz + 312.5 Hz + 基频幅值升高 */
    if (fault_mode) {
        uint32_t p250 = (uint32_t)(((uint64_t)sample_idx * 250U * LUT_SIZE) / sample_rate_hz);
        uint32_t p312 = (uint32_t)(((uint64_t)sample_idx * 312U * LUT_SIZE) / sample_rate_hz);
        val += 30.0f * lut_sin(p50) + 95.0f * lut_sin(p250) + 55.0f * lut_sin(p312);
    }

    if (val < 0.0f) {
        val = 0.0f;
    } else if (val > 4095.0f) {
        val = 4095.0f;
    }
    return (int16_t)(val + 0.5f);
}

/* 原地 256 点 Radix-2 DIT FFT（查表旋转因子，零动态内存分配） */
static void fft_radix2_256(float *re, float *im)
{
    const uint32_t n = TOPIC4_FRAME_LEN;
    uint32_t j = 0;

    /* 位反转重排 */
    for (uint32_t i = 0; i < n; i++) {
        if (i < j) {
            float tr = re[i];
            float ti = im[i];
            re[i] = re[j];
            im[i] = im[j];
            re[j] = tr;
            im[j] = ti;
        }
        uint32_t m = n >> 1;
        while (m > 0 && j >= m) {
            j -= m;
            m >>= 1;
        }
        j += m;
    }

    /* 蝶形运算 */
    for (uint32_t len = 2; len <= n; len <<= 1) {
        uint32_t half = len >> 1;
        uint32_t step = LUT_SIZE / len;
        for (uint32_t i = 0; i < n; i += len) {
            uint32_t tw_idx = 0;
            for (uint32_t k = 0; k < half; k++) {
                float wr = lut_cos(tw_idx);
                float wi = -lut_sin(tw_idx);
                uint32_t idx1 = i + k;
                uint32_t idx2 = idx1 + half;
                float tr = wr * re[idx2] - wi * im[idx2];
                float ti = wr * im[idx2] + wi * re[idx2];
                re[idx2] = re[idx1] - tr;
                im[idx2] = im[idx1] - ti;
                re[idx1] += tr;
                im[idx1] += ti;
                tw_idx += step;
            }
        }
    }
}

void topic4_vib_extract_features(const int16_t *samples,
                                 uint32_t frame_id,
                                 uint32_t sample_rate_hz,
                                 int fault_mode,
                                 topic4_feature_t *out)
{
    uint64_t t0 = uapi_tcxo_get_us();
    const uint32_t n = TOPIC4_FRAME_LEN;

    /* 1. 计算均值与峰峰值 */
    int32_t sum = 0;
    int16_t min_v = samples[0];
    int16_t max_v = samples[0];
    for (uint32_t i = 0; i < n; i++) {
        int16_t v = samples[i];
        sum += v;
        if (v < min_v) {
            min_v = v;
        }
        if (v > max_v) {
            max_v = v;
        }
    }
    float mean = (float)sum / (float)n;

    /* 2. 去均值、求 RMS、装填 FFT 输入 */
    float sq_sum = 0.0f;
    for (uint32_t i = 0; i < n; i++) {
        float centered = (float)samples[i] - mean;
        sq_sum += centered * centered;
        g_fft_re[i] = centered;
        g_fft_im[i] = 0.0f;
    }
    float rms = fast_sqrtf(sq_sum / (float)n);

    /* 3. 256 点 Radix-2 FFT 频谱提取 */
    fft_radix2_256(g_fft_re, g_fft_im);

    float dom_amp = 0.0f;
    uint32_t dom_bin = 1;
    float hf_energy = 0.0f;
    float freq_res = (float)sample_rate_hz / (float)n;
    const float inv_half_n = 2.0f / (float)n;

    for (uint32_t k = 1; k < (n / 2U); k++) {
        float mag2 = g_fft_re[k] * g_fft_re[k] + g_fft_im[k] * g_fft_im[k];
        float amp = fast_sqrtf(mag2) * inv_half_n;
        if (amp > dom_amp) {
            dom_amp = amp;
            dom_bin = k;
        }
        float freq_hz = (float)k * freq_res;
        if (freq_hz >= 180.0f && freq_hz <= 450.0f) {
            hf_energy += (amp * amp) * 0.1f;
        }
    }

    uint64_t t1 = uapi_tcxo_get_us();

    out->frame_id = frame_id;
    out->sample_rate_hz = sample_rate_hz;
    out->calc_time_us = (uint32_t)(t1 - t0);
    out->fault_injected = (uint32_t)(fault_mode ? 1U : 0U);
    out->mean = (mean < 0.0f) ? 0.0f : mean;
    out->rms = rms;
    out->peak_to_peak = (float)(max_v - min_v);
    out->dom_freq = (float)dom_bin * freq_res;
    out->dom_amp = dom_amp;
    out->hf_energy = (hf_energy > 65500.0f) ? 65500.0f : hf_energy;
    out->alarm = (out->hf_energy >= TOPIC4_HF_ALARM_THRESHOLD || out->rms >= TOPIC4_RMS_ALARM_THRESHOLD) ? 1 : 0;
}

void topic4_fmt_fixed2(float val, char *buf, uint32_t buf_len)
{
    if (val < 0.0f) {
        val = 0.0f;
    }
    if (val > 65535.0f) {
        val = 65535.0f;
    }
    uint32_t scaled = (uint32_t)(val * 100.0f + 0.5f);
    (void)snprintf(buf, buf_len, "%u.%02u", (unsigned)(scaled / 100U), (unsigned)(scaled % 100U));
}

/* 强制故障 1：把重度 O(N^2) DFT 频谱计算直接放在采样中断上下文执行，挤占 CPU */
float topic4_vib_heavy_dft_in_isr(const int16_t *samples, uint32_t len)
{
    float peak = 0.0f;
    for (uint32_t k = 1; k < (len / 2U); k++) {
        float re = 0.0f;
        float im = 0.0f;
        for (uint32_t n = 0; n < len; n++) {
            uint32_t idx = (k * n * LUT_SIZE) / len;
            float x = (float)samples[n] - 500.0f;
            re += x * lut_cos(idx);
            im -= x * lut_sin(idx);
        }
        float mag = re * re + im * im;
        if (mag > peak) {
            peak = mag;
        }
    }
    return peak;
}
