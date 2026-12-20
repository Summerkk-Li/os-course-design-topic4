#ifndef TOPIC4_VIBRATION_H
#define TOPIC4_VIBRATION_H

#include <stdint.h>
#include "topic4_config.h"

typedef struct {
    uint32_t frame_id;
    uint32_t sample_rate_hz;
    uint32_t calc_time_us;
    uint32_t fault_injected;
    float mean;
    float rms;
    float peak_to_peak;
    float dom_freq;
    float dom_amp;
    float hf_energy;
    int alarm;
} topic4_feature_t;

void topic4_vib_init(void);

/* 在采样中断或采样流程中生成 1 个符合旋转机械特征的模拟振动点（int16_t） */
int16_t topic4_vib_generate_sample(uint32_t sample_idx, uint32_t sample_rate_hz, int fault_mode);

/* 对一帧 256 点原始波形执行去均值、时域特征与 256 点 Radix-2 FFT 频谱特征提取 */
void topic4_vib_extract_features(const int16_t *samples,
                                 uint32_t frame_id,
                                 uint32_t sample_rate_hz,
                                 int fault_mode,
                                 topic4_feature_t *out);

/* 故障 1 构造用：直接 O(N^2) 朴素 DFT 频谱计算（错误放入采样中断中执行） */
float topic4_vib_heavy_dft_in_isr(const int16_t *samples, uint32_t len);

/* 将非负浮点格式化为 "整数.两位小数"（避免嵌入式 printf %f 依赖与栈开销） */
void topic4_fmt_fixed2(float val, char *buf, uint32_t buf_len);

#endif /* TOPIC4_VIBRATION_H */
