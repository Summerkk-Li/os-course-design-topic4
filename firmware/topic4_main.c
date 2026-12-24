/**
 * 操作系统课程设计 —— 课题四：工业设备预测性维护边缘节点
 * 阶段：BASELINE（端-云真实链路与 1 kHz 振动特征提取基线）
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "cmsis_os2.h"
#include "app_init.h"
#include "soc_osal.h"
#include "pinctrl.h"
#include "gpio.h"
#include "tcxo.h"
#include "timer.h"
#include "chip_core_irq.h"
#include "wifi_connect.h"
#include "los_memory.h"
#include "los_task.h"
#include "at.h"

#include "topic4_config.h"
#include "topic4_vibration.h"
#include "topic4_mqtt.h"

/* ====== 运行状态与统计量 ====== */
static timer_handle_t g_sample_timer = NULL;
static osSemaphoreId_t g_frame_ready_sem = NULL;
static volatile topic4_mode_t g_run_mode = T4_MODE_NORMAL;
static volatile uint64_t g_fault_mode_start_ms = 0;
static volatile float g_f1_sink = 0.0f;
static volatile uint32_t g_f2_alloc_cnt = 0;
static volatile uint32_t g_f4_trigger_cnt = 0;
static volatile int g_fault_mode = 0;           /* 0: 正常波形; 1: 轴承故障波形 */
static volatile uint32_t g_sample_rate_hz = TOPIC4_SAMPLE_RATE_HZ;
static volatile uint32_t g_sample_period_us = TOPIC4_SAMPLE_PERIOD_US;
static volatile uint64_t g_last_btn_ms = 0;
static volatile uint32_t g_sample_seq = 0;
static volatile uint32_t g_write_idx = 0;
static volatile uint32_t g_frame_seq = 0;

/* 中断与计算耗时统计 */
static volatile uint32_t g_isr_count = 0;
static volatile uint32_t g_isr_dropped = 0;
static volatile uint32_t g_isr_max_us = 0;
static volatile uint64_t g_isr_sum_us = 0;
static volatile uint64_t g_isr_last_us = 0;
static volatile uint32_t g_calc_min_us = 0xFFFFFFFFU;
static volatile uint32_t g_calc_max_us = 0U;
static volatile uint64_t g_calc_sum_us = 0U;
static volatile uint32_t g_calc_cnt = 0U;

/* ====== 优化 2：乒乓双缓冲 + 静态特征对象池（全程零动态申请） ====== */
static int16_t g_pingpong_buf[TOPIC4_DOUBLE_BUF_CNT][TOPIC4_FRAME_LEN];
static volatile uint32_t g_isr_buf_idx = 0U;
static volatile uint32_t g_ready_buf_idx = 0U;
static volatile uint32_t g_slot_frame_id[TOPIC4_DOUBLE_BUF_CNT] = {0U, 0U};
static volatile uint32_t g_slot_fault_flag[TOPIC4_DOUBLE_BUF_CNT] = {0U, 0U};
static volatile uint32_t g_dyn_alloc_count = 0U; /* 优化态全程保持 0 */

static topic4_feature_t g_feat_pool[TOPIC4_FEAT_POOL_CNT];
static volatile uint32_t g_feat_pool_head = 0U;
static volatile uint32_t g_latest_feat_seq = 0U;

/* 优化 4：静态原始波形分片上传快照缓冲（零动态分配） */
static int16_t g_wave_tx_snap[TOPIC4_FRAME_LEN];
static volatile uint32_t g_wave_tx_frame_id = 0U;
static volatile int g_wave_tx_req = 0;
static volatile int g_wave_tx_busy = 0;

/* 故障 3 演示专用单缓冲对比辅助区（仅在触发 AT+T4F3 时使用） */
static int16_t g_f3_ref_buf[TOPIC4_FRAME_LEN];
static int16_t g_f3_torn_buf[TOPIC4_FRAME_LEN];

/* 任务 ID 与状态记录 */
static volatile UINT32 g_ctrl_task_id = 0xFFFFFFFFU;
static volatile UINT32 g_mqtt_task_id = 0xFFFFFFFFU;
static volatile int g_mqtt_phase = 0; /* 0:init 1:wifi 2:mqtt_conn 3:online */

/* 内存峰值追踪 */
static uint32_t g_mem_min_used = 0xFFFFFFFFU;
static uint32_t g_mem_max_used = 0U;

static void led_init(void)
{
    uapi_pin_set_mode(TOPIC4_LED_PIN, PIN_MODE_0);
    uapi_gpio_set_dir(TOPIC4_LED_PIN, GPIO_DIRECTION_OUTPUT);
    uapi_gpio_set_val(TOPIC4_LED_PIN, TOPIC4_LED_OFF);
}

static void button_isr(pin_t pin, uintptr_t param)
{
    (void)pin;
    (void)param;
    uint64_t now = uapi_tcxo_get_ms();
    if (g_last_btn_ms != 0 && (now - g_last_btn_ms) < TOPIC4_BUTTON_DEBOUNCE_MS) {
        return;
    }
    g_last_btn_ms = now;
    g_fault_mode = !g_fault_mode;
}

