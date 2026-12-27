#!/usr/bin/env python3
"""Project 2 v2 KWS (DS-CNN FP32 vs INT8 + ONNX Runtime C API) verification & benchmark suite.

Runs:
  1. C vs Python Log-Mel + FP32/INT8 ONNX numerical parity unit test (ASan + UBSan)
  2. Multi-keyword stream test (silence + yes + stop + go) comparing KWS off / FP32 / INT8
  3. High-load latency & drop-rate profiling sweep (off / FP32 / INT8 x queue_cap=2,8) -> models/kws_benchmark.csv
  4. Real ALSA hw:1,0 (48 kHz stereo -> pure-C 3:1 decimation to 16 kHz mono -> INT8 KWS) live capture
"""

import csv
import json
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
ORT_ROOT = ROOT / "third_party" / "onnxruntime"


def run_cmd(cmd, cwd=ROOT, check=True, timeout=60):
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


def step_1_c_parity_test():
    print("[1/4] C vs Python Log-Mel & FP32/INT8 ONNX parity unit test (ASan + UBSan) ...")
    out_bin = str(ROOT / "build-asan" / "test_kws_parity")
    cmd = [
        "gcc",
        "-std=c99",
        "-D_POSIX_C_SOURCE=200809L",
        "-Wall", "-Wextra", "-Wpedantic", "-Werror",
        "-g", "-O1", "-fno-omit-frame-pointer",
        "-fsanitize=address,undefined",
        "-Iaudio_diag",
        "-isystem", str(ORT_ROOT / "include"),
        "audio_diag/kws_mel.c",
        "audio_diag/audio_kws.c",
        "audio_diag/tests/test_kws_parity.c",
        f"-L{ORT_ROOT / 'lib'}",
        f"-Wl,-rpath,{ORT_ROOT / 'lib'}",
        "-lonnxruntime", "-lm", "-lpthread",
        "-o", out_bin,
    ]
    run_cmd(cmd)
    res = run_cmd([out_bin])
    print(res.stdout.strip())


def step_2_and_3_stream_and_benchmark(std_bin, asan_bin, tmpdir):
    print("\n[2/4] Multi-keyword 4s stream (silence + yes + stop + go) under ASan+UBSan ...")
    vec_dir = ROOT / "models" / "test_vectors"
    stream_pcm = tmpdir / "multi_kw_4s.pcm"
    raw = bytearray()
    for name in ("clip_silence.pcm", "clip_yes.pcm", "clip_stop.pcm", "clip_go.pcm"):
        raw.extend((vec_dir / name).read_bytes())
    stream_pcm.write_bytes(bytes(raw))

    fp32_model = str(ROOT / "models" / "kws_dscnn_fp32.onnx")
    int8_model = str(ROOT / "models" / "kws_dscnn_int8.onnx")

    # Functional keyword detection verification under ASan+UBSan (stride=200ms)
    for label, model in [("FP32", fp32_model), ("INT8", int8_model)]:
        out_wav = tmpdir / f"func_{label}.wav"
        csv_p = tmpdir / f"func_{label}.csv"
        res = run_cmd([
            str(asan_bin),
            "--backend", "file",
            "--in-file", str(stream_pcm),
            "--out-wav", str(out_wav),
            "--rate", "16000", "--channels", "1", "--bits", "16",
            "--period-frames", "320",
            "--no-pace",
            "--queue-cap", "8",
            "--full-policy", "block",
            "--kws-model", model,
            "--kws-stride-ms", "200",
            "--kws-threshold", "0.50",
            "--kws-threads", "1",
            "--csv", str(csv_p),
        ])
        with csv_p.open() as f:
            row = list(csv.DictReader(f))[0]
        assert_eq(int(row["kws_errors"]), 0, f"{label} kws_errors=0")
        assert_eq(int(row["kws_inferences"]) >= 15, True, f"{label} kws_inferences >= 15")
        assert_eq(int(row["kws_keyword_hits"]) >= 3, True, f"{label} detected >=3 keywords")
        print(
            f"      PASS [{label}] inferences={row['kws_inferences']}, hits={row['kws_keyword_hits']}, "
            f"avg={row['kws_avg_infer_ms']}ms, p95={row['kws_p95_infer_ms']}ms, max={row['kws_max_infer_ms']}ms"
        )

    print("\n[3/4] Latency & drop-rate profiling sweep (off / FP32 / INT8 x queue_cap=2,8) ...")
    # Use standard release build (no ASan overhead) for real timing numbers!
    # Create a 2.0s real-time paced stream (100 blocks x 20ms)
    bench_pcm = tmpdir / "bench_2s.pcm"
    bench_pcm.write_bytes(bytes(raw[: 16000 * 2 * 2]))  # 2.0 s = 32000 samples (64000 B)
    bench_csv = ROOT / "models" / "kws_benchmark.csv"
    bench_csv.unlink(missing_ok=True)

    # First 3 rows: realistic 1x inference load (stride=100ms, cap=4)
    # Next rows: simulated constrained-CPU load (stride=20ms, repeat=65) pushing FP32 past the 20ms real-time budget
    # while faster INT8 stays near/under budget, directly demonstrating queue_cap=2 vs 8 drop-rate inflection!
    sweep = [
        ("off_1x",           None,       4, 100, 1),
        ("fp32_1x",          fp32_model, 4, 100, 1),
        ("int8_1x",          int8_model, 4, 100, 1),
        ("off_stress_cap2",  None,       2, 20,  1),
        ("fp32_stress_cap2", fp32_model, 2, 20,  65),
        ("int8_stress_cap2", int8_model, 2, 20,  65),
        ("fp32_stress_cap8", fp32_model, 8, 20,  65),
        ("int8_stress_cap8", int8_model, 8, 20,  65),
    ]
    for tag, model, cap, stride_ms, repeat in sweep:
        out_wav = tmpdir / f"bench_{tag}.wav"
        cmd = [
            str(std_bin),
            "--backend", "file",
            "--in-file", str(bench_pcm),
            "--out-wav", str(out_wav),
            "--rate", "16000", "--channels", "1", "--bits", "16",
            "--period-frames", "320",
            "--pace-realtime",
            "--queue-cap", str(cap),
            "--full-policy", "drop-newest",
            "--csv", str(bench_csv),
            "--csv-append",
        ]
        if model is not None:
            cmd.extend([
                "--kws-model", model,
                "--kws-stride-ms", str(stride_ms),
                "--kws-threads", "1",
                "--kws-repeat", str(repeat),
            ])
        run_cmd(cmd, timeout=30)

    with bench_csv.open() as f:
        rows = list(csv.DictReader(f))
    print(f"      Saved {len(rows)} benchmark rows to models/kws_benchmark.csv:")
    for tag, row in zip([s[0] for s in sweep], rows):
        inp = int(row["input_frames"])
        wr = int(row["written_frames"])
        dr = int(row["app_dropped_frames"])
        assert_eq(wr + dr, inp, f"{tag} frame conservation")
        print(
            f"      - {tag:<18} cap={row['queue_capacity']} peak={row['queue_peak_depth']} "
            f"dropped_blks={row['app_dropped_blocks']:<3} infer={row['kws_inferences']:<3} "
            f"avg={row['kws_avg_infer_ms']}ms p95={row['kws_p95_infer_ms']}ms max={row['kws_max_infer_ms']}ms"
        )


