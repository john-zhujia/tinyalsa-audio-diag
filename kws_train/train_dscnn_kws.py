#!/usr/bin/env python3
"""Train DS-CNN Keyword Spotting (KWS) on Google Speech Commands v2,
export FP32 ONNX, perform Static INT8 (QDQ) quantization, evaluate both
models on the official test split, and save C-parity verification vectors.

Designed to run on a Google Colab T4/L4 GPU in ~3-5 minutes.
Feature extraction matches audio_diag/kws_mel.c algorithmically to < 1e-4:
  - 16000 Hz mono float32 in [-1.0, 1.0] (16000 samples = 1.0 s)
  - N_FFT = 512 (32 ms), HOP_LEN = 320 (20 ms) -> 49 frames, no center padding
  - Periodic Hann window: 0.5 * (1 - cos(2*pi*n/512))
  - Unnormalized |rfft|^2 power spectrum (257 bins)
  - 40-bin HTK Mel filterbank (20 Hz .. 7600 Hz)
  - log(mel + 1e-6), input shape [1, 1, 49, 40]
"""

import inspect
import json
import math
import os
import random
import struct
import time
from pathlib import Path

import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F
from torch.utils.data import DataLoader, Dataset
import torchaudio

# Official MLPerf Tiny / Speech Commands v2 12-class taxonomy
KEYWORDS = ["yes", "no", "up", "down", "left", "right", "on", "off", "stop", "go"]
LABELS = ["silence", "unknown"] + KEYWORDS
LABEL_TO_IDX = {name: i for i, name in enumerate(LABELS)}

SAMPLE_RATE = 16000
NUM_SAMPLES = 16000
N_FFT = 512
HOP_LEN = 320
N_FRAMES = (NUM_SAMPLES - N_FFT) // HOP_LEN + 1  # 49
N_BINS = N_FFT // 2 + 1                          # 257
N_MELS = 40
F_MIN = 20.0
F_MAX = 7600.0
LOG_EPS = 1e-6


def set_seed(seed: int = 42) -> None:
    random.seed(seed)
    np.random.seed(seed)
    torch.manual_seed(seed)
    torch.cuda.manual_seed_all(seed)


def hz_to_mel_htk(hz: float) -> float:
    return 2595.0 * math.log10(1.0 + hz / 700.0)


def mel_to_hz_htk(mel: float) -> float:
    return 700.0 * (10.0 ** (mel / 2595.0) - 1.0)


def build_mel_filterbank_np() -> np.ndarray:
    """Builds exact [40, 257] HTK triangular Mel filterbank matching kws_mel.c."""
    mel_min = hz_to_mel_htk(F_MIN)
    mel_max = hz_to_mel_htk(F_MAX)
    mel_pts = np.linspace(mel_min, mel_max, N_MELS + 2, dtype=np.float64)
    hz_pts = np.array([mel_to_hz_htk(m) for m in mel_pts], dtype=np.float64)
    bin_freqs = np.arange(N_BINS, dtype=np.float64) * (float(SAMPLE_RATE) / float(N_FFT))

    fb = np.zeros((N_MELS, N_BINS), dtype=np.float32)
    for m in range(N_MELS):
        f_left, f_center, f_right = hz_pts[m], hz_pts[m + 1], hz_pts[m + 2]
        for k in range(N_BINS):
            f = bin_freqs[k]
            if f_left <= f <= f_center and f_center > f_left:
                fb[m, k] = float((f - f_left) / (f_center - f_left))
            elif f_center < f <= f_right and f_right > f_center:
                fb[m, k] = float((f_right - f) / (f_right - f_center))
    return fb


def build_hann_window_np() -> np.ndarray:
    n = np.arange(N_FFT, dtype=np.float64)
    return (0.5 * (1.0 - np.cos(2.0 * math.pi * n / float(N_FFT)))).astype(np.float32)