static void button_init(void)
{
    uapi_pin_set_mode(TOPIC4_BUTTON_PIN, PIN_MODE_0);
    uapi_pin_set_pull(TOPIC4_BUTTON_PIN, PIN_PULL_TYPE_UP);
    uapi_gpio_set_dir(TOPIC4_BUTTON_PIN, GPIO_DIRECTION_INPUT);
    uapi_gpio_register_isr_func(TOPIC4_BUTTON_PIN, GPIO_INTERRUPT_FALLING_EDGE, button_isr);
}

/* ====== 1 kHz(可配) 硬件定时采样中断：优化 1 仅做最小搬运与信号量触发 ====== */
static void sample_timer_isr(uintptr_t data)
{
    (void)data;
    uint64_t t_enter = uapi_tcxo_get_us();
    uint32_t period_us = g_sample_period_us;

    /* 按真实时间间隔估算丢点数 */
    if (g_isr_last_us != 0 && t_enter > g_isr_last_us) {
        uint64_t delta = t_enter - g_isr_last_us;
        if (delta > (period_us + (period_us / 2U))) {
            uint32_t missed = (uint32_t)((delta - (period_us / 2U)) / period_us);
            if (missed > 0U) {
                g_isr_dropped += (missed - 1U);
            }
        }
    }
    g_isr_last_us = t_enter;

    int sample_fault = g_fault_mode;
    /* 故障 3：帧间波形模式交替，便于凸显单缓冲无同步中途被下一帧覆盖产生的频谱撕裂 */
    if (g_run_mode == T4_MODE_FAULT3_SINGLE_BUF_RACE) {
        sample_fault = (g_frame_seq & 1U) ? 1 : 0;
    }

    int16_t sample = topic4_vib_generate_sample(g_sample_seq++, g_sample_rate_hz, sample_fault);
    uint32_t wr_slot = (g_run_mode == T4_MODE_FAULT3_SINGLE_BUF_RACE) ? 0U : g_isr_buf_idx;
    g_pingpong_buf[wr_slot][g_write_idx++] = sample;

    /* 强制故障 1：直接在采样中断中执行重度 DFT 频谱计算（每 4 点阻塞 ~8.1 ms，持续 48s 超过 1.5*30s 心跳超时） */
    if (g_run_mode == T4_MODE_FAULT1_ISR_FFT) {
        uint64_t now_ms = uapi_tcxo_get_ms();
        if (g_fault_mode_start_ms != 0 && (now_ms - g_fault_mode_start_ms) >= 48000U) {
            g_run_mode = T4_MODE_NORMAL;
        } else if ((g_write_idx & 0x03U) == 0U) {
            g_f1_sink = topic4_vib_heavy_dft_in_isr(g_pingpong_buf[wr_slot], TOPIC4_FRAME_LEN);
            g_f1_sink += topic4_vib_heavy_dft_in_isr(g_pingpong_buf[wr_slot], TOPIC4_FRAME_LEN);
        }
    }

    if (g_write_idx >= TOPIC4_FRAME_LEN) {
        g_frame_seq++;
        g_slot_frame_id[wr_slot] = g_frame_seq;
        g_slot_fault_flag[wr_slot] = (uint32_t)sample_fault;
        if (g_run_mode == T4_MODE_FAULT3_SINGLE_BUF_RACE) {
            memcpy(g_f3_ref_buf, g_pingpong_buf[0], sizeof(g_f3_ref_buf));
            g_ready_buf_idx = 0U;
        } else {
            /* 优化 2：乒乓切换，ISR 切换到另一块缓冲，当前满缓冲交给计算任务读取 */
            g_ready_buf_idx = wr_slot;
            g_isr_buf_idx = wr_slot ^ 1U;
        }
        g_write_idx = 0U;
        if (g_frame_ready_sem != NULL) {
            (void)osSemaphoreRelease(g_frame_ready_sem);
        }
    }

    uint64_t t_exit = uapi_tcxo_get_us();
    uint32_t dur = (uint32_t)(t_exit - t_enter);
    g_isr_count++;
    g_isr_sum_us += dur;
    if (dur > g_isr_max_us) {
        g_isr_max_us = dur;
    }

    /* 重装下一次周期定时中断 */
    (void)uapi_timer_start(g_sample_timer, period_us, sample_timer_isr, 0);
}

