#ifndef TOPIC4_CONFIG_H
#define TOPIC4_CONFIG_H

/* ====== 实验阶段标识（随每次 Git 提交演进） ====== */
#define TOPIC4_STAGE_NAME           "OPT_4_FINAL_ALL_OPTIMIZED"

/* 静态内存池配置（全程零动态内存申请） */
#define TOPIC4_DOUBLE_BUF_CNT       2U
#define TOPIC4_FEAT_POOL_CNT        4U

/* 运行模式定义（支持 AT 命令现场触发任意故障场景，用于复现与答辩演示） */
typedef enum {
    T4_MODE_NORMAL = 0,
    T4_MODE_FAULT1_ISR_FFT = 1,
    T4_MODE_FAULT2_MALLOC_FAIL = 2,
    T4_MODE_FAULT3_SINGLE_BUF_RACE = 3,
    T4_MODE_FAULT4_BIG_PACKET = 4,
    T4_MODE_FAULT5_STACK_OVF = 5,
} topic4_mode_t;

/* ====== 1. 板载硬件引脚（BearPi-Pico H3863 简化版） ====== */
#define TOPIC4_LED_PIN              2
#define TOPIC4_BUTTON_PIN           0
#define TOPIC4_LED_ON               GPIO_LEVEL_HIGH
#define TOPIC4_LED_OFF              GPIO_LEVEL_LOW
#define TOPIC4_BUTTON_DEBOUNCE_MS   200U

/* ====== 2. 硬件定时采样参数（1 kHz，可配置） ====== */
#define TOPIC4_SAMPLE_RATE_HZ       1000U
#define TOPIC4_SAMPLE_PERIOD_US     (1000000U / TOPIC4_SAMPLE_RATE_HZ)
#define TOPIC4_FRAME_LEN            256U    /* 256 点/帧，1 kHz 下每帧 256 ms */
#define TOPIC4_TIMER_INDEX          1
#define TOPIC4_TIMER_PRIO           1

/* ====== 3. 故障检测与预警阈值 ====== */
#define TOPIC4_HF_ALARM_THRESHOLD   350.0f  /* 高频带（>180 Hz）能量预警阈值 */
#define TOPIC4_RMS_ALARM_THRESHOLD  55.0f   /* 振动 RMS 预警阈值 */

/* ====== 4. Wi-Fi 与华为云 IoTDA 参数 ====== */
#define TOPIC4_WIFI_SSID            "Magic6_Pro"
#define TOPIC4_WIFI_PWD             "z12345678"
#define TOPIC4_SERVICE_ID           "VibrationMonitor"
#define TOPIC4_PUB_TOPIC            "$oc/devices/" CONFIG_DEVICE_ID "/sys/properties/report"
#define TOPIC4_MQTT_KEEPALIVE_S     30
#define TOPIC4_REPORT_INTERVAL_MS   2000U   /* 特征值上报周期 2 s */

/* ====== 4.5 优化 4：原始波形固定分片 + 静态发送缓冲复用 ====== */
#define TOPIC4_WAVE_CHUNK_SAMPLES   32U     /* 每片 32 个采样点 (128 HEX + :XOR2) */
#define TOPIC4_WAVE_CHUNK_TOTAL     (TOPIC4_FRAME_LEN / TOPIC4_WAVE_CHUNK_SAMPLES) /* 8 片/帧 */
#define TOPIC4_WAVE_CHUNK_GAP_MS    350U    /* 分片间隔 350 ms，避免云端限流 */
#define TOPIC4_WAVE_UPLOAD_PERIOD_MS 10000U /* 每 10 s 触发一帧原始波形分片上传 */
#define TOPIC4_SHARED_TX_BUF_SIZE   384U    /* 唯一复用静态发送缓冲大小 */

/* ====== 5. 任务优先级与栈大小（优化 3：按实测栈高水位核算，确保峰值 <= 70%） ======
 * 实测依据 (LOS_TaskInfoGet):
 *   - t4_ctrl : 实测峰值 2228 B -> 分配 0x1000 (4096 B)，占比 ~54.4% <= 70%，余量 1868 B
 *   - t4_mqtt : 实测峰值 3588 B -> 分配 0x1A00 (6656 B)，占比 ~53.9% <= 70%，余量 3068 B
 * 相比基线 (8192 + 12288 = 20480 B) 节省 9728 B (47.5%) RAM。
 */
#define TOPIC4_CTRL_TASK_PRIO       (osPriority_t)(15)  /* 高实时性短突发计算任务(<0.5ms/帧) */
#define TOPIC4_CTRL_TASK_STACK      0x1000U
#define TOPIC4_MQTT_TASK_PRIO       (osPriority_t)(14)  /* I/O 密集型通信任务，避免被长计算饥饿 */
#define TOPIC4_MQTT_TASK_STACK      0x1A00U

#endif /* TOPIC4_CONFIG_H */