class LogMelExtractor(nn.Module):
    """GPU/CPU vectorized exact replica of audio_diag/kws_mel.c."""

    def __init__(self):
        super().__init__()
        self.register_buffer("window", torch.from_numpy(build_hann_window_np()))
        self.register_buffer("mel_fb", torch.from_numpy(build_mel_filterbank_np()).t())  # [257, 40]

    @torch.no_grad()
    def forward(self, wav: torch.Tensor) -> torch.Tensor:
        # wav: [B, 16000] float32 -> [B, 1, 49, 40]
        frames = wav.unfold(dimension=1, size=N_FFT, step=HOP_LEN)  # [B, 49, 512]
        windowed = frames * self.window
        spec = torch.fft.rfft(windowed, n=N_FFT, dim=-1)           # [B, 49, 257] complex
        power = spec.real.square() + spec.imag.square()            # [B, 49, 257]
        mel = torch.matmul(power, self.mel_fb)                     # [B, 49, 40]
        log_mel = torch.log(mel + LOG_EPS)
        return log_mel.unsqueeze(1)


class DepthwiseSeparableConv(nn.Module):
    def __init__(self, channels: int, stride: int = 1):
        super().__init__()
        self.dw = nn.Conv2d(channels, channels, kernel_size=3, stride=stride,
                            padding=1, groups=channels, bias=False)
        self.dw_bn = nn.BatchNorm2d(channels)
        self.pw = nn.Conv2d(channels, channels, kernel_size=1, bias=False)
        self.pw_bn = nn.BatchNorm2d(channels)
        self.relu1 = nn.ReLU(inplace=True)
        self.relu2 = nn.ReLU(inplace=True)

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        x = self.relu1(self.dw_bn(self.dw(x)))
        x = self.relu2(self.pw_bn(self.pw(x)))
        return x


class DSCNN(nn.Module):
    """Compact ARM Hello-Edge style DS-CNN (~60K params, FP32 ~240 KB, INT8 ~75 KB)."""

    def __init__(self, num_classes: int = len(LABELS), channels: int = 96):
        super().__init__()
        # Bake input normalization into the model so C frontend needs zero extra mean/std constants
        self.in_bn = nn.BatchNorm2d(1)
        self.stem = nn.Sequential(
            nn.Conv2d(1, channels, kernel_size=(10, 4), stride=(2, 2), padding=(5, 1), bias=False),
            nn.BatchNorm2d(channels),
            nn.ReLU(inplace=True),
        )
        self.blocks = nn.Sequential(
            DepthwiseSeparableConv(channels, stride=1),
            DepthwiseSeparableConv(channels, stride=1),
            DepthwiseSeparableConv(channels, stride=1),
            DepthwiseSeparableConv(channels, stride=1),
        )
        self.pool = nn.AdaptiveAvgPool2d((1, 1))
        self.dropout = nn.Dropout(p=0.2)
        self.fc = nn.Linear(channels, num_classes)

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        x = self.in_bn(x)
        x = self.stem(x)
        x = self.blocks(x)
        x = self.pool(x)
        x = torch.flatten(x, 1)
        x = self.dropout(x)
        return self.fc(x)


def load_wav_16k_int16(path: Path) -> np.ndarray:
    """Fast pure-stdlib WAV reader (16-bit PCM -> exact 16000 int16 samples)."""
    import wave
    with wave.open(str(path), "rb") as wf:
        assert wf.getnchannels() == 1 and wf.getsampwidth() == 2 and wf.getframerate() == SAMPLE_RATE
        raw = wf.readframes(wf.getnframes())
    arr = np.frombuffer(raw, dtype=np.int16)
    if len(arr) >= NUM_SAMPLES:
        return arr[:NUM_SAMPLES].copy()
    out = np.zeros(NUM_SAMPLES, dtype=np.int16)
    out[: len(arr)] = arr
    return out