static void print_mem_and_stack_stats(void)
{
    LOS_MEM_POOL_STATUS st;
    if (LOS_MemInfoGet(m_aucSysMem0, &st) == LOS_OK) {
        if (st.uwTotalUsedSize < g_mem_min_used) {
            g_mem_min_used = st.uwTotalUsedSize;
        }
        if (st.uwTotalUsedSize > g_mem_max_used) {
            g_mem_max_used = st.uwTotalUsedSize;
        }
        uint32_t span = (g_mem_max_used >= g_mem_min_used) ? (g_mem_max_used - g_mem_min_used) : 0;
        uint32_t fluc_x100 = (g_mem_min_used > 0) ? (uint32_t)(((uint64_t)span * 10000ULL) / g_mem_min_used) : 0;
        printf("[T4][MEM] used=%u free=%u max_free_blk=%u used_blks=%u free_blks=%u peak=%u fluc=%u.%02u%%\r\n",
               (unsigned)st.uwTotalUsedSize, (unsigned)st.uwTotalFreeSize,
               (unsigned)st.uwMaxFreeNodeSize, (unsigned)st.uwUsedNodeNum,
               (unsigned)st.uwFreeNodeNum, (unsigned)g_mem_max_used,
               (unsigned)(fluc_x100 / 100U), (unsigned)(fluc_x100 % 100U));
    }

    UINT32 ids[2] = {g_ctrl_task_id, g_mqtt_task_id};
    for (int i = 0; i < 2; i++) {
        if (ids[i] == 0xFFFFFFFFU) {
            continue;
        }
        TSK_INFO_S info;
        if (LOS_TaskInfoGet(ids[i], &info) == LOS_OK) {
            uint32_t pct_x10 = (info.uwStackSize > 0)
                ? (uint32_t)(((uint64_t)info.uwPeakUsed * 1000ULL) / info.uwStackSize) : 0;
            uint32_t margin = (info.uwStackSize >= info.uwPeakUsed) ? (info.uwStackSize - info.uwPeakUsed) : 0U;
            printf("[T4][STACK] task=%s size=%u curr=%u peak=%u margin=%u ratio=%u.%u%% ovf=%u pass70=%s\r\n",
                   info.acName, (unsigned)info.uwStackSize, (unsigned)info.uwCurrUsed,
                   (unsigned)info.uwPeakUsed, (unsigned)margin,
                   (unsigned)(pct_x10 / 10U), (unsigned)(pct_x10 % 10U),
                   (unsigned)info.bOvf, (pct_x10 <= 700U && !info.bOvf) ? "YES" : "NO");
        }
    }
}

