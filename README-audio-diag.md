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
| **个人新增：构建与回归** | `CMakeLists.txt`（追加 `audio-diag` 目标与 ASan/TSan 选项）、`audio_diag/tests/test_*.c`、`audio_diag/tests/run_regression.py` | 严格 C99 `-Wall -Wextra -Wpedantic -Werror`、ASan+UBSan+TSan 三联单测与 9 阶段自动化回归 |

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

## 4. 真实硬件与模拟验证边界声明

1. **真实 ALSA 硬件实测环境**：本机 `HDA-Intel / ALC257 Analog`（`card 1, device 0`，`/dev/snd/pcmC1D0c`），支持 `S16_LE`/`S32_LE`、固定 `2` 声道、`44100~192000 Hz`。PipeWire 在空闲时自动释放节点，无需修改全局设备权限或停止音频服务。实测单/双线程 1.0 s 采集精确写入 `48000` 帧（`192044 B`），45 ms 慢写入压测实测 `input=38 blks, written=20, app_dropped=18, device_xruns=0`。
2. **文件后端与模拟回归边界**：固定 PCM 文件后端（含 `--pace-realtime` 实时节拍与 `--fail-write-after` 注入）用于保证慢写入、队列策略、线程竞态与异常退出的 100% 确定性复现，**不替代**真实声卡硬件采集验证，两者在报告与回归脚本中严格分列记录。