def prepare_speech_commands(data_root: Path):
    """Downloads Speech Commands v2 and loads balanced train/val/test into RAM (int16)."""
    print(f"[data] Downloading / verifying Speech Commands v2 in {data_root} ...", flush=True)
    data_root.mkdir(parents=True, exist_ok=True)
    _ = torchaudio.datasets.SPEECHCOMMANDS(str(data_root), download=True)

    sc_dir = data_root / "SpeechCommands" / "speech_commands_v0.02"
    val_set = set((sc_dir / "validation_list.txt").read_text().splitlines())
    test_set = set((sc_dir / "testing_list.txt").read_text().splitlines())

    # Load background noise clips for silence class & train augmentation
    bg_dir = sc_dir / "_background_noise_"
    bg_clips = []
    for wav_p in sorted(bg_dir.glob("*.wav")):
        import wave
        with wave.open(str(wav_p), "rb") as wf:
            raw = wf.readframes(wf.getnframes())
        bg_clips.append(np.frombuffer(raw, dtype=np.int16).copy())
    print(f"[data] Loaded {len(bg_clips)} background noise tracks", flush=True)

    splits = {"train": [], "val": [], "test": []}
    unknown_pool = {"train": [], "val": [], "test": []}

    for word_dir in sorted(sc_dir.iterdir()):
        if not word_dir.is_dir() or word_dir.name.startswith("_"):
            continue
        word = word_dir.name
        is_kw = word in LABEL_TO_IDX
        label_idx = LABEL_TO_IDX[word] if is_kw else LABEL_TO_IDX["unknown"]

        for wav_p in sorted(word_dir.glob("*.wav")):
            rel = f"{word}/{wav_p.name}"
            if rel in val_set:
                sp = "val"
            elif rel in test_set:
                sp = "test"
            else:
                sp = "train"
            if is_kw:
                splits[sp].append((wav_p, label_idx, rel))
            else:
                unknown_pool[sp].append((wav_p, label_idx, rel))

    # Balance unknown & silence proportionally to average keyword count (~10% each, MLPerf standard)
    rng = random.Random(42)
    for sp, unk_ratio, sil_count in [("train", 0.14, 3400), ("val", 0.12, 400), ("test", 0.12, 400)]:
        kw_count = len(splits[sp])
        target_unk = min(len(unknown_pool[sp]), int(kw_count * unk_ratio))
        rng.shuffle(unknown_pool[sp])
        splits[sp].extend(unknown_pool[sp][:target_unk])

    def build_arrays(sp: str, sil_count: int):
        items = splits[sp]
        total = len(items) + sil_count
        wavs = np.zeros((total, NUM_SAMPLES), dtype=np.int16)
        labels = np.zeros(total, dtype=np.int64)
        rels = []
        for idx, (wav_p, lbl, rel) in enumerate(items):
            wavs[idx] = load_wav_16k_int16(wav_p)
            labels[idx] = lbl
            rels.append(rel)
        # Synthesize silence samples from real background noise + low-level silence
        srng = np.random.default_rng(100 + hash(sp) % 1000)
        for j in range(sil_count):
            out_i = len(items) + j
            if j % 5 == 0:
                wavs[out_i] = 0
            else:
                clip = bg_clips[int(srng.integers(0, len(bg_clips)))]
                start = int(srng.integers(0, max(1, len(clip) - NUM_SAMPLES)))
                seg = clip[start : start + NUM_SAMPLES].astype(np.float32)
                gain = float(srng.uniform(0.02, 0.25))
                wavs[out_i] = np.clip(seg * gain, -32768, 32767).astype(np.int16)
            labels[out_i] = LABEL_TO_IDX["silence"]
            rels.append(f"_silence_/{sp}_{j:04d}.pcm")
        return wavs, labels, rels

    t0 = time.time()
    train_x, train_y, _ = build_arrays("train", 3400)
    val_x, val_y, _ = build_arrays("val", 400)
    test_x, test_y, test_rels = build_arrays("test", 400)
    print(
        f"[data] Cached in RAM in {time.time() - t0:.1f}s: "
        f"train={len(train_y)}, val={len(val_y)}, test={len(test_y)}",
        flush=True,
    )
    return (train_x, train_y), (val_x, val_y), (test_x, test_y, test_rels), bg_clips