/* ====== 特征提取任务 ====== */
static void ctrl_compute_task(void *param)
{
    (void)param;
    g_ctrl_task_id = LOS_CurTaskIDGet();
    printf("[T4][BOOT] stage=%s fs=%uHz frame=%u ctrl_tid=%u\r\n",
           TOPIC4_STAGE_NAME, (unsigned)TOPIC4_SAMPLE_RATE_HZ,
           (unsigned)TOPIC4_FRAME_LEN, (unsigned)g_ctrl_task_id);

    while (1) {
        /* 故障 1 期间模拟频谱计算与中断共同长期挤占 CPU，导致低优先级通信与 MQTT 心跳任务饥饿超时 */
        if (g_run_mode == T4_MODE_FAULT1_ISR_FFT) {
            osThreadId_t self_tid = osThreadGetId();
            (void)osThreadSetPriority(self_tid, (osPriority_t)(30));
            uint64_t t_end = g_fault_mode_start_ms + 48000U;
            uint32_t loops = 0U;
            while (g_run_mode == T4_MODE_FAULT1_ISR_FFT && uapi_tcxo_get_ms() < t_end) {
                g_f1_sink += topic4_vib_heavy_dft_in_isr(g_pingpong_buf[g_ready_buf_idx], TOPIC4_FRAME_LEN);
                loops++;
                if ((loops % 150U) == 0U) {
                    printf("[T4][F1] CPU_STARVE loops=%u isr_dropped=%u isr_max=%uus\r\n",
                           (unsigned)loops, (unsigned)g_isr_dropped, (unsigned)g_isr_max_us);
                }
            }
            (void)osThreadSetPriority(self_tid, TOPIC4_CTRL_TASK_PRIO);
            g_run_mode = T4_MODE_NORMAL;
            printf("[T4][F1] END: released CPU after 48s starvation, isr_dropped=%u isr_max=%uus\r\n",
                   (unsigned)g_isr_dropped, (unsigned)g_isr_max_us);
            continue;
        }

        if (osSemaphoreAcquire(g_frame_ready_sem, 100U) == osOK) {
            /* 强制故障 2：每帧动态申请 8 KB 大缓冲不释放且未做空指针保护 */
            if (g_run_mode == T4_MODE_FAULT2_MALLOC_FAIL) {
                const uint32_t alloc_sz = 8192U;
                int16_t *dyn_buf = (int16_t *)LOS_MemAlloc(m_aucSysMem0, alloc_sz);
                LOS_MEM_POOL_STATUS st;
                (void)LOS_MemInfoGet(m_aucSysMem0, &st);
                uint32_t elapsed_ms = (uint32_t)(uapi_tcxo_get_ms() - g_fault_mode_start_ms);
                if (dyn_buf == NULL) {
                    printf("[T4][F2] ALLOC_FAIL_NULL! elapsed=%ums alloc_cnt=%u req=%u free=%u max_free_blk=%u\r\n",
                           (unsigned)elapsed_ms, (unsigned)g_f2_alloc_cnt, (unsigned)alloc_sz,
                           (unsigned)st.uwTotalFreeSize, (unsigned)st.uwMaxFreeNodeSize);
                    printf("[T4][F2] unchecked NULL pointer access -> capture task abnormal exit / reboot!\r\n");
                    osDelay(30U);
                    /* 模拟未检查返回值直接写入，触发硬件异常或任务退出 */
                    *(volatile uint32_t *)(uintptr_t)dyn_buf = 0xDEADBEEFU;
                    return;
                }
                g_f2_alloc_cnt++;
                memcpy(dyn_buf, g_pingpong_buf[g_ready_buf_idx], sizeof(g_pingpong_buf[0]));
                if ((g_f2_alloc_cnt % 4U) == 1U || st.uwTotalFreeSize < 32768U) {
                    printf("[T4][F2] alloc#%u ok ptr=%p elapsed=%ums used=%u free=%u max_free_blk=%u\r\n",
                           (unsigned)g_f2_alloc_cnt, (void *)dyn_buf, (unsigned)elapsed_ms,
                           (unsigned)st.uwTotalUsedSize, (unsigned)st.uwTotalFreeSize,
                           (unsigned)st.uwMaxFreeNodeSize);
                }
            }

            /* 强制故障 3：单缓冲无同步，计算任务直接分步读取正在被采样中断覆盖的同一块缓冲 */
            if (g_run_mode == T4_MODE_FAULT3_SINGLE_BUF_RACE) {
                uint64_t now_ms = uapi_tcxo_get_ms();
                if (g_fault_mode_start_ms != 0 && (now_ms - g_fault_mode_start_ms) >= 16000U) {
                    g_run_mode = T4_MODE_NORMAL;
                    printf("[T4][F3] DONE: auto-exit back to NORMAL\r\n");
                } else {
                    uint32_t fid = g_frame_seq;
                    /* 先处理前半帧，期间模拟 130 ms 处理延迟让 1 kHz 采样中断覆写同一块单缓冲前半区 */
                    osDelay(13U);
                    for (uint32_t i = 0; i < TOPIC4_FRAME_LEN; i++) {
                        g_f3_torn_buf[i] = g_pingpong_buf[0][i];
                    }
                    uint32_t overwritten = 0;
                    for (uint32_t i = 0; i < TOPIC4_FRAME_LEN; i++) {
                        if (g_f3_torn_buf[i] != g_f3_ref_buf[i]) {
                            overwritten++;
                        }
                    }
                    topic4_feature_t ref_feat, torn_feat;
                    topic4_vib_extract_features(g_f3_ref_buf, fid, TOPIC4_SAMPLE_RATE_HZ, 0, &ref_feat);
                    topic4_vib_extract_features(g_f3_torn_buf, fid, TOPIC4_SAMPLE_RATE_HZ, 0, &torn_feat);
                    uint32_t pool_idx = g_feat_pool_head % TOPIC4_FEAT_POOL_CNT;
                    g_feat_pool[pool_idx] = torn_feat;
                    g_feat_pool_head++;
                    g_latest_feat_seq = torn_feat.frame_id;

                    char r_rms[16], r_f[16], r_hf[16], t_rms[16], t_f[16], t_hf[16];
                    topic4_fmt_fixed2(ref_feat.rms, r_rms, sizeof(r_rms));
                    topic4_fmt_fixed2(ref_feat.dom_freq, r_f, sizeof(r_f));
                    topic4_fmt_fixed2(ref_feat.hf_energy, r_hf, sizeof(r_hf));
                    topic4_fmt_fixed2(torn_feat.rms, t_rms, sizeof(t_rms));
                    topic4_fmt_fixed2(torn_feat.dom_freq, t_f, sizeof(t_f));
                    topic4_fmt_fixed2(torn_feat.hf_energy, t_hf, sizeof(t_hf));
                    printf("[T4][F3] RACE frame=%u overwritten=%u/256 ref(rms=%s f=%sHz hf=%s) vs torn(rms=%s f=%sHz hf=%s)\r\n",
                           (unsigned)fid, (unsigned)overwritten, r_rms, r_f, r_hf, t_rms, t_f, t_hf);
                    continue;
                }
            }

            uint32_t rd_slot = g_ready_buf_idx;
            uint32_t fid = g_slot_frame_id[rd_slot];
            int f_flag = (int)g_slot_fault_flag[rd_slot];
            /* 若通信任务请求原始波形分片快照，在安全读槽拷贝至静态快照区 */
            if (g_wave_tx_req && !g_wave_tx_busy) {
                memcpy(g_wave_tx_snap, g_pingpong_buf[rd_slot], sizeof(g_wave_tx_snap));
                g_wave_tx_frame_id = fid;
                g_wave_tx_busy = 1;
                g_wave_tx_req = 0;
            }
            uint32_t pool_slot = g_feat_pool_head % TOPIC4_FEAT_POOL_CNT;
            topic4_feature_t *feat = &g_feat_pool[pool_slot];
            topic4_vib_extract_features(g_pingpong_buf[rd_slot], fid, g_sample_rate_hz, f_flag, feat);
            g_feat_pool_head++;
            g_latest_feat_seq = feat->frame_id;
            if (feat->calc_time_us < g_calc_min_us) {
                g_calc_min_us = feat->calc_time_us;
            }
            if (feat->calc_time_us > g_calc_max_us) {
                g_calc_max_us = feat->calc_time_us;
            }
            g_calc_sum_us += feat->calc_time_us;
            g_calc_cnt++;

            uapi_gpio_set_val(TOPIC4_LED_PIN, feat->alarm ? TOPIC4_LED_ON : TOPIC4_LED_OFF);

            if ((feat->frame_id % 4U) == 0U) {
                char s_mean[20], s_rms[20], s_freq[20], s_amp[20], s_hf[20];
                topic4_fmt_fixed2(feat->mean, s_mean, sizeof(s_mean));
                topic4_fmt_fixed2(feat->rms, s_rms, sizeof(s_rms));
                topic4_fmt_fixed2(feat->dom_freq, s_freq, sizeof(s_freq));
                topic4_fmt_fixed2(feat->dom_amp, s_amp, sizeof(s_amp));
                topic4_fmt_fixed2(feat->hf_energy, s_hf, sizeof(s_hf));
                uint32_t isr_avg = (g_isr_count > 0) ? (uint32_t)(g_isr_sum_us / g_isr_count) : 0;

                printf("[T4][FEAT] frame=%u slot=%u fault=%u mean=%s rms=%s freq=%sHz amp=%s hf=%s alarm=%d calc=%uus dyn_alloc=%u\r\n",
                       (unsigned)feat->frame_id, (unsigned)rd_slot, (unsigned)feat->fault_injected,
                       s_mean, s_rms, s_freq, s_amp, s_hf,
                       feat->alarm, (unsigned)feat->calc_time_us, (unsigned)g_dyn_alloc_count);
                printf("[T4][ISR] cnt=%u dropped=%u avg=%uus max=%uus mqtt_phase=%d\r\n",
                       (unsigned)g_isr_count, (unsigned)g_isr_dropped,
                       (unsigned)isr_avg, (unsigned)g_isr_max_us, g_mqtt_phase);
            }
        }
    }
}

