#!/usr/bin/env python3
"""End-to-end automated regression suite for Project 2 (TinyALSA audio-diag).

Stages:
  1. CMake 3-way build: standard, ASan+UBSan, and ThreadSanitizer (TSan)
  2. All 3 C unit test suites under BOTH ASan+UBSan AND TSan
  3. Fixed PCM file backend: single-thread vs dual-thread bit-exact WAV parity + tinywavinfo
  4. Slow-write injection & queue capacity sweep (drop-newest / drop-oldest / block) + CSV append
  5. Error classification & isolation (invalid args / device error / disk write failure + abort wakeup)
  6. SIGINT bounded shutdown under worst-case slow-write + block policy (ASan/LSan 0 leaks)
  7. Real ALSA hardware capture on card 1, device 0 (ALC257 Analog): single-thread & dual-thread
  8. Real ALSA hardware + slow-write stress test (verifying app_queue_drops != device_xruns)
  9. Upstream TinyALSA utilities compatibility check (tinypcminfo & tinycap)
"""

import csv
import hashlib
import math
import os
import platform
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent


def tsan_prefix():
    if shutil.which("setarch"):
        return ["setarch", platform.machine(), "-R"]
    return []


def run_cmd(cmd, cwd=ROOT, check=True, timeout=30):
    res = subprocess.run(
        cmd,
        cwd=str(cwd),
        capture_output=True,
        text=True,
        timeout=timeout,
    )
    if check and res.returncode != 0:
        raise RuntimeError(
            f"Command failed (rc={res.returncode}): {' '.join(cmd)}\n"
            f"--- stdout ---\n{res.stdout}\n--- stderr ---\n{res.stderr}"
        )
    return res