class SpeechCommandsRAMDataset(Dataset):
    def __init__(self, wavs: np.ndarray, labels: np.ndarray, bg_clips=None, augment: bool = False):
        self.wavs = wavs
        self.labels = labels
        self.bg_clips = bg_clips or []
        self.augment = augment

    def __len__(self) -> int:
        return len(self.labels)

    def __getitem__(self, idx: int):
        w = self.wavs[idx].astype(np.float32) / 32768.0
        lbl = int(self.labels[idx])

        if self.augment:
            # 1. Random time shift +/- 100 ms (1600 samples)
            shift = random.randint(-1600, 1600)
            if shift > 0:
                w = np.pad(w[:-shift], (shift, 0))
            elif shift < 0:
                w = np.pad(w[-shift:], (0, -shift))
            # 2. Random background noise mixing (p=0.65)
            if self.bg_clips and lbl != LABEL_TO_IDX["silence"] and random.random() < 0.65:
                clip = self.bg_clips[random.randrange(len(self.bg_clips))]
                start = random.randint(0, max(0, len(clip) - NUM_SAMPLES))
                noise = clip[start : start + NUM_SAMPLES].astype(np.float32) / 32768.0
                snr_gain = random.uniform(0.02, 0.15)
                w = np.clip(w + noise * snr_gain, -1.0, 1.0)
            # 3. Mild random gain
            w = np.clip(w * random.uniform(0.85, 1.15), -1.0, 1.0)

        return torch.from_numpy(w), lbl


def apply_spec_augment(mel: torch.Tensor) -> torch.Tensor:
    # mel: [B, 1, 49, 40]
    b, _, t_dim, f_dim = mel.shape
    out = mel.clone()
    for i in range(b):
        if random.random() < 0.5:
            tw = random.randint(1, 6)
            t0 = random.randint(0, t_dim - tw)
            out[i, :, t0 : t0 + tw, :] = 0.0
        if random.random() < 0.5:
            fw = random.randint(1, 6)
            f0 = random.randint(0, f_dim - fw)
            out[i, :, :, f0 : f0 + fw] = 0.0
    return out


def eval_torch(model: nn.Module, extractor: LogMelExtractor, loader: DataLoader, device: torch.device) -> float:
    model.eval()
    correct = 0
    total = 0
    with torch.no_grad():
        for wav, lbl in loader:
            wav = wav.to(device, non_blocking=True)
            lbl = lbl.to(device, non_blocking=True)
            feat = extractor(wav)
            logits = model(feat)
            preds = logits.argmax(dim=1)
            correct += int((preds == lbl).sum().item())
            total += int(lbl.numel())
    return correct / max(1, total)


