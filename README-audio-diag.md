# Linux 音频采集与异常诊断工具（`audio-diag`，基于 TinyALSA）

本项目基于上游 [`tinyalsa/tinyalsa`](https://github.com/tinyalsa/tinyalsa)（固定基线 commit `0310596`，BSD-3-Clause 许可证），**保持上游 `libtinyalsa` 及 `tinycap` / `tinyplay` / `tinypcminfo` / `tinywavinfo` 100% 原生兼容**，在独立目录 `audio_diag/` 下实现了双线程实时音频采集、固定 PCM 文件回放、有界零拷贝块队列、慢写入与磁盘故障注入、三层错误分类 CSV 诊断报告与有界优雅退出。

- **核心原理、避坑点与 5 分钟面试讲解定稿**：[docs/interview-5min-guide.md](docs/interview-5min-guide.md)

---

## 1. 上游代码与个人新增划分

| 类别 | 文件 | 说明 |
| --- | --- | --- |
| **上游基线** | `src/`、`include/`、`utils/`、`examples/`、`NOTICE` | 零修改，保持原生库与工具 100% 兼容 |
| **个人新增：核心模块** | `audio_diag/audio_format.h`、`audio_diag/wav_writer.h/.c` | 音频参数合法性校验、44 字节 RIFF/WAVE 显式小端打包与关闭回填 |
| **个人新增：双后端输入** | `audio_diag/audio_source.h/.c` | 统一封装 TinyALSA 真机采集（`PCM_NORESTART` 捕获真实 `-EPIPE` XRUN + `pcm_wait` 有界等待）与固定 PCM 文件后端（支持 `CLOCK_MONOTONIC` 实时节拍） |
| **个人新增：有界线程队列** | `audio_diag/audio_queue.h/.c` | `pthread_mutex` + 2×`CLOCK_MONOTONIC` 条件变量、`capacity + 2` 零拷贝预分配块池、`drop-newest`/`drop-oldest`/`block` 三策略、`close` 排空与 `abort` 急停唤醒 |
| **个人新增：诊断与主程序** | `audio_diag/audio_diag.h/.c`、`audio_diag/audio_diag_main.c` | 单线程基线与双线程生产/消费协作、慢写入/`ENOSPC` 故障注入、三层错误分类、帧数守恒校验、可追加 CSV 报告、`SIGINT` 有界退出 |
| **个人新增：v2 端侧 KWS 推理** | `kws_train/train_dscnn_kws.py`、`audio_diag/kws_mel.h/.c`、`audio_diag/audio_kws.h/.c`、`models/` | Colab T4 训练 12 类 DS-CNN（47,054 参数）+ 静态 INT8(QDQ) 量化、纯 C 512 点基-2 FFT + 40 维 HTK Log-Mel 前端、48k→16k 纯 C 3:1 抽取、ONNX Runtime C API 消费线程集成与 C↔Python 精度/延迟/丢块基准 |
| **个人新增：构建与回归** | `CMakeLists.txt`（追加 `audio-diag` 目标与 ASan/TSan/ORT 选项）、`audio_diag/tests/test_*.c`、`audio_diag/tests/run_regression.py`、`audio_diag/tests/run_kws_benchmark.py` | 严格 C99 `-Wall -Wextra -Wpedantic -Werror`、ASan+UBSan+TSan 三联单测、9 阶段音频回归与 4 阶段 v2 KWS 精度/延迟回归 |

---

## 2. 构建与一键 9 阶段自动化回归

执行目录：`tinyalsa/`

### 2.1 三种构建模式（全部 `-std=c99 -Wall -Wextra -Wpedantic -Werror`）

```bash
# 1. 标准构建（含上游 tinyalsa/tinycap/tinypcminfo + 自研 audio-diag）
cmake -S . -B build && cmake --build build

# 2. ASan + UBSan 构建
cmake -S . -B build-asan -DENABLE_SANITIZERS=ON && cmake --build build-asan

# 3. ThreadSanitizer (TSan) 构建
cmake -S . -B build-tsan -DENABLE_TSAN=ON && cmake --build build-tsan
```

> Ubuntu 24.04（Linux 6.8+ 内核高熵 ASLR）运行 GCC 13 TSan 二进制时，请加 `setarch $(uname -m) -R` 仅对当前子进程关闭 ASLR，避免修改系统全局配置。

### 2.2 一键运行全部 9 阶段回归（推荐）

```bash
python3 audio_diag/tests/run_regression.py
```

覆盖范围：
1. 标准 + ASan/UBSan + TSan 三构建
2. 3 组 C 单元测试（`test_wav_writer`、`test_audio_queue`、`test_audio_diag`）在 ASan+UBSan 和 TSan 下双跑通
3. 固定 PCM 文件后端：单线程基线 vs 双线程（ASan/TSan）输出 WAV **SHA-256 逐比特一致**
4. 慢写入注入与队列容量扫描（30 块 × 20 ms 遇 35 ms 慢写入，`drop-newest` `cap=2/8/32`、`drop-oldest` `cap=4`、`block` `cap=4`，追加导出对比 CSV 并验证帧数守恒）
5. 三层错误隔离：非法参数（`rc=1`）、无效输入/设备（`rc=2`）、不可写路径与中途模拟磁盘满 `ENOSPC`（`rc=3`，验证 `block` 模式下阻塞生产者被立刻唤醒且 WAV 头有效）
6. 极端阻塞下 `SIGINT` 有界退出（`--slow-write-ms 1500 --full-policy block`，实测 **21 ms** 退出，0 泄漏）
7. 真实 ALSA 声卡采集（`hw:1,0 ALC257 Analog`，48 kHz / 2 ch / 16-bit，单双线程各录 1.0 s 精确 48,000 帧）
8. 真实 ALSA `hw:1,0` + 45 ms 慢写入压测（验证 `app_dropped_blocks > 0` 且 `device_xruns == 0`，应用丢块不混称为 ALSA XRUN）
9. 上游 `tinypcminfo` / `tinycap` / `tinywavinfo` 兼容性核验

---

## 3. 常用命令示例

### 3.1 真实声卡采集（本机 `card 1, device 0: ALC257 Analog`）

```bash
# 查看硬件支持参数
./build/tinypcminfo -D 1 -d 0

# 双线程真机录制 2 秒 WAV 并输出 CSV 诊断报告
./build/audio-diag --backend alsa --card 1 --device 0 \
  --rate 48000 --channels 2 --bits 16 \
  --period-frames 1024 --period-count 4 \
  --duration-ms 2000 --queue-cap 8 --full-policy drop-newest \
  --out-wav /tmp/real_capture.wav --csv /tmp/real_capture.csv

# 用上游 tinywavinfo 核验 WAV 头与声道电平
./build/tinywavinfo /tmp/real_capture.wav
```

### 3.2 固定 PCM 文件后端 + 慢写入注入与多容量对比 CSV

```bash
# 模拟 16 kHz 单声道 S16_LE 实时流（每块 320 帧 = 20 ms）遭遇 35 ms 慢写入
./build/audio-diag --backend file --in-file input_16k_mono.pcm \
  --rate 16000 --channels 1 --bits 16 --period-frames 320 --pace-realtime \
  --queue-cap 2 --full-policy drop-newest --slow-write-ms 35 \
  --out-wav /tmp/cap2.wav --csv /tmp/sweep.csv --csv-append
```

### 3.3 中途写盘失败（`ENOSPC`）与有界退出复现

```bash
./build/audio-diag --backend file --in-file input_16k_mono.pcm \
  --rate 16000 --channels 1 --bits 16 --period-frames 320 --no-pace \
  --queue-cap 2 --full-policy block --slow-write-ms 20 --fail-write-after 5 \
  --out-wav /tmp/diskfull.wav --csv /tmp/diskfull.csv
```

---

## 4. v2 端侧关键词唤醒（DS-CNN + 静态 INT8 + ONNX Runtime C API）

### 4.1 环境准备（下载预编译 ONNX Runtime C SDK，免 `sudo`）

```bash
mkdir -p third_party && cd third_party
curl -fL https://github.com/microsoft/onnxruntime/releases/download/v1.32.0/onnxruntime-linux-x64-1.32.0.tgz -o ort.tgz
tar -xzf ort.tgz && rm -f ort.tgz && mv onnxruntime-linux-x64-1.32.0 onnxruntime
```

CMake 会自动检测 `third_party/onnxruntime/` 并开启 `AUDIO_DIAG_ENABLE_KWS=1`（通过 `BUILD_RPATH` 自动链接 `libonnxruntime.so`，无需配置 `LD_LIBRARY_PATH`）。

### 4.2 一键运行 v2 KWS 精度对齐 + 延迟/丢块基准 + 真机实测

```bash
python3 audio_diag/tests/run_kws_benchmark.py
```

### 4.3 实测模型压缩、精度与实时延迟/丢块对比

**1）Colab T4 训练与静态 INT8 (QDQ) 量化对比（Google Speech Commands v0.02 官方测试集 `N=4,962`，12 类，`47,054` 参数）**：

| 模型 | 测试集准确率 | 体积 | 压缩比 | 纯 C Log-Mel 最大误差 |
| --- | ---: | ---: | ---: | ---: |
| **FP32 ONNX** (`models/kws_dscnn_fp32.onnx`) | **95.51%** | 184.67 KB | 1.00× | `≤ 5.9e-5`（4 组真实语音） |
| **Static INT8 QDQ** (`models/kws_dscnn_int8.onnx`) | **93.87%**（-1.64 pp） | **77.87 KB** | **2.37×** | 4/4 预测类别与 Python 完全一致 |

**2）`audio-diag` 消费线程实测延迟与丢块拐点（单核线程 `-O2`，导出自 `models/kws_benchmark.csv`）**：

| 场景（2.0 s 16 kHz 实时节拍，20 ms/块） | 队列容量 | 队列峰值 | 应用丢块 | 推理次数 | 单次耗时（avg / p95 / max） |
| --- | ---: | ---: | ---: | ---: | ---: |
| 关闭推理（`off_1x`） | 4 | 1 | 0 | 0 | 0.000 ms |
| **FP32**（`stride=100ms, 1×`） | 4 | 1 | 0 | 11 | **1.455 / 1.694 / 1.882 ms** |
| **INT8**（`stride=100ms, 1×`） | 4 | 1 | 0 | 11 | **1.283 / 1.593 / 1.670 ms** |
| 受限算力压测 **FP32**（`stride=20ms, repeat=65`） | 2 | 2 | **13** | 38 | 28.297 / 28.633 / 28.777 ms |
| 受限算力压测 **INT8**（`stride=20ms, repeat=65`） | 2 | 2 | **5** | 46 | 22.934 / 23.405 / 23.795 ms |
| 受限算力压测 **FP32**（`stride=20ms, repeat=65`） | 8 | 8 | **7** | 44 | 28.332 / 28.669 / 29.348 ms |
| 受限算力压测 **INT8**（`stride=20ms, repeat=65`） | 8 | 7 | **0** | 51 | **22.830 / 23.137 / 23.298 ms** |

**3）真实麦克风 `hw:1,0`（48 kHz 立体声 → 纯 C 3:1 抽取至 16 kHz 单声道 → INT8 DS-CNN）**：

```bash
./build/audio-diag --backend alsa --card 1 --device 0 \
  --rate 48000 --channels 2 --bits 16 --duration-ms 1500 \
  --queue-cap 8 --kws-model models/kws_dscnn_int8.onnx --kws-stride-ms 200 --kws-verbose \
  --out-wav /tmp/live_kws.wav --csv /tmp/live_kws.csv
```

实测 1.5 s 真机录满 `72,000` 帧，`device_xruns=0`、`app_dropped=0`，INT8 平均单次耗时 **`1.31–1.52 ms`**。

---

## 5. 真实硬件与模拟验证边界声明

1. **真实 ALSA 硬件实测环境**：本机 `HDA-Intel / ALC257 Analog`（`card 1, device 0`，`/dev/snd/pcmC1D0c`），支持 `S16_LE`/`S32_LE`、固定 `2` 声道、`44100~192000 Hz`。PipeWire 在空闲时自动释放节点，无需修改全局设备权限或停止音频服务。实测单/双线程 1.0 s 采集精确写入 `48000` 帧（`192044 B`），45 ms 慢写入压测实测 `input=38 blks, written=20, app_dropped=18, device_xruns=0`。
2. **文件后端与模拟回归边界**：固定 PCM 文件后端（含 `--pace-realtime` 实时节拍与 `--fail-write-after` 注入）用于保证慢写入、队列策略、线程竞态与异常退出的 100% 确定性复现，**不替代**真实声卡硬件采集验证，两者在报告与回归脚本中严格分列记录。


---

## 6. v3 架构升级：C++17 UDP 私有协议实时推流、Unix Socket IPC 唤醒总线、微秒级 Profiling 与 ARM64 交叉编译

在 100% 保持上游 TinyALSA + v1 `audio-diag` + v2 DS-CNN INT8 KWS 零破坏的前提下，新增 `audio_diag/cpp/` 现代 C++17 服务层（`-std=c++17 -Wall -Wextra -Wpedantic -Werror`），直接对标深圳音视频/智能硬件/机器人岗位核心需求：

| 新增模块 | 文件 | 核心能力 |
| --- | --- | --- |
| **私有实时音频流协议** | `audio_diag/cpp/audio_stream_proto.hpp` | 28 字节显式大端定长头（Magic `0xA15A`、Ver、Flags/EOS、uint32 `seq`、uint64 `CLOCK_MONOTONIC` 微秒时间戳、音频格式）+ 尾部 CRC-16/CCITT-FALSE；解码端强制校验载荷几何守恒（`frames × channels × (bits/8) == payload_bytes`）根治畸形包堆越界读 |
| **Strategy 策略消费管道 & IPC 总线** | `audio_diag/cpp/pipeline_sinks.hpp/.cpp` | `IAudioSink` 多态接口（禁拷贝 Rule of Five，`WavFileSink` 严格校验 close/header 回填错误 + 非阻塞 `UdpAudioStreamSink` 隔离第四层错误 `net_dropped_packets`）；`IpcEventBus`（`flock` 防多实例劫持、`0600` 权限、RAII fd、单 tick 限流防实时音频线程被 `STATUS` 洪泛饿死）广播 KWS 唤醒 JSON 与响应 `STATUS` |
| **微秒级延迟抖动 & 内存剖析** | `audio_diag/cpp/latency_profiler.hpp` | 有界环形 `LatencySeries`（锁外预留容量零 RT 锁内堆分配）统计采集抖动 `capture_jitter`、入队等待 `queue_wait`、I/O 消费 `sink_exec`、纯推流端到端 `io_e2e` 与含 KWS 全链路 `e2e` 的 **avg/P50/P95/P99/Max** + `/proc/self/status` `VmRSS` |
| **推流服务 & 质量诊断接收端** | `audio_diag/cpp/audio_stream_svc_main.cpp`、`audio_diag/cpp/audio_stream_recv_main.cpp` | `audio-stream-svc`（`audio_queue_pop_timed` 空队列不饿死 IPC、`SA_RESTART` + lock-free 信号 + RAII 线程守卫）+ `audio-stream-recv`（RFC 1982 32 位模差分支持序号回绕、有界 PLC、无符号延迟差、WAV 写错显式报错） |
| **ARM64 交叉编译 & 工程化** | `cmake/toolchain-aarch64.cmake`、`deploy/audio-stream-svc.service`、`.github/workflows/ci.yml` | 自动隔离宿主机 x86 ORT 库 + `$ORIGIN` `INSTALL_RPATH` 实现干净 ARM64 交叉编译 + `systemd` 托管 + GitHub Actions CI |

### v3 一键 8 阶段回归与实测结果

```bash
python3 audio_diag/tests/run_v3_stream_regression.py
```

实测数据（Standard + ASan/UBSan + `setarch -R` TSan 三构建全绿，0 竞态 0 泄漏；注：TSan 构建自动排除第三方预编译 ORT 库，覆盖全部自研 C/C++ 双线程与 IPC 路径）：
- **UDP 私有协议推流端到端保真**：`30/30` 包零丢失，收发两端 WAV **SHA-256 逐比特一致**，采集抖动 `P95 = 10.6 μs`，UDP 网络延迟 `P95 = 154.8 μs`；
- **UDP 故障代理压测 + 有界 PLC 静音补偿**：通过本地 UDP 故障代理注入丢包（`seq=5,6,15`）+ 乱序（`seq=10/11` 倒置）+ 1 比特翻转坏 CRC（`seq=20`）；因无 jitter buffer，收到 `seq=11` 即判定 `seq=10` 缺失并补静音、后续迟到 `seq=10` 记 `packets_out_of_order=1` 不重复写盘，精准检出 `packets_bad=1`、`packets_lost=5`，插入 `1,600` 帧静音补偿使输出 WAV 精确保持 **`9,600/9,600` 帧（0 时长漂移）**，ASan/UBSan 全绿；
- **端侧 INT8 KWS + 异步半包 Unix Socket IPC**：支持半包命令拼装（`"STA"`+`"TUS\n"`）与有界发送队列防慢订阅者阻塞；独立客户端实时拿到 `STATUS` 与 **5 条真实 `yes` 唤醒 JSON 事件**（INT8 均值 `1.24 ms`，`VmRSS = 32.1 MiB`）；
- **真机麦克风 `hw:1,0`（48 kHz 立体声，2.2 s 稳态全链路实测）**：采集 `107,520` 帧、UDP 推送 `105/105` 包（0 丢包），**四层错误全 0**（`device_xruns=0`, `app_dropped=0`, `net_dropped=0`, `file_write_errors=0`），真机采集抖动 **`P95 = 26.8 μs`**、纯推流 I/O 端到端 **`io_e2e P95 = 118.4 μs`**、含 7 次稳态 INT8 KWS 推理全链路 **`full_e2e P95 = 1.55 ms`**（`kws_avg = 1.56 ms`）、`VmRSS = 32.1 MiB`；
- **TSan 全链路并发 + 畸形包/32 位回绕 Fuzz + ARM64 QEMU 双端推流实测**：Stage 8 跑通 `build-tsan/audio-stream-svc` 持续并发 `STATUS` 轰炸（0 数据竞争 / 30 次实时响应）、`151` 个畸形及合法-CRC 越界载荷攻击包 + `0xFFFFFFFE → 0x00000000` 32 位序号回绕压测（ASan/UBSan 0 崩溃），经 `aarch64-rpi3-linux-gnu-g++ 13.4.0` 编译 8 个 `ARM aarch64` ELF 产物，并在 `qemu-aarch64-static` 下**真实跑通全部 4 组单测、`audio-diag` WAV 录制以及 `audio-stream-svc ↔ audio-stream-recv` 20/20 包端到端推流（SHA-256 一致）**。