/* 强制故障 4：原始波形整包一次性动态编码与上报，不分片、不复用发送缓冲 */
static void run_fault4_big_packet_upload(void)
{
    LOS_MEM_POOL_STATUS st_before, st_peak, st_after;
    (void)LOS_MemInfoGet(m_aucSysMem0, &st_before);

    /* 模拟整包上传：动态申请多帧原始波形缓存(16KB) + 整包JSON缓冲(32KB) + 独立发送拷贝(32KB) */
    const uint32_t raw_sz = 16384U;
    const uint32_t json_sz = 32768U;
    const uint32_t tx_sz = 32768U;

    int16_t *raw_copy = (int16_t *)LOS_MemAlloc(m_aucSysMem0, raw_sz);
    char *json_buf = (char *)LOS_MemAlloc(m_aucSysMem0, json_sz);
    char *tx_buf = (char *)LOS_MemAlloc(m_aucSysMem0, tx_sz);

    (void)LOS_MemInfoGet(m_aucSysMem0, &st_peak);
    uint32_t delta = (st_peak.uwTotalUsedSize > st_before.uwTotalUsedSize)
                     ? (st_peak.uwTotalUsedSize - st_before.uwTotalUsedSize) : 0U;
    uint32_t spike_pct = (st_before.uwTotalUsedSize > 0U)
                         ? (uint32_t)(((uint64_t)delta * 10000ULL) / st_before.uwTotalUsedSize) : 0U;

    printf("[T4][F4] BIG_PKT round=%u before_used=%u peak_used=%u (+%u B, +%u.%02u%%) peak_free=%u max_free_blk=%u\r\n",
           (unsigned)g_f4_trigger_cnt, (unsigned)st_before.uwTotalUsedSize,
           (unsigned)st_peak.uwTotalUsedSize, (unsigned)delta,
           (unsigned)(spike_pct / 100U), (unsigned)(spike_pct % 100U),
           (unsigned)st_peak.uwTotalFreeSize, (unsigned)st_peak.uwMaxFreeNodeSize);

    if (raw_copy != NULL && json_buf != NULL && tx_buf != NULL) {
        for (uint32_t i = 0; i < (raw_sz / sizeof(int16_t)); i++) {
            raw_copy[i] = g_pingpong_buf[g_ready_buf_idx][i & (TOPIC4_FRAME_LEN - 1U)];
        }
        int pos = snprintf(json_buf, json_sz,
            "{\"services\":[{\"service_id\":\"%s\",\"properties\":{\"wave_frame_id\":%u,"
            "\"wave_chunk_idx\":0,\"wave_chunk_total\":1,\"wave_chunk_data\":\"",
            TOPIC4_SERVICE_ID, (unsigned)g_frame_seq);
        /* 拼接超过 16KB 的超大单包原始波形 JSON */
        for (uint32_t i = 0; i < 3072U && pos > 0 && (uint32_t)pos < (json_sz - 32U); i++) {
            pos += snprintf(json_buf + pos, json_sz - (uint32_t)pos, "%04X", (uint16_t)raw_copy[i]);
        }
        pos += snprintf(json_buf + pos, json_sz - (uint32_t)pos, "\"}}]}");
        memcpy(tx_buf, json_buf, (uint32_t)pos + 1U);

        int rc = topic4_mqtt_publish_raw_payload(tx_buf, pos);
        printf("[T4][F4] whole-frame publish len=%d rc=%d (oversized single packet)\r\n", pos, rc);
    } else {
        printf("[T4][F4] OOM during whole-frame alloc! raw=%p json=%p tx=%p\r\n",
               (void *)raw_copy, (void *)json_buf, (void *)tx_buf);
    }

    if (tx_buf != NULL) {
        (void)LOS_MemFree(m_aucSysMem0, tx_buf);
    }
    if (json_buf != NULL) {
        (void)LOS_MemFree(m_aucSysMem0, json_buf);
    }
    if (raw_copy != NULL) {
        (void)LOS_MemFree(m_aucSysMem0, raw_copy);
    }

    (void)LOS_MemInfoGet(m_aucSysMem0, &st_after);
    printf("[T4][F4] after_free used=%u free=%u free_blks=%u\r\n",
           (unsigned)st_after.uwTotalUsedSize, (unsigned)st_after.uwTotalFreeSize,
           (unsigned)st_after.uwFreeNodeNum);
}