def eval_onnx_model(onnx_path: Path, feats_np: np.ndarray, labels_np: np.ndarray):
    import onnxruntime as ort

    sess_opts = ort.SessionOptions()
    sess_opts.intra_op_num_threads = 4
    sess_opts.inter_op_num_threads = 1
    sess = ort.InferenceSession(str(onnx_path), sess_options=sess_opts, providers=["CPUExecutionProvider"])
    in_name = sess.get_inputs()[0].name

    # Batch accuracy evaluation
    correct = 0
    per_class_ok = [0] * len(LABELS)
    per_class_tot = [0] * len(LABELS)
    bs = 128
    for i in range(0, len(labels_np), bs):
        batch_x = feats_np[i : i + bs]
        logits = sess.run(None, {in_name: batch_x})[0]
        preds = logits.argmax(axis=1)
        gt = labels_np[i : i + bs]
        correct += int((preds == gt).sum())
        for p, g in zip(preds, gt):
            per_class_tot[int(g)] += 1
            if int(p) == int(g):
                per_class_ok[int(g)] += 1

    # Single-sample latency benchmark (warmup 20 + 200 runs)
    sample = feats_np[0:1]
    for _ in range(20):
        sess.run(None, {in_name: sample})
    times_ms = []
    for _ in range(200):
        t0 = time.perf_counter()
        sess.run(None, {in_name: sample})
        times_ms.append((time.perf_counter() - t0) * 1000.0)
    times_ms.sort()

    per_class_acc = {
        LABELS[i]: round(per_class_ok[i] / max(1, per_class_tot[i]), 4)
        for i in range(len(LABELS))
    }
    return {
        "test_accuracy": round(correct / max(1, len(labels_np)), 4),
        "correct": correct,
        "total": int(len(labels_np)),
        "size_bytes": onnx_path.stat().st_size,
        "size_kb": round(onnx_path.stat().st_size / 1024.0, 2),
        "colab_cpu_avg_ms": round(sum(times_ms) / len(times_ms), 3),
        "colab_cpu_p95_ms": round(times_ms[int(0.95 * len(times_ms))], 3),
        "per_class_accuracy": per_class_acc,
    }


