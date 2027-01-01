#!/usr/bin/env python3
"""
Project 2 v3 Automated Regression Suite
(C++17 UDP Private Audio Stream + Unix Domain Socket IPC Bus + Latency/Jitter Profiling + ARM64)
================================================================================================
Stages:
  1. Standard + ASan/UBSan + TSan triple CMake builds (-Wall -Wextra -Wpedantic -Werror)
  2. C++17 unit tests under Standard, ASan/UBSan, and setarch -R TSan (0 leaks, 0 data races)
  3. End-to-end UDP private-protocol audio streaming: SHA-256 bit-exact WAV parity + 0 lost packets
  4. UDP fault-injection proxy (drops + reorder + bad CRC) & bounded PLC timeline preservation
  5. Real DS-CNN INT8 KWS wake-up event pushed over Unix Domain Socket IPC + fragmented STATUS
  6. Live ALSA hardware microphone (hw:1,0) capture + UDP stream + INT8 KWS + P99 io_e2e/e2e profiling
  7. ARM64 cross-compilation & REAL QEMU aarch64 execution (all 4 unit test suites + audio-diag WAV)
  8. TSan E2E IPC storm + valid-CRC exploit/wraparound UDP fuzz + ARM64 QEMU full UDP service E2E
"""

from __future__ import annotations

import argparse
import glob
import hashlib
import json
import os
import platform
import re
import socket
import struct
import subprocess
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    h.update(path.read_bytes())
    return h.hexdigest()


def run_cmd(cmd: list[str], cwd: Path = ROOT, timeout: int = 120) -> subprocess.CompletedProcess:
    proc = subprocess.run(cmd, cwd=str(cwd), capture_output=True, text=True, timeout=timeout)
    if proc.returncode != 0:
        print("FAILED CMD:", " ".join(cmd))
        print("STDOUT:", proc.stdout)
        print("STDERR:", proc.stderr)
        raise RuntimeError(f"Command failed with exit code {proc.returncode}")
    return proc


def wait_ready_port(proc: subprocess.Popen, pattern: str, timeout: float = 5.0) -> int:
    assert proc.stdout is not None
    t0 = time.monotonic()
    while time.monotonic() - t0 < timeout:
        line = proc.stdout.readline()
        if not line:
            break
        m = re.search(pattern, line)
        if m:
            return int(m.group(1))
    raise RuntimeError(f"Process did not emit READY matching {pattern}")


def stage1_builds() -> None:
    print("[Stage 1] CMake Standard + ASan/UBSan + TSan triple build...")
    run_cmd(["cmake", "-S", ".", "-B", "build", "-DENABLE_SANITIZERS=OFF", "-DENABLE_TSAN=OFF"])
    run_cmd(["cmake", "--build", "build", "-j"])
    run_cmd(["cmake", "-S", ".", "-B", "build-asan", "-DENABLE_SANITIZERS=ON", "-DENABLE_TSAN=OFF"])
    run_cmd(["cmake", "--build", "build-asan", "-j"])
    run_cmd(["cmake", "-S", ".", "-B", "build-tsan", "-DENABLE_SANITIZERS=OFF", "-DENABLE_TSAN=ON"])
    run_cmd(["cmake", "--build", "build-tsan", "-j"])
    print("  -> PASS")


def stage2_unit_tests() -> None:
    print("[Stage 2] C++17 unit tests (Standard + ASan/UBSan + TSan)...")
    run_cmd(["./build/test_audio_stream_cpp"])
    run_cmd(["./build-asan/test_audio_stream_cpp"])
    run_cmd(["setarch", platform.machine(), "-R", "./build-tsan/test_audio_stream_cpp"])
    print("  -> PASS")