/* ====== Wi-Fi & MQTT 上报任务 ====== */
static void mqtt_comm_task(void *param)
{
    (void)param;
    g_mqtt_task_id = LOS_CurTaskIDGet();
    g_mqtt_phase = 1;

    printf("[T4][MQTT] connecting Wi-Fi ssid=%s ...\r\n", TOPIC4_WIFI_SSID);
    wifi_connect(TOPIC4_WIFI_SSID, TOPIC4_WIFI_PWD);
    g_mqtt_phase = 2;
    printf("[T4][MQTT] Wi-Fi connected, connecting Huawei IoTDA...\r\n");

    while (topic4_mqtt_init_and_connect() != 0) {
        printf("[T4][MQTT] retry connect in 3s...\r\n");
        osDelay(300U);
    }
    g_mqtt_phase = 3;

    uint64_t last_pub_ms = 0;
    uint64_t last_wave_ms = 0;
    uint32_t report_round = 0;
    while (1) {
        if (!topic4_mqtt_is_connected()) {
            g_mqtt_phase = 2;
            (void)topic4_mqtt_reconnect();
            if (topic4_mqtt_is_connected()) {
                g_mqtt_phase = 3;
            }
            osDelay(100U);
            continue;
        }

        uint64_t now_ms = uapi_tcxo_get_ms();
        if (g_run_mode == T4_MODE_FAULT4_BIG_PACKET) {
            g_f4_trigger_cnt++;
            run_fault4_big_packet_upload();
            if (g_f4_trigger_cnt >= 3U) {
                g_run_mode = T4_MODE_NORMAL;
                printf("[T4][F4] DONE: 3 whole-frame spikes captured, back to NORMAL\r\n");
            }
            osDelay(150U);
            continue;
        }

        /* 优化 4：定期或按需触发原始波形固定分片（8片×32点，复用静态TX缓冲） */
        if (g_run_mode == T4_MODE_NORMAL && !g_wave_tx_busy && !g_wave_tx_req &&
            g_latest_feat_seq > 0 && (now_ms - last_wave_ms) >= TOPIC4_WAVE_UPLOAD_PERIOD_MS) {
            last_wave_ms = now_ms;
            g_wave_tx_req = 1;
        }
        if (g_wave_tx_busy) {
            uint32_t wfid = g_wave_tx_frame_id;
            uint32_t ok_chunks = 0U;
            for (uint32_t c = 0; c < TOPIC4_WAVE_CHUNK_TOTAL; c++) {
                const int16_t *seg = &g_wave_tx_snap[c * TOPIC4_WAVE_CHUNK_SAMPLES];
                if (topic4_mqtt_publish_wave_chunk(wfid, c, TOPIC4_WAVE_CHUNK_TOTAL,
                                                   seg, TOPIC4_WAVE_CHUNK_SAMPLES) == 0) {
                    ok_chunks++;
                }
                osDelay(TOPIC4_WAVE_CHUNK_GAP_MS / 10U);
            }
            printf("[T4][CHUNK_DONE] frame=%u sent=%u/%u total_ok=%u total_fail=%u\r\n",
                   (unsigned)wfid, (unsigned)ok_chunks, (unsigned)TOPIC4_WAVE_CHUNK_TOTAL,
                   (unsigned)topic4_mqtt_get_chunk_ok_count(),
                   (unsigned)topic4_mqtt_get_chunk_fail_count());
            g_wave_tx_busy = 0;
            print_mem_and_stack_stats();
        }

        if (g_latest_feat_seq > 0 && (now_ms - last_pub_ms) >= TOPIC4_REPORT_INTERVAL_MS) {
            last_pub_ms = now_ms;
            uint32_t idx = (g_feat_pool_head - 1U) % TOPIC4_FEAT_POOL_CNT;
            topic4_feature_t snap = g_feat_pool[idx];
            (void)topic4_mqtt_publish_features(&snap);
            report_round++;
            if ((report_round % 2U) == 0U) {
                print_mem_and_stack_stats();
            }
        }
        osDelay(20U);
    }
}