def main():
    set_seed(42)
    out_dir = Path("/content/kws_out")
    out_dir.mkdir(parents=True, exist_ok=True)
    vec_dir = out_dir / "test_vectors"
    vec_dir.mkdir(parents=True, exist_ok=True)

    device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
    print(f"[env] torch={torch.__version__}, device={device}, gpu={torch.cuda.get_device_name(0) if torch.cuda.is_available() else 'none'}", flush=True)

    (train_x, train_y), (val_x, val_y), (test_x, test_y, test_rels), bg_clips = prepare_speech_commands(Path("/content/data"))

    train_loader = DataLoader(
        SpeechCommandsRAMDataset(train_x, train_y, bg_clips=bg_clips, augment=True),
        batch_size=256, shuffle=True, num_workers=2, pin_memory=True,
    )
    val_loader = DataLoader(
        SpeechCommandsRAMDataset(val_x, val_y, augment=False),
        batch_size=256, shuffle=False, num_workers=2, pin_memory=True,
    )
    test_loader = DataLoader(
        SpeechCommandsRAMDataset(test_x, test_y, augment=False),
        batch_size=256, shuffle=False, num_workers=2, pin_memory=True,
    )

    extractor = LogMelExtractor().to(device)
    model = DSCNN(num_classes=len(LABELS), channels=96).to(device)
    param_count = sum(p.numel() for p in model.parameters())
    print(f"[model] DS-CNN(channels=96, classes={len(LABELS)}): {param_count:,} params", flush=True)

    epochs = 25
    optimizer = torch.optim.AdamW(model.parameters(), lr=3e-3, weight_decay=1e-4)
    scheduler = torch.optim.lr_scheduler.CosineAnnealingLR(optimizer, T_max=epochs, eta_min=1e-5)

    best_val_acc = 0.0
    best_state = None
    t_train_start = time.time()

    for ep in range(1, epochs + 1):
        model.train()
        running_loss = 0.0
        n_batches = 0
        for wav, lbl in train_loader:
            wav = wav.to(device, non_blocking=True)
            lbl = lbl.to(device, non_blocking=True)
            feat = apply_spec_augment(extractor(wav))

            optimizer.zero_grad(set_to_none=True)
            logits = model(feat)
            loss = F.cross_entropy(logits, lbl, label_smoothing=0.05)
            loss.backward()
            optimizer.step()

            running_loss += float(loss.item())
            n_batches += 1

        scheduler.step()
        val_acc = eval_torch(model, extractor, val_loader, device)
        if val_acc > best_val_acc:
            best_val_acc = val_acc
            best_state = {k: v.detach().cpu().clone() for k, v in model.state_dict().items()}
        if ep == 1 or ep % 5 == 0 or ep == epochs:
            print(
                f"[epoch {ep:02d}/{epochs}] loss={running_loss / max(1, n_batches):.4f} "
                f"val_acc={val_acc * 100:.2f}% (best={best_val_acc * 100:.2f}%) "
                f"elapsed={time.time() - t_train_start:.1f}s",
                flush=True,
            )

    train_secs = round(time.time() - t_train_start, 2)
    model.load_state_dict(best_state)
    model.eval()
    torch_test_acc = eval_torch(model, extractor, test_loader, device)
    print(f"[eval] PyTorch best checkpoint test_acc={torch_test_acc * 100:.2f}% (trained in {train_secs}s)", flush=True)

    # Export FP32 ONNX (opset 13 for widest ORT / QDQ compatibility, single-file weights)
    model_cpu = model.to("cpu").eval()
    fp32_path = out_dir / "kws_dscnn_fp32.onnx"
    dummy = torch.randn(1, 1, N_FRAMES, N_MELS, dtype=torch.float32)
    export_kwargs = dict(
        input_names=["log_mel"],
        output_names=["logits"],
        dynamic_axes={"log_mel": {0: "batch"}, "logits": {0: "batch"}},
        opset_version=13,
        do_constant_folding=True,
    )
    if "dynamo" in inspect.signature(torch.onnx.export).parameters:
        export_kwargs["dynamo"] = False
    torch.onnx.export(model_cpu, dummy, str(fp32_path), **export_kwargs)
    print(f"[export] Saved FP32 ONNX: {fp32_path} ({fp32_path.stat().st_size / 1024:.2f} KB)", flush=True)

    # Precompute exact val/test Log-Mel tensors on CPU for ONNX calibration & evaluation
    extractor_cpu = LogMelExtractor()
    with torch.no_grad():
        val_feats = extractor_cpu(torch.from_numpy(val_x.astype(np.float32) / 32768.0)).numpy()
        test_feats = extractor_cpu(torch.from_numpy(test_x.astype(np.float32) / 32768.0)).numpy()

    # Static INT8 Quantization (QDQ format, per-channel weights, calibrated on 500 stratified val clips)
    from onnxruntime.quantization import (
        CalibrationDataReader,
        CalibrationMethod,
        QuantFormat,
        QuantType,
        quantize_static,
    )
    from onnxruntime.quantization.shape_inference import quant_pre_process

    prep_path = out_dir / "kws_dscnn_prep.onnx"
    int8_path = out_dir / "kws_dscnn_int8.onnx"
    quant_pre_process(str(fp32_path), str(prep_path), skip_symbolic_shape=False)

    # Pick 500 stratified validation samples across all 12 classes
    calib_indices = []
    for c in range(len(LABELS)):
        cls_idx = np.where(val_y == c)[0]
        calib_indices.extend(cls_idx[:42].tolist())
    calib_feats = val_feats[calib_indices]

    class CalibReader(CalibrationDataReader):
        def __init__(self, feats):
            self.iter = iter([{"log_mel": feats[i : i + 1]} for i in range(len(feats))])

        def get_next(self):
            return next(self.iter, None)

    quantize_static(
        model_input=str(prep_path),
        model_output=str(int8_path),
        calibration_data_reader=CalibReader(calib_feats),
        quant_format=QuantFormat.QDQ,
        activation_type=QuantType.QUInt8,
        weight_type=QuantType.QInt8,
        per_channel=True,
        calibrate_method=CalibrationMethod.MinMax,
    )
    prep_path.unlink(missing_ok=True)
    print(f"[quant] Saved Static INT8 (QDQ) ONNX: {int8_path} ({int8_path.stat().st_size / 1024:.2f} KB)", flush=True)

    # Evaluate FP32 vs INT8 ONNX on the full official test split
    fp32_metrics = eval_onnx_model(fp32_path, test_feats, test_y)
    int8_metrics = eval_onnx_model(int8_path, test_feats, test_y)
    print(
        f"[bench] FP32: acc={fp32_metrics['test_accuracy']*100:.2f}%, size={fp32_metrics['size_kb']} KB | "
        f"INT8: acc={int8_metrics['test_accuracy']*100:.2f}%, size={int8_metrics['size_kb']} KB",
        flush=True,
    )

    # Export 4 real correctly-classified test clips (yes, stop, go, silence) for C parity unit test
    import onnxruntime as ort
    sess_fp32 = ort.InferenceSession(str(fp32_path), providers=["CPUExecutionProvider"])
    sess_int8 = ort.InferenceSession(str(int8_path), providers=["CPUExecutionProvider"])
    parity_cases = []
    for target_word in ["yes", "stop", "go", "silence"]:
        t_idx = LABEL_TO_IDX[target_word]
        candidates = np.where(test_y == t_idx)[0]
        chosen = None
        for ci in candidates:
            x_in = test_feats[ci : ci + 1]
            lf = sess_fp32.run(None, {"log_mel": x_in})[0][0]
            li = sess_int8.run(None, {"log_mel": x_in})[0][0]
            if int(np.argmax(lf)) == t_idx and int(np.argmax(li)) == t_idx:
                chosen = (ci, x_in[0, 0], lf, li)
                break
        if chosen is not None:
            ci, feat_2d, lf, li = chosen
            pcm_name = f"clip_{target_word}.pcm"
            (vec_dir / pcm_name).write_bytes(test_x[ci].tobytes())
            # Also save float32 feature dump for exact element-wise C parity check
            feat_name = f"clip_{target_word}.mel.bin"
            (vec_dir / feat_name).write_bytes(feat_2d.astype(np.float32).tobytes())
            parity_cases.append({
                "label": target_word,
                "label_idx": t_idx,
                "source_rel": test_rels[ci],
                "pcm_file": pcm_name,
                "mel_file": feat_name,
                "fp32_logits": [round(float(v), 5) for v in lf],
                "int8_logits": [round(float(v), 5) for v in li],
                "fp32_pred": int(np.argmax(lf)),
                "int8_pred": int(np.argmax(li)),
            })

    (vec_dir / "parity_vectors.json").write_text(json.dumps(parity_cases, indent=2))

    summary = {
        "model_arch": "DS-CNN (channels=96, 4x DepthwiseSeparableConv2d, input BatchNorm2d)",
        "dataset": "Google Speech Commands v0.02 (official validation/testing splits)",
        "labels": LABELS,
        "feature_spec": {
            "sample_rate": SAMPLE_RATE,
            "num_samples": NUM_SAMPLES,
            "n_fft": N_FFT,
            "hop_len": HOP_LEN,
            "n_frames": N_FRAMES,
            "n_mels": N_MELS,
            "f_min": F_MIN,
            "f_max": F_MAX,
            "window": "hann_periodic",
            "mel_scale": "htk",
            "log_eps": LOG_EPS,
        },
        "params": param_count,
        "epochs": epochs,
        "train_seconds": train_secs,
        "gpu": torch.cuda.get_device_name(0) if torch.cuda.is_available() else "cpu",
        "best_val_accuracy": round(best_val_acc, 4),
        "torch_fp32_test_accuracy": round(torch_test_acc, 4),
        "onnx_fp32": fp32_metrics,
        "onnx_int8": int8_metrics,
        "size_reduction_ratio": round(fp32_metrics["size_bytes"] / max(1, int8_metrics["size_bytes"]), 2),
        "accuracy_delta_pp": round((int8_metrics["test_accuracy"] - fp32_metrics["test_accuracy"]) * 100.0, 2),
    }
    (out_dir / "kws_metrics.json").write_text(json.dumps(summary, indent=2))
    print("[done] All artifacts saved to /content/kws_out", flush=True)


if __name__ == "__main__":
    main()