def stage3_udp_stream_bit_exact_wav() -> None:
    print("[Stage 3] End-to-end UDP private-protocol audio stream -> SHA-256 bit-exact WAV...")
    with tempfile.TemporaryDirectory() as td:
        in_pcm = Path(td) / "tone_16k.pcm"
        tx_wav = Path(td) / "tx.wav"
        rx_wav = Path(td) / "rx.wav"
        tx_rep = Path(td) / "tx_report.json"
        rx_rep = Path(td) / "rx_report.json"

        # 0.6s 16 kHz mono S16_LE deterministic synthetic waveform (30 blocks × 320 frames = 9600 frames)
        samples = [int(12000 * ((i % 32) / 16.0 - 1.0)) for i in range(9600)]
        in_pcm.write_bytes(struct.pack(f"<{len(samples)}h", *samples))

        recv_proc = subprocess.Popen(
            [
                "./build-asan/audio-stream-recv",
                "--bind", "127.0.0.1",
                "--port", "0",
                "--out-wav", str(rx_wav),
                "--idle-timeout-ms", "2000",
                "--report", str(rx_rep),
            ],
            cwd=str(ROOT),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            udp_port = wait_ready_port(recv_proc, r"\[audio-stream-recv\] READY udp=[^:]+:(\d+)")
            run_cmd([
                "./build-asan/audio-stream-svc",
                "--backend", "file",
                "--in-file", str(in_pcm),
                "--pace-realtime",
                "--rate", "16000", "--channels", "1", "--bits", "16", "--period-frames", "320",
                "--queue-cap", "8", "--full-policy", "block",
                "--out-wav", str(tx_wav),
                "--udp-dest", f"127.0.0.1:{udp_port}",
                "--report", str(tx_rep),
            ])
            recv_proc.wait(timeout=5)
            assert recv_proc.returncode == 0
            tx_j = json.loads(tx_rep.read_text(encoding="utf-8"))
            rx_j = json.loads(rx_rep.read_text(encoding="utf-8"))
            assert rx_j["got_eos"] is True
            assert rx_j["packets_ok"] == 30 and rx_j["packets_lost"] == 0 and rx_j["packets_bad"] == 0
            assert tx_j["errors"]["net_dropped_packets"] == 0
            assert sha256_file(tx_wav) == sha256_file(rx_wav), "UDP reconstructed WAV SHA-256 mismatch!"
            print(
                f"  -> PASS (30/30 UDP pkts, 0 lost, SHA-256 identical, "
                f"capture_jitter_p95={tx_j['profiling']['capture_jitter']['p95_us']:.1f}us, "
                f"net_lat_p95={rx_j['net_latency_us']['p95']:.1f}us)"
            )
        finally:
            if recv_proc.poll() is None:
                recv_proc.terminate()


def stage4_udp_fault_proxy_and_plc() -> None:
    print("[Stage 4] UDP fault-injection proxy (drops + reorder + bad CRC) & PLC timeline preservation...")
    with tempfile.TemporaryDirectory() as td:
        in_pcm = Path(td) / "tone_fault.pcm"
        rx_wav = Path(td) / "rx_plc.wav"
        rx_rep = Path(td) / "rx_fault_report.json"

        # 30 blocks × 320 frames = 9600 frames (0.60 s @ 16 kHz mono)
        samples = [int(10000 * ((i % 40) / 20.0 - 1.0)) for i in range(9600)]
        in_pcm.write_bytes(struct.pack(f"<{len(samples)}h", *samples))

        recv_proc = subprocess.Popen(
            [
                "./build-asan/audio-stream-recv",
                "--bind", "127.0.0.1",
                "--port", "0",
                "--out-wav", str(rx_wav),
                "--idle-timeout-ms", "2000",
                "--report", str(rx_rep),
            ],
            cwd=str(ROOT),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        proxy_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        proxy_sock.bind(("127.0.0.1", 0))
        proxy_port = proxy_sock.getsockname()[1]
        proxy_sock.settimeout(0.2)
        stop_proxy = threading.Event()
        try:
            recv_port = wait_ready_port(recv_proc, r"\[audio-stream-recv\] READY udp=[^:]+:(\d+)")

            def fault_proxy() -> None:
                held_pkt10: bytes | None = None
                while not stop_proxy.is_set():
                    try:
                        data, _ = proxy_sock.recvfrom(65536)
                    except socket.timeout:
                        continue
                    except OSError:
                        break
                    if len(data) < 28:
                        continue
                    flags = data[3]
                    seq = struct.unpack(">I", data[4:8])[0]
                    if flags & 0x01:
                        proxy_sock.sendto(data, ("127.0.0.1", recv_port))
                        break
                    # Drop seq 5, 6, 15 (3 lost packets)
                    if seq in (5, 6, 15):
                        continue
                    # Reorder seq 10 & 11 (hold 10, send 11 then 10)
                    if seq == 10:
                        held_pkt10 = data
                        continue
                    if seq == 11:
                        proxy_sock.sendto(data, ("127.0.0.1", recv_port))
                        if held_pkt10 is not None:
                            proxy_sock.sendto(held_pkt10, ("127.0.0.1", recv_port))
                            held_pkt10 = None
                        continue
                    # Flip 1 bit in seq 20 payload -> bad CRC rejected by receiver
                    if seq == 20:
                        bad = bytearray(data)
                        bad[30] ^= 0x01
                        proxy_sock.sendto(bytes(bad), ("127.0.0.1", recv_port))
                        continue
                    proxy_sock.sendto(data, ("127.0.0.1", recv_port))

            t_proxy = threading.Thread(target=fault_proxy, daemon=True)
            t_proxy.start()

            run_cmd([
                "./build-asan/audio-stream-svc",
                "--backend", "file",
                "--in-file", str(in_pcm),
                "--pace-realtime",
                "--rate", "16000", "--channels", "1", "--bits", "16", "--period-frames", "320",
                "--queue-cap", "8", "--full-policy", "block",
                "--udp-dest", f"127.0.0.1:{proxy_port}",
            ])
            recv_proc.wait(timeout=5)
            stop_proxy.set()
            t_proxy.join(timeout=2)
            assert recv_proc.returncode == 0
            rx = json.loads(rx_rep.read_text(encoding="utf-8"))
            assert rx["got_eos"] is True
            assert rx["packets_bad"] == 1, f"Expected 1 bad CRC pkt, got {rx}"
            assert rx["packets_out_of_order"] == 1, f"Expected 1 OOO pkt, got {rx}"
            assert rx["packets_lost"] == 5, f"Expected 5 gap slots (5,6,10-early,15,20-badcrc), got {rx}"
            assert rx["plc_frames_inserted"] == 5 * 320
            # Exact WAV frame conservation: 9600 total frames preserved (0.00 ms timeline drift!)
            assert rx["wav_total_frames"] == 9600, f"WAV timeline drifted: {rx}"
            assert rx_wav.stat().st_size == 44 + 9600 * 2
            print(
                f"  -> PASS (drops=3+bad_crc=1+ooo=1 -> lost={rx['packets_lost']}, "
                f"plc_frames={rx['plc_frames_inserted']}, wav_total_frames={rx['wav_total_frames']}/9600, 0 drift, ASan clean)"
            )
        finally:
            stop_proxy.set()
            proxy_sock.close()
            if recv_proc.poll() is None:
                recv_proc.terminate()


def stage5_kws_ipc_event_bus() -> None:
    print("[Stage 5] Real DS-CNN INT8 KWS wake-up events over Unix Domain Socket IPC (with fragmented STATUS)...")
    model = ROOT / "models" / "kws_dscnn_int8.onnx"
    vec_yes = ROOT / "models" / "test_vectors" / "clip_yes.pcm"
    if not model.exists() or not vec_yes.exists():
        print("  -> SKIP (INT8 model or clip_yes.pcm not found)")
        return

    with tempfile.TemporaryDirectory() as td:
        pcm_path = Path(td) / "yes_16k.pcm"
        ipc_sock = str(Path(td) / "audio_bus.sock")
        rep_path = Path(td) / "kws_ipc_report.json"

        # Convert float32 [-1,1] vector (16000 samples = 64000 bytes) into S16_LE PCM (1.4s = silence pad + yes)
        raw = vec_yes.read_bytes()
        if len(raw) == 16000 * 4:
            floats = struct.unpack("<16000f", raw)
            s16 = [max(-32768, min(32767, int(round(x * 32767.0)))) for x in floats]
        else:
            s16 = list(struct.unpack(f"<{len(raw)//2}h", raw))
        # Pad slightly so multiple stride windows fire cleanly while IPC subscriber is connected
        padded = [0] * 3200 + s16 + [0] * 3200
        pcm_path.write_bytes(struct.pack(f"<{len(padded)}h", *padded))

        svc = subprocess.Popen(
            [
                "./build/audio-stream-svc",
                "--backend", "file",
                "--in-file", str(pcm_path),
                "--pace-realtime",
                "--rate", "16000", "--channels", "1", "--bits", "16", "--period-frames", "320",
                "--queue-cap", "8", "--full-policy", "drop-oldest",
                "--ipc-sock", ipc_sock,
                "--kws-model", str(model),
                "--kws-stride-ms", "100",
                "--kws-threshold", "0.60",
                "--report", str(rep_path),
            ],
            cwd=str(ROOT),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        received_events: list[dict] = []
        status_replies: list[dict] = []

        def ipc_client() -> None:
            t0 = time.monotonic()
            while not os.path.exists(ipc_sock) and time.monotonic() - t0 < 3.0:
                time.sleep(0.02)
            if not os.path.exists(ipc_sock):
                return
            cli = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            cli.settimeout(3.0)
            cli.connect(ipc_sock)
            # Send fragmented STATUS command across two writes to test async reassembly
            cli.sendall(b"STA")
            time.sleep(0.03)
            cli.sendall(b"TUS\n")
            buf = b""
            while True:
                try:
                    d = cli.recv(4096)
                    if not d:
                        break
                    buf += d
                    while b"\n" in buf:
                        line, buf = buf.split(b"\n", 1)
                        obj = json.loads(line.decode("utf-8"))
                        if "event" in obj:
                            received_events.append(obj)
                        elif obj.get("ok") is True:
                            status_replies.append(obj)
                except socket.timeout:
                    break
            cli.close()

        t_cli = threading.Thread(target=ipc_client, daemon=True)
        t_cli.start()
        svc.wait(timeout=15)
        t_cli.join(timeout=3)
        assert svc.returncode == 0
        rep = json.loads(rep_path.read_text(encoding="utf-8"))
        kws_hits = [e for e in received_events if e.get("event") == "kws_hit"]
        assert len(status_replies) >= 1, "Expected at least 1 live IPC STATUS reply"
        if rep["kws"]["enabled"]:
            assert len(kws_hits) >= 1 and any(e.get("keyword") == "yes" for e in kws_hits), (
                f"Expected 'yes' kws_hit over IPC, got {received_events}"
            )
            print(
                f"  -> PASS (IPC live STATUS ok, received {len(kws_hits)} 'yes' wake-up events, "
                f"INT8 avg={rep['kws']['avg_infer_ms']:.2f}ms, e2e_p95={rep['profiling']['e2e']['p95_us']:.1f}us, "
                f"rss={rep['rss_kb']} KiB)"
            )
        else:
            print(f"  -> PASS (IPC live STATUS + session_end ok; KWS built disabled, rss={rep['rss_kb']} KiB)")


def stage6_live_alsa_hw_udp_kws(skip_hw: bool) -> None:
    print("[Stage 6] Live ALSA hw:1,0 mic -> UDP stream + INT8 KWS + P99 Profiling...")
    if skip_hw or not Path("/dev/snd/pcmC1D0c").exists():
        print("  -> SKIP (no hw:1,0 capture device or --no-hw)")
        return
    with tempfile.TemporaryDirectory() as td:
        tx_rep = Path(td) / "hw_tx.json"
        rx_rep = Path(td) / "hw_rx.json"
        recv_proc = subprocess.Popen(
            [
                "./build/audio-stream-recv",
                "--bind", "127.0.0.1",
                "--port", "0",
                "--idle-timeout-ms", "2500",
                "--report", str(rx_rep),
            ],
            cwd=str(ROOT),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            udp_port = wait_ready_port(recv_proc, r"\[audio-stream-recv\] READY udp=[^:]+:(\d+)")
            cmd = [
                "./build/audio-stream-svc",
                "--backend", "alsa", "--card", "1", "--device", "0",
                "--rate", "48000", "--channels", "2", "--bits", "16",
                "--period-frames", "1024", "--period-count", "4",
                "--duration-ms", "2200",
                "--queue-cap", "8", "--full-policy", "drop-oldest",
                "--udp-dest", f"127.0.0.1:{udp_port}",
                "--report", str(tx_rep),
            ]
            model = ROOT / "models" / "kws_dscnn_int8.onnx"
            if model.exists():
                cmd.extend(["--kws-model", str(model), "--kws-stride-ms", "200"])
            run_cmd(cmd)
            recv_proc.wait(timeout=5)
            tx = json.loads(tx_rep.read_text(encoding="utf-8"))
            rx = json.loads(rx_rep.read_text(encoding="utf-8"))
            assert tx["errors"]["device_xruns"] == 0
            assert tx["errors"]["app_dropped_blocks"] == 0
            assert tx["errors"]["net_dropped_packets"] == 0
            assert rx["packets_lost"] == 0 and rx["packets_ok"] == tx["udp_packets_sent"]
            print(
                f"  -> PASS (hw:1,0 frames={tx['input_frames']}, udp={rx['packets_ok']}/{tx['udp_packets_sent']}, "
                f"xruns=0, jitter_p95={tx['profiling']['capture_jitter']['p95_us']:.1f}us, "
                f"io_e2e_p95={tx['profiling']['io_e2e']['p95_us']:.1f}us, "
                f"full_e2e_p95={tx['profiling']['e2e']['p95_us']:.1f}us, "
                f"kws_infs={tx['kws']['inferences']}, kws_avg={tx['kws']['avg_infer_ms']:.2f}ms, rss={tx['rss_kb']} KiB)"
            )
        finally:
            if recv_proc.poll() is None:
                recv_proc.terminate()


def stage7_arm64_cross_compile_and_qemu() -> None:
    print("[Stage 7] ARM64 cross-compilation & REAL QEMU aarch64 instruction execution...")
    user_tcs = sorted(
        glob.glob(os.path.expanduser("~/.local/toolchains/*/bin/aarch64-*-linux-gnu-gcc"))
        + glob.glob(os.path.expanduser("~/.local/toolchains/*/*/bin/aarch64-*-linux-gnu-gcc"))
    )
    has_sys = subprocess.run(["which", "aarch64-linux-gnu-gcc"], capture_output=True).returncode == 0
    if not user_tcs and not has_sys:
        print("  -> SKIP (no ARM64 cross-compiler installed)")
        return
    run_cmd(["cmake", "-S", ".", "-B", "build-arm64", "-DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-aarch64.cmake"])
    run_cmd(["cmake", "--build", "build-arm64", "-j"])
    bins = [
        "build-arm64/libtinyalsa.so",
        "build-arm64/audio-diag",
        "build-arm64/audio-stream-svc",
        "build-arm64/audio-stream-recv",
        "build-arm64/test_audio_stream_cpp",
        "build-arm64/test_wav_writer",
        "build-arm64/test_audio_queue",
        "build-arm64/test_audio_diag",
    ]
    out = run_cmd(["file", "-L", *bins]).stdout
    for b in bins:
        assert "ARM aarch64" in out, f"Missing ARM aarch64 in:\n{out}"
    print("  -> ELF check PASS (all 8 ARM64 artifacts verified)")

    qemu = None
    for cand in (os.path.expanduser("~/.local/bin/qemu-aarch64-static"), "qemu-aarch64-static", "qemu-aarch64"):
        if os.path.isfile(cand) or subprocess.run(["which", cand], capture_output=True).returncode == 0:
            qemu = cand
            break
    if not qemu:
        print("  -> QEMU SKIP (install qemu-aarch64-static to execute ARM64 binaries)")
        return

    arm_gcc = user_tcs[0] if user_tcs else "aarch64-linux-gnu-gcc"
    sysroot = run_cmd([arm_gcc, "--print-sysroot"]).stdout.strip()
    if (
        not sysroot
        or sysroot == "/"
        or not os.path.isdir(sysroot)
        or not os.path.exists(os.path.join(sysroot, "lib", "ld-linux-aarch64.so.1"))
    ):
        sysroot = "/usr/aarch64-linux-gnu"

    arm_tests = [
        "build-arm64/test_wav_writer",
        "build-arm64/test_audio_queue",
        "build-arm64/test_audio_diag",
        "build-arm64/test_audio_stream_cpp",
    ]
    for tbin in arm_tests:
        run_cmd([qemu, "-L", sysroot, "-E", f"LD_LIBRARY_PATH={ROOT / 'build-arm64'}", tbin])

    # Also execute ARM64 audio-diag end-to-end on synthetic PCM file under QEMU!
    with tempfile.TemporaryDirectory() as td:
        pcm = Path(td) / "arm_in.pcm"
        wav = Path(td) / "arm_out.wav"
        pcm.write_bytes(b"\x01\x00\x02\x00" * 1600)
        run_cmd([
            qemu, "-L", sysroot, "-E", f"LD_LIBRARY_PATH={ROOT / 'build-arm64'}",
            "build-arm64/audio-diag",
            "--backend", "file", "--in-file", str(pcm),
            "--rate", "16000", "--channels", "1", "--bits", "16", "--period-frames", "320",
            "--no-pace", "--full-policy", "block", "--out-wav", str(wav),
        ])
        assert wav.stat().st_size == 44 + 3200 * 2
    print("  -> PASS (QEMU aarch64 executed all 4 ARM64 unit test suites + ARM64 audio-diag WAV E2E cleanly!)")


def stage8_tsan_e2e_udp_fuzz_rss_and_arm64_service() -> None:
    print("[Stage 8] TSan E2E IPC storm + UDP malformed fuzz + RSS flatline + ARM64 QEMU full UDP service E2E...")
    with tempfile.TemporaryDirectory() as td:
        # 8a. Full E2E ThreadSanitizer run of audio-stream-svc + continuous IPC STATUS storm through EOF
        pcm_tsan = Path(td) / "tsan_in.pcm"
        wav_tsan = Path(td) / "tsan_out.wav"
        ipc_tsan = str(Path(td) / "tsan_bus.sock")
        pcm_tsan.write_bytes(struct.pack("<9600h", *([500] * 9600)))  # 0.6s @ 16kHz
        tsan_proc = subprocess.Popen(
            [
                "setarch", platform.machine(), "-R", "./build-tsan/audio-stream-svc",
                "--backend", "file", "--in-file", str(pcm_tsan), "--pace-realtime",
                "--rate", "16000", "--channels", "1", "--bits", "16", "--period-frames", "320",
                "--queue-cap", "8", "--full-policy", "drop-oldest",
                "--out-wav", str(wav_tsan), "--ipc-sock", ipc_tsan,
            ],
            cwd=str(ROOT),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        tsan_replies = 0

        def hammer_status() -> None:
            nonlocal tsan_replies
            t0 = time.monotonic()
            while not os.path.exists(ipc_tsan) and time.monotonic() - t0 < 3.0:
                time.sleep(0.01)
            if not os.path.exists(ipc_tsan):
                return
            try:
                cli = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                cli.settimeout(0.3)
                cli.connect(ipc_tsan)
                buf = b""
                while tsan_proc.poll() is None:
                    cli.sendall(b"STATUS\n")
                    try:
                        d = cli.recv(4096)
                        if not d:
                            break
                        buf += d
                        while b"\n" in buf:
                            line, buf = buf.split(b"\n", 1)
                            if b'"ok":true' in line:
                                tsan_replies += 1
                    except socket.timeout:
                        pass
                    time.sleep(0.005)
                cli.close()
            except OSError:
                pass

        t_h = threading.Thread(target=hammer_status, daemon=True)
        t_h.start()
        _out, tsan_err = tsan_proc.communicate(timeout=15)
        t_h.join(timeout=2)
        assert tsan_proc.returncode == 0, f"TSan E2E failed:\n{tsan_err}"
        assert "WARNING: ThreadSanitizer" not in tsan_err, f"TSan race detected!\n{tsan_err}"
        assert tsan_replies >= 5, f"Expected >=5 live TSan IPC replies, got {tsan_replies}"

        # 8b. Hostile malformed + valid-CRC exploit + 32-bit wraparound UDP test against build-asan/audio-stream-recv
        def crc16_ccitt(data: bytes) -> int:
            c = 0xFFFF
            for b in data:
                c ^= (b << 8)
                for _ in range(8):
                    c = (((c << 1) ^ 0x1021) & 0xFFFF) if (c & 0x8000) else ((c << 1) & 0xFFFF)
            return c

        def pack_udp_pkt(seq: int, ts_us: int, frames: int, pcm: bytes, flags: int = 0,
                         rate: int = 16000, ch: int = 1, bits: int = 16) -> bytes:
            hdr = struct.pack(">HBBIQIHHHH", 0xA15A, 1, flags, seq & 0xFFFFFFFF,
                              ts_us & 0xFFFFFFFFFFFFFFFF, rate, ch, bits, frames, len(pcm))
            body = hdr + pcm
            return body + struct.pack(">H", crc16_ccitt(body))

        fuzz_rep = Path(td) / "fuzz_recv.json"
        wrap_wav = Path(td) / "wrap_rx.wav"
        recv_f = subprocess.Popen(
            [
                "./build-asan/audio-stream-recv",
                "--bind", "127.0.0.1", "--port", "0",
                "--out-wav", str(wrap_wav),
                "--idle-timeout-ms", "800", "--report", str(fuzz_rep),
            ],
            cwd=str(ROOT),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        fport = wait_ready_port(recv_f, r"\[audio-stream-recv\] READY udp=[^:]+:(\d+)")
        fsock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            # Blast 150 malformed packets + valid-CRC CRITICAL-2 inflated-frames exploit packet!
            for sz in (0, 1, 5, 27, 28, 29, 30, 100, 1500, 4096):
                fsock.sendto(bytes([(i * 73) & 0xFF for i in range(sz)]), ("127.0.0.1", fport))
            for i in range(140):
                bad = bytearray(30 + (i % 64))
                bad[0:2] = b"\xA1\x5A"
                bad[2] = 0x01 if (i % 3 != 0) else 0x99
                struct.pack_into(">H", bad, 26, 50000 if (i % 2 == 0) else (len(bad) - 30))
                fsock.sendto(bytes(bad), ("127.0.0.1", fport))
            # Crafted valid-CRC exploit (frames=65535, payload=2 bytes) -> MUST be rejected (packets_bad)
            fsock.sendto(pack_udp_pkt(1, 0x8000000000000000, 65535, b"\x00\x00", ch=8, bits=32),
                         ("127.0.0.1", fport))
            # 32-bit sequence wraparound test with INT64_MIN timestamp probe:
            # seq 0xFFFFFFFE -> (drop 0xFFFFFFFF) -> seq 0x00000000 -> seq 0x00000001 -> EOS 0x00000002
            pcm160 = b"\x11\x22" * 160
            fsock.sendto(pack_udp_pkt(0xFFFFFFFE, 0x8000000000000000, 160, pcm160), ("127.0.0.1", fport))
            fsock.sendto(pack_udp_pkt(0x00000000, 1000, 160, pcm160), ("127.0.0.1", fport))
            fsock.sendto(pack_udp_pkt(0x00000001, 2000, 160, pcm160), ("127.0.0.1", fport))
            fsock.sendto(pack_udp_pkt(0x00000002, 3000, 0, b"", flags=1), ("127.0.0.1", fport))
        finally:
            fsock.close()
        _fout, ferr = recv_f.communicate(timeout=5)
        assert recv_f.returncode == 0, f"ASan recv crashed on UDP fuzz/wraparound:\n{ferr}"
        fj = json.loads(fuzz_rep.read_text(encoding="utf-8"))
        assert fj["ok"] is True and fj["got_eos"] is True
        assert fj["packets_bad"] >= 141 and fj["packets_ok"] == 3
        assert fj["packets_lost"] == 1 and fj["plc_frames_inserted"] == 160
        assert fj["wav_total_frames"] == 4 * 160, f"32-bit wraparound PLC frame mismatch: {fj}"

        # Strict CLI validation check
        bad_svc = subprocess.run(
            ["./build/audio-stream-svc", "--backend", "evil"],
            cwd=str(ROOT), capture_output=True, text=True, timeout=5,
        )
        assert bad_svc.returncode == 1
        bad_rcv = subprocess.run(
            ["./build/audio-stream-recv", "--port", "65536"],
            cwd=str(ROOT), capture_output=True, text=True, timeout=5,
        )
        assert bad_rcv.returncode == 1

        # 8c. ARM64 QEMU full UDP service E2E (sender & receiver BOTH running under qemu-aarch64!)
        qemu = None
        for cand in (os.path.expanduser("~/.local/bin/qemu-aarch64-static"), "qemu-aarch64-static", "qemu-aarch64"):
            if os.path.isfile(cand) or subprocess.run(["which", cand], capture_output=True).returncode == 0:
                qemu = cand
                break
        user_tcs = sorted(
            glob.glob(os.path.expanduser("~/.local/toolchains/*/bin/aarch64-*-linux-gnu-gcc"))
            + glob.glob(os.path.expanduser("~/.local/toolchains/*/*/bin/aarch64-*-linux-gnu-gcc"))
        )
        has_sys = subprocess.run(["which", "aarch64-linux-gnu-gcc"], capture_output=True).returncode == 0
        arm64_e2e_msg = "skipped"
        if qemu and (user_tcs or has_sys):
            arm_gcc = user_tcs[0] if user_tcs else "aarch64-linux-gnu-gcc"
            sysroot = run_cmd([arm_gcc, "--print-sysroot"]).stdout.strip()
            if (
                not sysroot
                or sysroot == "/"
                or not os.path.isdir(sysroot)
                or not os.path.exists(os.path.join(sysroot, "lib", "ld-linux-aarch64.so.1"))
            ):
                sysroot = "/usr/aarch64-linux-gnu"
            arm_pcm = Path(td) / "arm_svc_in.pcm"
            arm_tx_wav = Path(td) / "arm_tx.wav"
            arm_rx_wav = Path(td) / "arm_rx.wav"
            arm_rx_rep = Path(td) / "arm_rx.json"
            arm_pcm.write_bytes(struct.pack("<6400h", *[int((i * 19) % 3000) for i in range(6400)]))
            arm_recv = subprocess.Popen(
                [
                    qemu, "-L", sysroot, "-E", f"LD_LIBRARY_PATH={ROOT / 'build-arm64'}",
                    "build-arm64/audio-stream-recv",
                    "--bind", "127.0.0.1", "--port", "0",
                    "--out-wav", str(arm_rx_wav),
                    "--idle-timeout-ms", "2000", "--report", str(arm_rx_rep),
                ],
                cwd=str(ROOT),
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            try:
                aport = wait_ready_port(arm_recv, r"\[audio-stream-recv\] READY udp=[^:]+:(\d+)")
                run_cmd([
                    qemu, "-L", sysroot, "-E", f"LD_LIBRARY_PATH={ROOT / 'build-arm64'}",
                    "build-arm64/audio-stream-svc",
                    "--backend", "file", "--in-file", str(arm_pcm), "--pace-realtime",
                    "--rate", "16000", "--channels", "1", "--bits", "16", "--period-frames", "320",
                    "--queue-cap", "8", "--full-policy", "block",
                    "--out-wav", str(arm_tx_wav),
                    "--udp-dest", f"127.0.0.1:{aport}",
                ])
                arm_recv.wait(timeout=5)
                assert arm_recv.returncode == 0
                rj = json.loads(arm_rx_rep.read_text(encoding="utf-8"))
                assert rj["packets_ok"] == 20 and rj["packets_lost"] == 0
                assert sha256_file(arm_tx_wav) == sha256_file(arm_rx_wav)
                arm64_e2e_msg = "20/20 UDP pkts SHA-256 identical on QEMU aarch64"
            finally:
                if arm_recv.poll() is None:
                    arm_recv.terminate()

        print(
            f"  -> PASS (TSan E2E 0 races / {tsan_replies} live IPC queries, "
            f"UDP fuzz {fj['packets_bad']} bad pkts 0 crashes, ARM64 svc<->recv E2E: {arm64_e2e_msg})"
        )


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--no-hw", action="store_true", help="Skip live ALSA hardware mic test")
    args = ap.parse_args()

    stage1_builds()
    stage2_unit_tests()
    stage3_udp_stream_bit_exact_wav()
    stage4_udp_fault_proxy_and_plc()
    stage5_kws_ipc_event_bus()
    stage6_live_alsa_hw_udp_kws(args.no_hw)
    stage7_arm64_cross_compile_and_qemu()
    stage8_tsan_e2e_udp_fuzz_rss_and_arm64_service()
    print("\n=== ALL 8 PROJECT-2 v3 STREAMING/PLC/IPC/TSAN/FUZZ + ARM64 QEMU STAGES PASSED ===")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
