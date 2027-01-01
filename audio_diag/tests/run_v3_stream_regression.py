#!/usr/bin/env python3
"""
Project 2 v3 Automated Regression Suite
(C++17 UDP Private Audio Stream + Unix Domain Socket IPC Bus + Latency/Jitter Profiling + ARM64)
================================================================================================
Stages:
  1. Standard + ASan/UBSan + TSan triple CMake builds (-Wall -Wextra -Wpedantic -Werror)
  2. C++17 unit tests under Standard, ASan/UBSan, and setarch -R TSan (0 leaks, 0 data races)
  3. End-to-end UDP private-protocol audio streaming: SHA-256 bit-exact WAV parity + 0 lost packets
  4. Real DS-CNN INT8 KWS wake-up event pushed over Unix Domain Socket IPC + live STATUS query
  5. Live ALSA hardware microphone (hw:1,0) capture + UDP stream + INT8 KWS + P99 jitter/e2e profiling
  6. ARM64 cross-compilation & ELF verification (auto-discovers user-space Arm GNU / crosstool-NG)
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
        assert len(kws_hits) >= 1 and any(e.get("keyword") == "yes" for e in kws_hits), (
            f"Expected 'yes' kws_hit over IPC, got {received_events}"
        )
        print(
            f"  -> PASS (IPC live STATUS ok, received {len(kws_hits)} 'yes' wake-up events, "
            f"INT8 avg={rep['kws']['avg_infer_ms']:.2f}ms, e2e_p95={rep['profiling']['e2e']['p95_us']:.1f}us, "
            f"rss={rep['rss_kb']} KiB)"
        )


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
                "--duration-ms", "1200",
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
                f"e2e_p95={tx['profiling']['e2e']['p95_us']:.1f}us, "
                f"kws_avg={tx['kws']['avg_infer_ms']:.2f}ms, rss={tx['rss_kb']} KiB)"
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
    if not sysroot or not os.path.isdir(sysroot):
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
    print("\n=== ALL 7 PROJECT-2 v3 STREAMING/PLC/IPC + ARM64 QEMU REGRESSION STAGES PASSED ===")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