static at_ret_t at_t4_stat(void)
{
    uint32_t isr_avg = (g_isr_count > 0) ? (uint32_t)(g_isr_sum_us / g_isr_count) : 0;
    printf("[T4][STAT] stage=%s fault_wave=%d mqtt_phase=%d pub_ok=%u pub_fail=%u disc=%u\r\n",
           TOPIC4_STAGE_NAME, g_fault_mode, g_mqtt_phase,
           (unsigned)topic4_mqtt_get_pub_ok_count(),
           (unsigned)topic4_mqtt_get_pub_fail_count(),
           (unsigned)topic4_mqtt_get_disconnect_count());
    printf("[T4][ISR] cnt=%u dropped=%u avg=%uus max=%uus mqtt_phase=%d\r\n",
           (unsigned)g_isr_count, (unsigned)g_isr_dropped,
           (unsigned)isr_avg, (unsigned)g_isr_max_us, g_mqtt_phase);
    print_mem_and_stack_stats();
    return AT_RET_OK;
}

static at_ret_t at_t4_fault_toggle(void)
{
    g_fault_mode = !g_fault_mode;
    printf("[T4][CTRL] fault_wave toggled -> %d\r\n", g_fault_mode);
    return AT_RET_OK;
}

static at_ret_t at_t4_norm(void)
{
    g_run_mode = T4_MODE_NORMAL;
    printf("[T4][CTRL] mode -> NORMAL\r\n");
    return AT_RET_OK;
}

static at_ret_t at_t4_f1(void)
{
    g_isr_dropped = 0;
    g_isr_max_us = 0;
    g_isr_sum_us = 0;
    g_isr_count = 0;
    g_fault_mode_start_ms = uapi_tcxo_get_ms();
    g_run_mode = T4_MODE_FAULT1_ISR_FFT;
    printf("[T4][F1] START: heavy DFT moved into 1kHz sampling ISR (auto-stop in 24s)\r\n");
    return AT_RET_OK;
}

static at_ret_t at_t4_f2(void)
{
    g_f2_alloc_cnt = 0;
    g_fault_mode_start_ms = uapi_tcxo_get_ms();
    g_run_mode = T4_MODE_FAULT2_MALLOC_FAIL;
    printf("[T4][F2] START: per-frame 8KB dynamic LOS_MemAlloc without free/NULL-check\r\n");
    return AT_RET_OK;
}

static at_ret_t at_t4_f3(void)
{
    g_fault_mode_start_ms = uapi_tcxo_get_ms();
    g_run_mode = T4_MODE_FAULT3_SINGLE_BUF_RACE;
    printf("[T4][F3] START: single buffer shared by ISR & compute without sync (auto-stop in 16s)\r\n");
    return AT_RET_OK;
}

static at_ret_t at_t4_f4(void)
{
    g_f4_trigger_cnt = 0;
    g_run_mode = T4_MODE_FAULT4_BIG_PACKET;
    printf("[T4][F4] START: whole-frame dynamic alloc & single-packet upload (3 rounds)\r\n");
    return AT_RET_OK;
}

/* 强制故障 5：用明显低于实际使用量的任务栈(0x600 = 1536B)运行特征计算任务，复现栈溢出 */
__attribute__((noinline))
static void f5_recursive_frame_work(int depth, UINT32 tid)
{
    volatile uint8_t local_pad[448];
    for (uint32_t i = 0; i < sizeof(local_pad); i++) {
        local_pad[i] = (uint8_t)(depth + i);
    }

    TSK_INFO_S info;
    if (LOS_TaskInfoGet(tid, &info) == LOS_OK) {
        uint32_t pct_x10 = (info.uwStackSize > 0U)
            ? (uint32_t)(((uint64_t)info.uwPeakUsed * 1000ULL) / info.uwStackSize) : 0U;
        printf("[T4][F5] depth=%d task=%s size=%u curr=%u peak=%u ratio=%u.%u%% ovf=%u pad0=%u\r\n",
               depth, info.acName, (unsigned)info.uwStackSize, (unsigned)info.uwCurrUsed,
               (unsigned)info.uwPeakUsed, (unsigned)(pct_x10 / 10U), (unsigned)(pct_x10 % 10U),
               (unsigned)info.bOvf, (unsigned)local_pad[0]);
    }
    osDelay(30U);
    if (depth < 6) {
        f5_recursive_frame_work(depth + 1, tid);
    }
}

static void f5_small_stack_task(void *param)
{
    uint32_t alloc_sz = (uint32_t)(uintptr_t)param;
    UINT32 tid = LOS_CurTaskIDGet();
    printf("[T4][F5] small-stack task started tid=%u allocated_stack=%uB\r\n",
           (unsigned)tid, (unsigned)alloc_sz);
    osDelay(20U);
    f5_recursive_frame_work(1, tid);
    printf("[T4][F5] task finished\r\n");
}

static at_ret_t at_t4_f5(void)
{
    uint32_t try_sizes[2] = {0x600U, 0x800U};
    for (int i = 0; i < 2; i++) {
        printf("[T4][F5] START: creating compute task with undersized stack=0x%x (%uB)\r\n",
               (unsigned)try_sizes[i], (unsigned)try_sizes[i]);
        osThreadAttr_t f5_attr = {
            .name = "t4_f5_small",
            .stack_size = try_sizes[i],
            .priority = (osPriority_t)(15),
        };
        if (osThreadNew(f5_small_stack_task, (void *)(uintptr_t)try_sizes[i], &f5_attr) != NULL) {
            return AT_RET_OK;
        }
    }
    printf("[T4][F5] create small-stack task failed\r\n");
    return AT_RET_OK;
}