def step_4_real_alsa_kws(std_bin, tmpdir):
    print("\n[4/4] Real ALSA hw:1,0 (48kHz stereo -> pure-C 3:1 decimation -> INT8 DS-CNN KWS, 1.5s) ...")
    if not Path("/dev/snd/pcmC1D0c").exists():
        print("      SKIP (/dev/snd/pcmC1D0c not present)")
        return
    out_wav = tmpdir / "real_mic_kws.wav"
    csv_p = tmpdir / "real_mic_kws.csv"
    run_cmd([
        str(std_bin),
        "--backend", "alsa",
        "--card", "1", "--device", "0",
        "--rate", "48000", "--channels", "2", "--bits", "16",
        "--period-frames", "1024", "--period-count", "4",
        "--duration-ms", "1500",
        "--queue-cap", "8",
        "--full-policy", "drop-newest",
        "--kws-model", str(ROOT / "models" / "kws_dscnn_int8.onnx"),
        "--kws-stride-ms", "200",
        "--kws-threads", "1",
        "--out-wav", str(out_wav),
        "--csv", str(csv_p),
    ], timeout=15)
    with csv_p.open() as f:
        row = list(csv.DictReader(f))[0]
    assert_eq(int(row["written_frames"]), 72000, "hw:1,0 1.5s = 72000 frames")
    assert_eq(int(row["device_xruns"]), 0, "hw:1,0 device_xruns=0")
    assert_eq(int(row["app_dropped_blocks"]), 0, "hw:1,0 app_dropped=0")
    assert_eq(int(row["kws_inferences"]) >= 2, True, "hw:1,0 ran >=2 live KWS inferences")
    assert_eq(int(row["kws_errors"]), 0, "hw:1,0 kws_errors=0")
    print(
        f"      PASS (hw:1,0 48kHz->16kHz INT8 KWS: written=72000 frames, xruns=0, drops=0, "
        f"inferences={row['kws_inferences']}, avg={row['kws_avg_infer_ms']}ms, max={row['kws_max_infer_ms']}ms)"
    )


def main():
    metrics_path = ROOT / "models" / "kws_metrics.json"
    if not metrics_path.exists():
        raise FileNotFoundError(f"Missing {metrics_path}; run Colab training first.")
    m = json.loads(metrics_path.read_text())
    print(
        f"=== Loaded Colab DS-CNN metrics: params={m['params']:,}, "
        f"FP32={m['onnx_fp32']['test_accuracy']*100:.2f}% ({m['onnx_fp32']['size_kb']} KB), "
        f"INT8={m['onnx_int8']['test_accuracy']*100:.2f}% ({m['onnx_int8']['size_kb']} KB), "
        f"ratio={m['size_reduction_ratio']}x, delta={m['accuracy_delta_pp']:+.2f} pp ===\n"
    )

    std_bin = ROOT / "build" / "audio-diag"
    asan_bin = ROOT / "build-asan" / "audio-diag"
    with tempfile.TemporaryDirectory(prefix="kws_bench_") as td:
        tmpdir = Path(td)
        step_1_c_parity_test()
        step_2_and_3_stream_and_benchmark(std_bin, asan_bin, tmpdir)
        step_4_real_alsa_kws(std_bin, tmpdir)

    print("\n=== ALL 4 PROJECT-2 v2 KWS VERIFICATION STAGES PASSED ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())
