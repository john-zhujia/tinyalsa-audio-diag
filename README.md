# Linux 实时音频采集、流媒体转发与端侧 INT8 唤醒服务（v1–v3 · 基于 TinyALSA）

> **本仓库基于上游 [`tinyalsa/tinyalsa`](https://github.com/tinyalsa/tinyalsa)（固定基线 `0310596`，BSD-3-Clause）增量开发**，上游 `src/`、`include/`、`utils/`、`examples/` **零修改**、原生兼容；全部自研纯 C99 与现代 C++17 代码独立收口于 `audio_diag/`、`kws_train/`、`models/`、`cmake/` 与 `deploy/`。
>
> - **完整架构、实测数据与使用文档**：👉 [README-audio-diag.md](README-audio-diag.md)
> - **核心原理、避坑点与 5 分钟面试精讲**：👉 [docs/interview-5min-guide.md](docs/interview-5min-guide.md)

### 核心亮点一览（实测 9 + 4 + 8 = 21 阶段全绿）

| 版本 | 核心能力 | 关键实测指标 |
| --- | --- | --- |
| **v1 纯 C99 采集与并发诊断** | TinyALSA `PCM_NORESTART` 显式捕获 `-EPIPE` XRUN、`capacity+2` 零拷贝块池、三策略、`close/abort` 收口、44B 显式小端 WAV 回填 | 真机 `hw:1,0`（ALC257）45 ms 慢写丢 18 块而 `device_xruns=0`；1500 ms 慢写下 `SIGINT` **21–24 ms** 退出；ASan/TSan 零竞态零泄漏 |
| **v2 端侧 DS-CNN INT8 唤醒** | Colab T4 12 类 DS-CNN（47K 参数）+ **504 样本**静态 INT8 校准 + 纯 C 512 点 FFT Log-Mel + ONNX Runtime C API | **184.7 → 77.9 KB（2.37×）**，测试集 **95.51% → 93.87%**；Log-Mel 误差 `< 6e-5`；单核 **1.28 ms**，65× 压测降丢块 62%（`cap=8` 0 丢块） |
| **v3 C++17 UDP 流媒体 + IPC + Profiling + ARM64** | Strategy 消费管道、28B 大端头+CRC16（载荷几何守恒防堆越界读 + RFC 1982 32 位回绕）、有界 PLC、`IpcEventBus`（`flock`+限流防饿死）、微秒级 Profiling、ARM64 交叉编译与 `$ORIGIN` RPATH | UDP 环回 **30/30 包 WAV SHA-256 一致**；故障代理丢包/乱序/坏 CRC 下 PLC 保持 **9,600/9,600 帧零漂移**；真机 `hw:1,0` 稳态抖动 **P95 26.8 μs**、纯推流 **`io_e2e P95 118.4 μs`**、含 KWS 全链路 **1.55 ms**（四层 0 错，`VmRSS 32.1 MiB`）；TSan E2E 0 竞态 + 151 畸形包 Fuzz；**QEMU `aarch64` 真实跑通全部 4 组单测、`audio-diag` 及双端 UDP 推流（20/20 包 SHA-256 一致）** |

```bash
# 一键全量回归（v3 8 阶段含 TSan/Fuzz/ARM64 QEMU + v1 9 阶段 + v2 4 阶段）
python3 audio_diag/tests/run_v3_stream_regression.py
python3 audio_diag/tests/run_regression.py
python3 audio_diag/tests/run_kws_benchmark.py
```

---

TinyALSA
========

[![Build Status](https://travis-ci.org/tinyalsa/tinyalsa.svg?branch=master)](https://travis-ci.org/tinyalsa/tinyalsa)

TinyALSA is a small library to interface with ALSA in the Linux kernel.

The aims are:

 - Provide a basic pcm and mixer API.
 - If it's not absolutely needed, don't add it to the API.
 - Avoid supporting complex and unnecessary operations, that could be
   dealt with at a higher level.
 - Provide comprehensive documentation.

### Building

TinyALSA supports these build systems:

 - [CMake](https://en.wikipedia.org/wiki/CMake)
 - [Make](https://en.wikipedia.org/wiki/Make_(software))
 - [Meson](https://en.wikipedia.org/wiki/Meson_(software))
 - [Soong](https://android.googlesource.com/platform/build/soong/+/refs/heads/master/README.md) for Android

To build and install with Make, run the commands:

```
make
sudo make install
sudo ldconfig
```

### Installing

TinyALSA is now available as a set of the following [Debian](https://en.wikipedia.org/wiki/Debian)
packages from [launchpad](https://launchpad.net/~taylorcholberton/+archive/ubuntu/tinyalsa):

| Package Name:   | Description:                                        |
|-----------------|-----------------------------------------------------|
| tinyalsa        | Contains tinyplay, tinycap, tinymix and tinypcminfo |
| libtinyalsa     | Contains the shared library                         |
| libtinyalsa-dev | Contains the static library and header files        |

To install these packages, run the commands:

```
sudo apt-add-repository ppa:taylorcholberton/tinyalsa
sudo apt-get update
sudo apt-get install tinyalsa
sudo apt-get install libtinyalsa-dev
```

### Documentation

Once installed, the man pages are available via:

```
man tinyplay
man tinycap
man tinymix
man tinypcminfo
man libtinyalsa-pcm
man libtinyalsa-mixer
```

### Test

To test libtinyalsa, please follow the instructions,

#### Setup Bazel build environment

Visit [here](https://docs.bazel.build/versions/3.7.0/install.html) to get more info to setup Bazel environment.

#### Insert loopback devices

The test program does pcm_* operations on loopback devices. You have to insert loopback devices after your system boots up.

```
sudo modprobe snd-aloop
sudo chmod 777 /dev/snd/*
```

#### Run test program

```
bazel test //:tinyalsa_tests --test_output=all
```

The default playback device is hw:2,0 and the default capture device is hw:2,1. If your loopback devices are not hw:2,0 and hw:2,1, you can specify the loopback device.

```
bazel test //:tinyalsa_tests --test_output=all \
    --copt=-DTEST_LOOPBACK_CARD=[loopback card] \
    --copt=-DTEST_LOOPBACK_PLAYBACK_DEVICE=[loopback playback device] \
    --copt=-DTEST_LOOPBACK_CAPTURE_DEVICE=[loopback capture device]
```

#### Generate coverage report

```
bazel coverage //:tinyalsa_tests --combined_report=lcov --test_output=all
genhtml bazel-out/_coverage/_coverage_report.dat -o tinyalsa_tests_coverage
```