static at_ret_t at_t4_rate_set(uint32_t fs_hz)
{
    g_sample_rate_hz = fs_hz;
    g_sample_period_us = 1000000U / fs_hz;
    g_isr_count = 0;
    g_isr_dropped = 0;
    g_isr_max_us = 0;
    g_isr_sum_us = 0;
    g_isr_last_us = 0;
    printf("[T4][OPT1] sample_rate updated -> %uHz (period=%uus)\r\n",
           (unsigned)g_sample_rate_hz, (unsigned)g_sample_period_us);
    return AT_RET_OK;
}

static at_ret_t at_t4_rate500(void)  { return at_t4_rate_set(500U); }
static at_ret_t at_t4_rate1000(void) { return at_t4_rate_set(1000U); }
static at_ret_t at_t4_rate2000(void) { return at_t4_rate_set(2000U); }

static at_ret_t at_t4_wave(void)
{
    g_wave_tx_req = 1;
    printf("[T4][OPT4] triggered on-demand chunked raw waveform upload (8x32 samples)\r\n");
    return AT_RET_OK;
}

static const at_cmd_entry_t g_t4_at_table[] = {
    {.name = "T4STAT",   .cmd_id = 0xE100, .attribute = 0, .syntax = NULL, .cmd = at_t4_stat},
    {.name = "T4FAULT",  .cmd_id = 0xE101, .attribute = 0, .syntax = NULL, .cmd = at_t4_fault_toggle},
    {.name = "T4NORM",   .cmd_id = 0xE102, .attribute = 0, .syntax = NULL, .cmd = at_t4_norm},
    {.name = "T4F1",     .cmd_id = 0xE103, .attribute = 0, .syntax = NULL, .cmd = at_t4_f1},
    {.name = "T4F2",     .cmd_id = 0xE104, .attribute = 0, .syntax = NULL, .cmd = at_t4_f2},
    {.name = "T4F3",     .cmd_id = 0xE105, .attribute = 0, .syntax = NULL, .cmd = at_t4_f3},
    {.name = "T4F4",     .cmd_id = 0xE106, .attribute = 0, .syntax = NULL, .cmd = at_t4_f4},
    {.name = "T4F5",     .cmd_id = 0xE107, .attribute = 0, .syntax = NULL, .cmd = at_t4_f5},
    {.name = "T4R500",   .cmd_id = 0xE108, .attribute = 0, .syntax = NULL, .cmd = at_t4_rate500},
    {.name = "T4R1000",  .cmd_id = 0xE109, .attribute = 0, .syntax = NULL, .cmd = at_t4_rate1000},
    {.name = "T4R2000",  .cmd_id = 0xE10A, .attribute = 0, .syntax = NULL, .cmd = at_t4_rate2000},
    {.name = "T4WAVE",   .cmd_id = 0xE10B, .attribute = 0, .syntax = NULL, .cmd = at_t4_wave},
};

static void topic4_entry(void)
{
    uapi_pin_init();
    uapi_gpio_init();
    uapi_tcxo_init();
    led_init();
    button_init();
    topic4_vib_init();
    (void)uapi_at_cmd_table_register(g_t4_at_table,
                                     (uint32_t)(sizeof(g_t4_at_table) / sizeof(g_t4_at_table[0])), 0);

    g_frame_ready_sem = osSemaphoreNew(4U, 0U, NULL);
    if (g_frame_ready_sem == NULL) {
        printf("[T4][ERR] create semaphore failed\r\n");
        return;
    }

    osThreadAttr_t ctrl_attr = {
        .name = "t4_ctrl",
        .stack_size = TOPIC4_CTRL_TASK_STACK,
        .priority = TOPIC4_CTRL_TASK_PRIO,
    };
    osThreadAttr_t mqtt_attr = {
        .name = "t4_mqtt",
        .stack_size = TOPIC4_MQTT_TASK_STACK,
        .priority = TOPIC4_MQTT_TASK_PRIO,
    };

    if (osThreadNew(ctrl_compute_task, NULL, &ctrl_attr) == NULL) {
        printf("[T4][ERR] create ctrl task failed\r\n");
        return;
    }
    if (osThreadNew(mqtt_comm_task, NULL, &mqtt_attr) == NULL) {
        printf("[T4][ERR] create mqtt task failed\r\n");
        return;
    }

    uapi_timer_init();
    uapi_timer_adapter(TOPIC4_TIMER_INDEX, TIMER_1_IRQN, TOPIC4_TIMER_PRIO);
    if (uapi_timer_create(TOPIC4_TIMER_INDEX, &g_sample_timer) == ERRCODE_SUCC) {
        (void)uapi_timer_start(g_sample_timer, TOPIC4_SAMPLE_PERIOD_US, sample_timer_isr, 0);
    } else {
        printf("[T4][ERR] create hardware timer failed\r\n");
    }
}

app_run(topic4_entry);