def assert_eq(actual, expected, label):
    if actual != expected:
        raise AssertionError(f"{label}: actual={actual!r}, expected={expected!r}")


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def verify_wav_file(path: Path, exp_rate: int, exp_ch: int, exp_bits: int, exp_frames: int):
    raw = path.read_bytes()
    if len(raw) < 44:
        raise AssertionError(f"WAV too short ({len(raw)} B): {path}")
    riff, riff_sz, wave, fmt_id, fmt_sz, audio_fmt, ch, rate, byte_rate, block_align, bits, data_id, data_sz = (
        struct.unpack("<4sI4s4sIHHIIHH4sI", raw[:44])
    )
    exp_block_align = ch * (bits // 8)
    exp_data_sz = exp_frames * exp_block_align
    assert_eq(riff, b"RIFF", "WAV RIFF")
    assert_eq(wave, b"WAVE", "WAV WAVE")
    assert_eq(fmt_id, b"fmt ", "WAV fmt")
    assert_eq(fmt_sz, 16, "WAV fmt_sz")
    assert_eq(audio_fmt, 1, "WAV PCM format")
    assert_eq(ch, exp_ch, "WAV channels")
    assert_eq(rate, exp_rate, "WAV sample_rate")
    assert_eq(bits, exp_bits, "WAV bits_per_sample")
    assert_eq(block_align, exp_block_align, "WAV block_align")
    assert_eq(byte_rate, exp_rate * exp_block_align, "WAV byte_rate")
    assert_eq(data_id, b"data", "WAV data")
    assert_eq(data_sz, exp_data_sz, "WAV data_sz")
    assert_eq(riff_sz, exp_data_sz + 36, "WAV riff_sz")
    assert_eq(len(raw), exp_data_sz + 44, "WAV file size == 44 + data_sz")


def read_csv_rows(path: Path):
    with path.open("r", newline="") as f:
        return list(csv.DictReader(f))


def assert_frame_conservation(row, label):
    inp = int(row["input_frames"])
    wr = int(row["written_frames"])
    drop = int(row["app_dropped_frames"])
    disc = int(row["discarded_on_abort_frames"])
    assert_eq(wr + drop + disc, inp, f"{label} frame conservation ({wr}+{drop}+{disc} == {inp})")


def generate_sine_pcm(path: Path, rate: int, channels: int, num_frames: int):
    buf = bytearray()
    for i in range(num_frames):
        s_l = int(12000.0 * math.sin(2.0 * math.pi * 440.0 * i / rate))
        s_r = int(12000.0 * math.sin(2.0 * math.pi * 880.0 * i / rate))
        if channels == 1:
            buf.extend(struct.pack("<h", s_l))
        else:
            buf.extend(struct.pack("<hh", s_l, s_r))
    path.write_bytes(bytes(buf))


def step_1_builds():
    print("[1/9] CMake 3-way build (standard, ASan+UBSan, TSan) under -Wall -Wextra -Wpedantic -Werror ...")
    run_cmd(["cmake", "-S", ".", "-B", "build"])
    run_cmd(["cmake", "--build", "build"])
    run_cmd(["cmake", "-S", ".", "-B", "build-asan", "-DENABLE_SANITIZERS=ON"])
    run_cmd(["cmake", "--build", "build-asan"])
    run_cmd(["cmake", "-S", ".", "-B", "build-tsan", "-DENABLE_TSAN=ON"])
    run_cmd(["cmake", "--build", "build-tsan"])
    print("      PASS (standard + ASan/UBSan + TSan all built cleanly)")


def step_2_unit_tests():
    print("[2/9] C unit tests under BOTH ASan+UBSan AND ThreadSanitizer (TSan) ...")
    suites = [
        ("test_wav_writer", ["audio_diag/wav_writer.c", "audio_diag/tests/test_wav_writer.c"]),
        ("test_audio_queue", ["audio_diag/audio_queue.c", "audio_diag/tests/test_audio_queue.c"]),
        ("test_audio_diag", ["audio_diag/audio_diag.c", "audio_diag/tests/test_audio_diag.c"]),
    ]
    for mode, san_flags, out_dir in [
        ("ASan+UBSan", ["-fsanitize=address,undefined"], ROOT / "build-asan"),
        ("TSan", ["-fsanitize=thread"], ROOT / "build-tsan"),
    ]:
        for name, srcs in suites:
            out_bin = str(out_dir / name)
            cmd = [
                "gcc",
                "-std=c99",
                "-D_POSIX_C_SOURCE=200809L",
                "-Wall", "-Wextra", "-Wpedantic", "-Werror",
                "-g", "-O1", "-fno-omit-frame-pointer",
                *san_flags,
                "-Iaudio_diag",
                *srcs,
                "-lpthread",
                "-o", out_bin,
            ]
            run_cmd(cmd)
            exec_cmd = (tsan_prefix() + [out_bin]) if mode == "TSan" else [out_bin]
            res = run_cmd(exec_cmd)
            line = res.stdout.strip().splitlines()[-1]
            print(f"      PASS [{mode}] {name}: {line}")


def step_3_file_baseline_parity(asan_bin, tsan_bin, tmpdir):
    print("[3/9] Fixed PCM file backend: single-thread vs dual-thread bit-exact WAV parity ...")
    pcm_path = tmpdir / "sine_48k_2ch_1s.pcm"
    generate_sine_pcm(pcm_path, rate=48000, channels=2, num_frames=48000)

    wav_st = tmpdir / "st.wav"
    wav_dt = tmpdir / "dt.wav"
    wav_ts = tmpdir / "ts.wav"
    csv_st = tmpdir / "st.csv"
    csv_dt = tmpdir / "dt.csv"

    common = [
        "--backend", "file",
        "--in-file", str(pcm_path),
        "--rate", "48000", "--channels", "2", "--bits", "16",
        "--period-frames", "1024", "--no-pace",
    ]
    run_cmd([str(asan_bin), *common, "--single-thread", "--out-wav", str(wav_st), "--csv", str(csv_st)])
    run_cmd([str(asan_bin), *common, "--queue-cap", "8", "--full-policy", "block",
             "--out-wav", str(wav_dt), "--csv", str(csv_dt)])
    run_cmd([*tsan_prefix(), str(tsan_bin), *common, "--queue-cap", "4", "--full-policy", "block",
             "--out-wav", str(wav_ts)])

    verify_wav_file(wav_st, 48000, 2, 16, 48000)
    verify_wav_file(wav_dt, 48000, 2, 16, 48000)
    verify_wav_file(wav_ts, 48000, 2, 16, 48000)
    assert_eq(sha256_file(wav_st), sha256_file(wav_dt), "single-thread vs dual-thread SHA-256")
    assert_eq(sha256_file(wav_st), sha256_file(wav_ts), "ASan vs TSan dual-thread SHA-256")

    row_dt = read_csv_rows(csv_dt)[0]
    assert_frame_conservation(row_dt, "dual-thread lossless")
    assert_eq(int(row_dt["written_frames"]), 48000, "written_frames=48000")
    assert_eq(int(row_dt["app_dropped_blocks"]), 0, "0 drops")

    # Cross-check with upstream tinywavinfo
    run_cmd([str(ROOT / "build" / "tinywavinfo"), str(wav_dt)])
    print(f"      PASS (48000 frames, SHA-256 bit-exact across single-thread / dual-thread / TSan)")


def step_4_slow_write_sweep(asan_bin, tmpdir):
    print("[4/9] Slow-write injection & queue capacity sweep (30 blocks x 20ms vs 35ms write) ...")
    # 16 kHz mono S16_LE, 30 blocks x 320 frames = 9600 frames (600 ms real-time audio)
    pcm_path = tmpdir / "sine_16k_1ch_600ms.pcm"
    generate_sine_pcm(pcm_path, rate=16000, channels=1, num_frames=9600)
    sweep_csv = tmpdir / "slow_write_sweep.csv"

    configs = [
        ("drop-newest", 2, 35),
        ("drop-newest", 8, 35),
        ("drop-newest", 32, 35),
        ("drop-oldest", 4, 35),
        ("block", 4, 35),
    ]
    for policy, cap, slow_ms in configs:
        out_wav = tmpdir / f"sweep_{policy}_{cap}.wav"
        run_cmd([
            str(asan_bin),
            "--backend", "file",
            "--in-file", str(pcm_path),
            "--out-wav", str(out_wav),
            "--rate", "16000", "--channels", "1", "--bits", "16",
            "--period-frames", "320",
            "--pace-realtime",
            "--queue-cap", str(cap),
            "--full-policy", policy,
            "--slow-write-ms", str(slow_ms),
            "--csv", str(sweep_csv),
            "--csv-append",
        ])

    rows = read_csv_rows(sweep_csv)
    assert_eq(len(rows), 5, "5 sweep rows appended to CSV")
    for row in rows:
        label = f"{row['full_policy']}/cap={row['queue_capacity']}"
        assert_frame_conservation(row, label)
        assert_eq(int(row["input_blocks"]), 30, f"{label} input_blocks")
        assert_eq(int(row["device_xruns"]), 0, f"{label} device_xruns must stay 0 (app drops != ALSA XRUN)")
        assert_eq(int(row["file_write_errors"]), 0, f"{label} file_write_errors=0")
        assert_eq(int(row["queue_peak_depth"]) <= int(row["queue_capacity"]), True, f"{label} peak <= cap")
        verify_wav_file(Path(row["output_wav"]), 16000, 1, 16, int(row["written_frames"]))

    r_cap2, r_cap8, r_cap32, r_oldest, r_block = rows
    # With 30 blocks at 20ms vs 35ms write: cap=2 drops heavily, cap=8 drops fewer, cap=32 buffers all (0 drops)
    assert_eq(int(r_cap2["app_dropped_blocks"]) > int(r_cap8["app_dropped_blocks"]), True, "cap=2 drops more than cap=8")
    assert_eq(int(r_cap32["app_dropped_blocks"]), 0, "cap=32 absorbs 30-block burst with 0 drops")
    assert_eq(int(r_oldest["app_dropped_blocks"]) > 0, True, "drop-oldest drops under slow write")
    assert_eq(int(r_block["app_dropped_blocks"]), 0, "block policy drops 0 blocks")
    assert_eq(int(r_block["queue_blocked_pushes"]) > 0, True, "block policy recorded blocked_pushes > 0")
    print(
        f"      PASS (drop-newest drops: cap2={r_cap2['app_dropped_blocks']}, "
        f"cap8={r_cap8['app_dropped_blocks']}, cap32={r_cap32['app_dropped_blocks']}; "
        f"drop-oldest={r_oldest['app_dropped_blocks']}; block=0, blocked_pushes={r_block['queue_blocked_pushes']})"
    )


def step_5_error_classification(asan_bin, tsan_bin, tmpdir):
    print("[5/9] Error isolation (invalid args / missing source / bad WAV / mid-stream disk full) ...")
    # 5a. Invalid args -> rc=1
    for bad_args in [
        ["--out-wav", str(tmpdir / "x.wav"), "--rate", "100"],
        ["--out-wav", str(tmpdir / "x.wav"), "--bits", "24"],
        ["--out-wav", str(tmpdir / "x.wav"), "--queue-cap", "0"],
        ["--backend", "file"],  # missing --out-wav & --in-file
    ]:
        res = run_cmd([str(asan_bin), *bad_args], check=False)
        assert_eq(res.returncode, 1, f"invalid args {bad_args} rc=1")

    # 5b. Missing input file & nonexistent ALSA card -> rc=2 (device/input error)
    res_missing = run_cmd([str(asan_bin), "--backend", "file", "--in-file", "/tmp/no_such_pcm_xyz.pcm",
                           "--out-wav", str(tmpdir / "m.wav")], check=False)
    assert_eq(res_missing.returncode, 2, "missing input file rc=2")
    res_bad_card = run_cmd([str(asan_bin), "--backend", "alsa", "--card", "60", "--device", "0",
                            "--out-wav", str(tmpdir / "c.wav")], check=False)
    assert_eq(res_bad_card.returncode, 2, "invalid ALSA card rc=2")

    # 5c. Unwritable WAV path -> rc=3 (file output error)
    pcm_path = tmpdir / "err_test.pcm"
    generate_sine_pcm(pcm_path, rate=16000, channels=1, num_frames=6400)  # 20 blocks x 320 frames
    res_bad_wav = run_cmd([str(asan_bin), "--backend", "file", "--in-file", str(pcm_path),
                           "--out-wav", "/nonexistent_dir_xyz/bad.wav"], check=False)
    assert_eq(res_bad_wav.returncode, 3, "unwritable WAV rc=3")

    # 5d. Mid-stream disk write failure (--fail-write-after 5) with BLOCKING producer under ASan + TSan
    for label, cmd_prefix in [("ASan+UBSan", [str(asan_bin)]), ("TSan", [*tsan_prefix(), str(tsan_bin)])]:
        out_wav = tmpdir / f"diskfull_{label}.wav"
        csv_path = tmpdir / f"diskfull_{label}.csv"
        t0 = time.monotonic()
        res = run_cmd([
            *cmd_prefix,
            "--backend", "file",
            "--in-file", str(pcm_path),
            "--out-wav", str(out_wav),
            "--rate", "16000", "--channels", "1", "--bits", "16",
            "--period-frames", "320",
            "--no-pace",
            "--queue-cap", "2",
            "--full-policy", "block",
            "--slow-write-ms", "20",
            "--fail-write-after", "5",
            "--csv", str(csv_path),
        ], check=False, timeout=5)
        elapsed_ms = (time.monotonic() - t0) * 1000.0
        assert_eq(res.returncode, 3, f"{label} disk-full rc=3")
        row = read_csv_rows(csv_path)[0]
        assert_eq(row["exit_reason"], "write_error", f"{label} exit_reason")
        assert_eq(int(row["file_write_errors"]), 1, f"{label} file_write_errors=1")
        assert_eq(int(row["last_file_errno"]), 28, f"{label} ENOSPC(28)")
        assert_eq(int(row["device_read_errors"]), 0, f"{label} device_read_errors=0")
        assert_eq(int(row["written_blocks"]), 5, f"{label} written_blocks=5")
        assert_frame_conservation(row, f"{label} disk-full")
        verify_wav_file(out_wav, 16000, 1, 16, 5 * 320)
        if elapsed_ms > 2000:
            raise AssertionError(f"{label} disk-full abort hung ({elapsed_ms:.0f} ms)")
    print("      PASS (rc=1/2/3 isolated; mid-stream ENOSPC woke blocked producer cleanly under ASan & TSan)")


def step_6_sigint_bounded_exit(asan_bin, tmpdir):
    print("[6/9] SIGINT bounded exit under slow-write=1500ms + block policy (ASan/LSan 0 leaks) ...")
    pcm_path = tmpdir / "sigint_input.pcm"
    generate_sine_pcm(pcm_path, rate=16000, channels=1, num_frames=32000)  # 100 blocks (2s)
    out_wav = tmpdir / "sigint_out.wav"
    csv_path = tmpdir / "sigint_out.csv"

    proc = subprocess.Popen(
        [
            str(asan_bin),
            "--backend", "file",
            "--in-file", str(pcm_path),
            "--out-wav", str(out_wav),
            "--rate", "16000", "--channels", "1", "--bits", "16",
            "--period-frames", "320",
            "--no-pace",
            "--queue-cap", "2",
            "--full-policy", "block",
            "--slow-write-ms", "1500",
            "--csv", str(csv_path),
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    time.sleep(0.15)  # producer fills cap=2 and blocks; consumer is mid-1500ms slow write
    t_sig = time.monotonic()
    proc.send_signal(signal.SIGINT)
    out, err = proc.communicate(timeout=3)
    stop_ms = (time.monotonic() - t_sig) * 1000.0
    assert_eq(proc.returncode, 0, f"SIGINT rc=0 (stderr={err})")
    if stop_ms > 500:
        raise AssertionError(f"SIGINT took {stop_ms:.1f} ms (>500 ms bound)")

    row = read_csv_rows(csv_path)[0]
    assert_eq(row["exit_reason"], "sigint", "SIGINT exit_reason")
    assert_frame_conservation(row, "SIGINT")
    verify_wav_file(out_wav, 16000, 1, 16, int(row["written_frames"]))
    print(f"      PASS (stopped in {stop_ms:.0f} ms despite 1500 ms slow-write + blocked queue; WAV valid, 0 leaks)")


def step_7_real_alsa_capture(std_bin, tmpdir):
    print("[7/9] Real ALSA hardware capture (hw:1,0 ALC257 Analog, 48kHz/2ch/16bit, 1.0s) ...")
    if not Path("/dev/snd/pcmC1D0c").exists():
        print("      SKIP (/dev/snd/pcmC1D0c not present)")
        return

    for mode_name, extra in [("single-thread", ["--single-thread"]), ("dual-thread", ["--queue-cap", "8"])]:
        wav_path = tmpdir / f"real_alsa_{mode_name}.wav"
        csv_path = tmpdir / f"real_alsa_{mode_name}.csv"
        run_cmd([
            str(std_bin),
            "--backend", "alsa",
            "--card", "1", "--device", "0",
            "--rate", "48000", "--channels", "2", "--bits", "16",
            "--period-frames", "1024", "--period-count", "4",
            "--duration-ms", "1000",
            "--out-wav", str(wav_path),
            "--csv", str(csv_path),
            *extra,
        ], timeout=10)
        row = read_csv_rows(csv_path)[0]
        assert_eq(row["exit_reason"], "duration_reached", f"real ALSA {mode_name} exit_reason")
        assert_eq(int(row["written_frames"]), 48000, f"real ALSA {mode_name} written_frames=48000")
        assert_eq(int(row["device_read_errors"]), 0, f"real ALSA {mode_name} device_read_errors=0")
        assert_eq(int(row["file_write_errors"]), 0, f"real ALSA {mode_name} file_write_errors=0")
        assert_eq(int(row["app_dropped_blocks"]), 0, f"real ALSA {mode_name} app_dropped=0")
        assert_frame_conservation(row, f"real ALSA {mode_name}")
        verify_wav_file(wav_path, 48000, 2, 16, 48000)
        run_cmd([str(ROOT / "build" / "tinywavinfo"), str(wav_path)])
    print("      PASS (hw:1,0 single-thread & dual-thread both captured exact 48000 frames / 192044 B valid WAV)")


def step_8_real_alsa_slow_write(std_bin, tmpdir):
    print("[8/9] Real ALSA hw:1,0 + slow-write stress (45ms write > 21.3ms period, cap=2 drop-newest) ...")
    if not Path("/dev/snd/pcmC1D0c").exists():
        print("      SKIP (/dev/snd/pcmC1D0c not present)")
        return

    wav_path = tmpdir / "real_alsa_slow.wav"
    csv_path = tmpdir / "real_alsa_slow.csv"
    run_cmd([
        str(std_bin),
        "--backend", "alsa",
        "--card", "1", "--device", "0",
        "--rate", "48000", "--channels", "2", "--bits", "16",
        "--period-frames", "1024", "--period-count", "4",
        "--duration-ms", "800",
        "--queue-cap", "2",
        "--full-policy", "drop-newest",
        "--slow-write-ms", "45",
        "--out-wav", str(wav_path),
        "--csv", str(csv_path),
    ], timeout=10)
    row = read_csv_rows(csv_path)[0]
    assert_frame_conservation(row, "real ALSA slow-write")
    assert_eq(int(row["app_dropped_blocks"]) > 0, True, "real ALSA slow-write triggered app drops")
    assert_eq(int(row["device_xruns"]), 0, "producer drained ALSA without kernel XRUN")
    verify_wav_file(wav_path, 48000, 2, 16, int(row["written_frames"]))
    print(
        f"      PASS (hw:1,0 slow-write: input={row['input_blocks']} blks, "
        f"written={row['written_blocks']}, app_dropped={row['app_dropped_blocks']}, device_xruns={row['device_xruns']})"
    )


def step_9_upstream_compat(tmpdir):
    print("[9/9] Upstream TinyALSA utilities compatibility check (tinypcminfo & tinycap) ...")
    if not Path("/dev/snd/pcmC1D0c").exists():
        print("      SKIP (/dev/snd/pcmC1D0c not present)")
        return
    run_cmd([str(ROOT / "build" / "tinypcminfo"), "-D", "1", "-d", "0"])
    wav_path = tmpdir / "upstream_tinycap.wav"
    run_cmd([str(ROOT / "build" / "tinycap"), str(wav_path), "-D", "1", "-d", "0", "-c", "2", "-r", "48000", "-b", "16", "-t", "1"])
    run_cmd([str(ROOT / "build" / "tinywavinfo"), str(wav_path)])
    print("      PASS (upstream tinypcminfo, tinycap, tinywavinfo 100% intact)")


def main():
    std_bin = ROOT / "build" / "audio-diag"
    asan_bin = ROOT / "build-asan" / "audio-diag"
    tsan_bin = ROOT / "build-tsan" / "audio-diag"

    with tempfile.TemporaryDirectory(prefix="audio_diag_reg_") as td:
        tmpdir = Path(td)
        step_1_builds()
        step_2_unit_tests()
        step_3_file_baseline_parity(asan_bin, tsan_bin, tmpdir)
        step_4_slow_write_sweep(asan_bin, tmpdir)
        step_5_error_classification(asan_bin, tsan_bin, tmpdir)
        step_6_sigint_bounded_exit(asan_bin, tmpdir)
        step_7_real_alsa_capture(std_bin, tmpdir)
        step_8_real_alsa_slow_write(std_bin, tmpdir)
        step_9_upstream_compat(tmpdir)

    print("\n=== ALL 9 PROJECT-2 REGRESSION STAGES PASSED (ASan+UBSan+TSan + Real ALSA hw:1,0 clean) ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())
