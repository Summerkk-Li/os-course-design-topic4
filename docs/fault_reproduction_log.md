# 课题四：工业设备预测性维护边缘节点 — 强制故障复现记录表

> 所有故障均在 **BearPi-Pico H3863（OpenHarmony LiteOS）** 真实开发板上通过修改代码/AT 触发稳定复现，保留带毫秒级时间戳的原始串口日志，他人按步骤执行可 100% 复现同类现象。

---

## 故障 1：把频谱计算放进采样中断（处理机调度 / 中断上下半部）

- **代码修改位置**：
  - [topic4_vibration.c](file:///home/zou/project/os-course-design-topic4/firmware/topic4_vibration.c)：实现 `topic4_vib_heavy_dft_in_isr()`（直接 $O(N^2)$ 朴素 256 点 DFT 频谱计算）。
  - [topic4_main.c](file:///home/zou/project/os-course-design-topic4/firmware/topic4_main.c)：在 1 kHz 硬件定时器中断 `sample_timer_isr()` 中触发 `T4_MODE_FAULT1_ISR_FFT`，每 4 个采样点直接在中断内执行重度 DFT（单次耗时 ~8.07 ms），同时高优先级计算持续挤占 CPU。
  - 对应 Git Commit：`5930fd4` (`test(fault-1)`)、`d8c7a66`、`final refine`。
- **复现步骤**：
  1. 开发板启动并连上 Wi-Fi 与华为云 IoTDA（确认 `mqtt_phase=3`，每 2 秒正常 `pub_feat ok`）。
  2. 串口发送 `AT+T4F1`（触发中断内频谱计算与 CPU 挤占）。
  3. 持续观察 15~20 秒串口日志。
- **实测现象与定量记录**：
  - 触发前正常态：ISR 耗时 `avg=3 μs, max=45 μs`，`dropped=0`，每 2 秒准时向华为云 `PUBLISH rc: 0`。
  - 触发 `AT+T4F1` 后：
    - 采样中断单次耗时骤增至 **`8,073 μs`**（超出 1000 μs 采样周期 8 倍），**15.3 秒内累计丢失 `8,292` 个采样点**；
    - 通信任务 `t4_mqtt` 与 Paho 心跳线程 **15.8 秒内完全得不到调度**（零上报、零心跳）；
    - 第 `15.78 s` 触发系统看门狗 NMI 异常（`APP|exception:8000000c` / `Oops:NMI` / `Reboot core:2 cause 0x2008`），**MQTT 连接被迫断开并整机重启（断连次数 = 1）**。
- **原始日志证据**：[logs/01_fault1_isr_fft.log](file:///home/zou/project/os-course-design-topic4/logs/01_fault1_isr_fft.log)
  ```text
  [SEND] [20:04:31.963] >>> AT+T4F1
  [0068] [20:04:34.832] [T4][F1] CPU_STARVE loops=150 isr_dropped=1542 isr_max=8065us
  [0075] [20:04:47.285] [T4][F1] CPU_STARVE loops=900 isr_dropped=8292 isr_max=8073us
  [0100] [20:04:47.754] APP|exception:8000000c
  [0101] [20:04:47.757] APP|Oops:NMI
  [0155] [20:04:47.890] APP|Reboot core:2 cause 0x2008boot.
  ```

---

## 故障 2：每帧动态申请大缓冲且未检查返回值（内存管理 / 堆耗尽与空指针）

- **代码修改位置**：
  - [topic4_main.c](file:///home/zou/project/os-course-design-topic4/firmware/topic4_main.c)：在 `ctrl_compute_task()` 中，当处于 `T4_MODE_FAULT2_MALLOC_FAIL` 时每收到一帧信号量调用 `LOS_MemAlloc(m_aucSysMem0, 8192U)` 且不释放，且模拟未做空指针保护直接写入 `*(volatile uint32_t *)dyn_buf`。
  - 对应 Git Commit：`1de982c` (`test(fault-2)`)。
- **复现步骤**：
  1. 串口发送 `AT+T4F2` 启动每帧 8 KB 动态内存申请。
  2. 记录每次申请后的 `elapsed_ms`、剩余堆空间 `free` 与最大连续空闲块 `max_free_blk`，直至分配失败。
- **实测现象与定量记录**：
  - 连续成功申请 19 次（每次 8192 B），可用堆从 `155,108 B` 迅速跌至 `4,828 B`（最大连续空闲块仅 `3,624 B < 8,192 B`）；
  - **从启动到申请失败精确耗时：`5,147 ms`**，第 20 次请求 `LOS_MemAlloc` 返回 `NULL`；
  - 未判空直接解引用导致 RISC-V 硬件异常，内核打印完整 `stack txt info` 崩溃转储并整机重启。
- **原始日志证据**：[logs/02_fault2_malloc_fail.log](file:///home/zou/project/os-course-design-topic4/logs/02_fault2_malloc_fail.log)
  ```text
  [SEND] [19:50:07.121] >>> AT+T4F2
  [0021] [19:50:07.385] [T4][F2] alloc#1 ok ptr=0xa5eacc elapsed=252ms used=204048 free=155108 max_free_blk=152612
  [0067] [19:50:11.506] [T4][F2] alloc#17 ok ptr=0xa72cac elapsed=4374ms used=281164 free=77992 max_free_blk=70212
  [0072] [19:50:12.278] [T4][F2] ALLOC_FAIL_NULL! elapsed=5147ms alloc_cnt=19 req=8192 free=4828 max_free_blk=3624
  [0073] [19:50:12.286] [T4][F2] unchecked NULL pointer access -> capture task abnormal exit / reboot!
  [0157] [19:50:13.069] APP|*******stack txt info begin*******
  ```

---

## 故障 3：单缓冲且不加同步导致波形失真（进程同步 / 生产者-消费者竞争）

- **代码修改位置**：
  - [topic4_main.c](file:///home/zou/project/os-course-design-topic4/firmware/topic4_main.c)：在 `T4_MODE_FAULT3_SINGLE_BUF_RACE` 下强制采样中断与计算任务共用同一块 `g_pingpong_buf[0]` 单缓冲，不加任何同步互斥保护；计算任务处理延迟 130 ms 期间，1 kHz 采样中断持续往同一块缓冲区写入下一帧数据。同时保留满帧瞬间的干净真值 `g_f3_ref_buf` 用于定量误差对照。
  - 对应 Git Commit：`00010d8` (`test(fault-3)`)、`d8c7a66`。
- **复现步骤**：
  1. 串口发送 `AT+T4F3` 启动单缓冲竞争模式（持续 16 秒自动退出）。
  2. 对比每帧原始真值特征 `ref(...)` 与实际无同步读取并上报的撕裂特征 `torn(...)`。
- **实测现象与定量记录**：
  - 每帧被新采样数据覆写 **`120 ~ 128 / 256` 点**（约 50% 缓冲撕裂）；
  - **正常波形误报故障**：帧 453 真值为正常 50.78 Hz 波形（`rms=32.85, hf=0.67`），单缓冲被覆写后实算 **`rms=70.73, hf=3375.44`**（高频虚假分量暴涨 **5038 倍**，触发误报警）；
  - **故障波形漏判主频**：帧 454 真值为 250.00 Hz 故障波形（`rms=94.00, hf=34760.13`），被覆写后主频错判为 **`50.78 Hz`**，高频能量锐减近 90%（`3797.54`）。
- **原始日志证据**：[logs/03_fault3_single_buf_race.log](file:///home/zou/project/os-course-design-topic4/logs/03_fault3_single_buf_race.log)
  ```text
  [SEND] [20:00:29.440] >>> AT+T4F3
  [0012] [20:00:29.671] [T4][F3] RACE frame=453 overwritten=128/256 ref(rms=32.85 f=50.78Hz hf=0.67) vs torn(rms=70.73 f=50.78Hz hf=3375.44)
  [0014] [20:00:29.921] [T4][F3] RACE frame=454 overwritten=121/256 ref(rms=94.00 f=250.00Hz hf=34760.13) vs torn(rms=71.86 f=50.78Hz hf=3797.54)
  [0016] [20:00:30.441] [T4][F3] RACE frame=456 overwritten=126/256 ref(rms=94.65 f=250.00Hz hf=35593.55) vs torn(rms=71.06 f=50.78Hz hf=3397.36)
  ```

---

## 故障 4：原始波形一次性整包上报导致内存峰值骤增（内存管理 / 缓冲区与 I/O）

- **代码修改位置**：
  - [topic4_main.c](file:///home/zou/project/os-course-design-topic4/firmware/topic4_main.c)：实现 `run_fault4_big_packet_upload()`，每次上报动态申请原始波形拷贝 `16 KB` + 整包 JSON 缓冲 `32 KB` + 发送副本 `32 KB`（不分片、不复用），组装 12,432 B 单包调用 MQTT 发送，并在发送前/中/后记录 `LOS_MemInfoGet()` 堆峰值与空闲碎片块数。
  - 对应 Git Commit：`453e26f` (`test(fault-4)`)。
- **复现步骤**：
  1. 在设备在线状态下串口发送 `AT+T4F4` 执行 3 轮整包动态上报。
  2. 记录上报前后堆已用内存、瞬时峰值、增幅百分比与空闲碎片块数。
- **实测现象与定量记录**：
  - 3 轮实测结果高度一致：单次上报使堆使用量从 `181,076 B` 骤增至 **`263,044 B`（瞬间暴涨 `+81,968 B`，增幅 `+45.26%`）**；
  - 剩余最大连续空闲块从 `166,276 B` 骤降至 `84,308 B`，堆空闲碎片块 `free_blks` 从 `9` 增至 `15`；Paho 发送内部复制 12,432 B 大包导致释放后堆使用量仍抬升至 `196,756 B`，在多任务并发或 TLS 重连时极易 OOM 重启。
- **原始日志证据**：[logs/04_fault4_big_packet_spike.log](file:///home/zou/project/os-course-design-topic4/logs/04_fault4_big_packet_spike.log)
  ```text
  [SEND] [20:00:49.481] >>> AT+T4F4
  [0018] [20:00:49.531] [T4][F4] BIG_PKT round=1 before_used=181076 peak_used=263044 (+81968 B, +45.26%) peak_free=94864 max_free_blk=84308
  [0020] [20:00:49.605] [T4][F4] whole-frame publish len=12432 rc=0 (oversized single packet)
  [0021] [20:00:49.610] [T4][F4] after_free used=196756 free=161152 free_blks=15
  [0028] [20:00:51.110] [T4][F4] BIG_PKT round=2 before_used=181852 peak_used=263820 (+81968 B, +45.07%) peak_free=94088 max_free_blk=84308
  ```

---

## 故障 5：任务栈大小低于实际使用量导致栈溢出（内存管理 / 栈分配与溢出检测）

- **代码修改位置**：
  - [topic4_main.c](file:///home/zou/project/os-course-design-topic4/firmware/topic4_main.c)：在 `at_t4_f5()` 中以过小栈空间 `0x600`（`1,536 B`，低于计算任务实测峰值 `2,212 B`）创建任务 `t4_f5_small`，在其内部通过 `f5_recursive_frame_work()` 逐层分配局部栈帧（每层 `448 B`）并用 `LOS_TaskInfoGet()` 实时打印 `curr / peak / ratio / ovf`。
  - 对应 Git Commit：`8c1b4e9` (`test(fault-5)`)、`d8c7a66`。
- **复现步骤**：
  1. 串口发送 `AT+T4F5` 创建 `1,536 B` 低栈计算任务。
  2. 观察逐层调用时的实测栈高水位与溢出崩溃日志。
- **实测现象与定量记录**：
  - **溢出发生条件**：任务分配栈 `1,536 B`：
    - `depth=1`：实测 `curr=672 B, peak=1,080 B (70.3%)`；
    - `depth=2`：实测 `curr=1,264 B, peak=1,344 B (87.5%)`；
    - 进入 `depth=3`（局部栈帧 + `printf` 超过 `1,536 B` 边界）瞬间触发 LiteOS 内核栈哨兵检测，输出 **`CURRENT task ID: t4_f5_small:0 stack overflow!`**，随后打印内核栈转储并硬件复位重启（`SSB Uart Init Succ!`）。
- **原始日志证据**：[logs/05_fault5_stack_overflow.log](file:///home/zou/project/os-course-design-topic4/logs/05_fault5_stack_overflow.log)
  ```text
  [SEND] [20:01:53.646] >>> AT+T4F5
  [0006] [20:01:53.656] [T4][F5] START: creating compute task with undersized stack=0x600 (1536B)
  [0009] [20:01:53.860] [T4][F5] depth=1 task=t4_f5_small size=1536 curr=672 peak=1080 ratio=70.3% ovf=0 pad0=1
  [0010] [20:01:54.159] [T4][F5] depth=2 task=t4_f5_small size=1536 curr=1264 peak=1344 ratio=87.5% ovf=0 pad0=2
  [0011] [20:01:54.164] CURRENT task ID: t4_f5_small:0 stack overflow!
  [0109] [20:01:54.911] SSB Uart Init Succ!
  ```
