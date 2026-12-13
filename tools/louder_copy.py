"""Make louder copies of the watch audio, for listening only.

  python louder_copy.py <folder> [--out OUT_DIR] [--target -20]

<folder> can be one session folder (P001_S01_L), a participant folder (P001) or the whole BIWATCH
folder: every *_audio.wav below it is copied. The copies go to OUT_DIR (default: "<folder>_listen"
next to <folder>) as *_audio_listen.wav. The original files are never changed.

Why the originals sound quiet: the watch records with headroom, so that claps and loud sounds close
to the wrist are not clipped. Speech a metre away then sits around -30 dBFS, well below the level of
music or phone recordings (which use automatic gain control). That is the right way to record a
dataset, but it is tiring to listen to.

What this script does, per file:
  1. Measures the level in 50 ms frames. Frames more than 15 dB above the background are "sound"
     (speech, claps, clatter); their median level is the typical sound level.
  2. Raises the whole file so that this typical level reaches --target dBFS (default -20),
     by at most +30 dB and never below +0 dB.
  3. Rounds off the few peaks that would now go over full scale (claps, knocks) with a soft
     limiter instead of clipping them.

Use the copies to listen, e.g. to the spoken START/STOP labels. Use the original files for any
analysis: the copies have a different gain per file and limited peaks.
Needs only numpy. Works on long recordings (reads the file in blocks).
"""
import argparse, os, sys, wave
import numpy as np

FRAME_S = 0.05
BLOCK = 16000 * 60          # samples per block (1 min at 16 kHz)
KNEE = 0.5                  # limiter starts at -6 dBFS
CEIL = 0.98                 # output never exceeds -0.2 dBFS


def open_pcm(path):
    """(int16 memmap, sample rate). Reads the 44-byte header the watch writes; if a session was cut
    short (header data size still 0), the data length is taken from the file size."""
    with open(path, "rb") as f:
        h = f.read(44)
    if len(h) == 44 and h[:4] == b"RIFF" and h[8:16] == b"WAVEfmt " and h[36:40] == b"data":
        ch = int.from_bytes(h[22:24], "little")
        sr = int.from_bytes(h[24:28], "little")
        bits = int.from_bytes(h[34:36], "little")
        if ch == 1 and bits == 16:
            n = (os.path.getsize(path) - 44) // 2
            if n <= 0:
                return np.zeros(0, np.int16), sr
            return np.memmap(path, dtype="<i2", mode="r", offset=44, shape=(n,)), sr
    with wave.open(path) as w:                     # any other mono 16-bit WAV
        if w.getnchannels() != 1 or w.getsampwidth() != 2:
            raise ValueError("expected a mono 16-bit WAV")
        return np.frombuffer(w.readframes(w.getnframes()), dtype="<i2"), w.getframerate()


def frame_levels_db(x, sr):
    f = int(sr * FRAME_S)
    out = []
    for s in range(0, len(x), BLOCK - BLOCK % f):
        b = np.asarray(x[s:s + BLOCK - BLOCK % f], dtype=np.float64) / 32768
        m = len(b) // f
        if m:
            b = b[:m * f].reshape(m, f)
            b = b - b.mean(axis=1, keepdims=True)
            out.append(10 * np.log10((b ** 2).mean(axis=1) + 1e-12))
    return np.concatenate(out) if out else np.zeros(0)


def limit(y):
    a = np.abs(y)
    over = a > KNEE
    a[over] = KNEE + (CEIL - KNEE) * np.tanh((a[over] - KNEE) / (CEIL - KNEE))
    return np.sign(y) * a


def louder(src, dst, target_db):
    x, sr = open_pcm(src)
    if len(x) < sr * FRAME_S:
        print(f"  {os.path.basename(src)}: empty, skipped")
        return
    lv = frame_levels_db(x, sr)
    noise = np.percentile(lv, 10)
    sound = lv[lv > noise + 15]
    ref = np.median(sound) if len(sound) >= max(5, 0.002 * len(lv)) else np.percentile(lv, 99)
    gain_db = float(np.clip(target_db - ref, 0, 30))
    g = 10 ** (gain_db / 20)
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    n_lim = 0
    with wave.open(dst, "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(sr)
        for s in range(0, len(x), BLOCK):
            y = np.asarray(x[s:s + BLOCK], dtype=np.float64) / 32768 * g
            n_lim += int((np.abs(y) > KNEE).sum())
            w.writeframes((limit(y) * 32767).round().astype("<i2").tobytes())
    print(f"  {os.path.basename(src)}: {len(x) / sr / 60:.1f} min, background {noise:.0f} dBFS, "
          f"typical sound {ref:.0f} dBFS -> +{gain_db:.0f} dB "
          f"({100 * n_lim / len(x):.3f}% of samples softened) -> {dst}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("folder")
    ap.add_argument("--out", help='output folder (default: "<folder>_listen" next to <folder>)')
    ap.add_argument("--target", type=float, default=-20, help="typical sound level after the boost, dBFS")
    a = ap.parse_args()
    root = os.path.abspath(a.folder)
    out = os.path.abspath(a.out) if a.out else root.rstrip("\\/") + "_listen"
    wavs = []
    for d, _, files in os.walk(root):
        wavs += [os.path.join(d, f) for f in sorted(files) if f.endswith("_audio.wav")]
    if not wavs:
        sys.exit(f"no *_audio.wav files under {root}")
    print(f"{len(wavs)} file(s); copies go to {out}")
    for src in wavs:
        rel = os.path.relpath(src, root)
        dst = os.path.join(out, rel[:-len(".wav")] + "_listen.wav")
        try:
            louder(src, dst, a.target)
        except Exception as e:
            print(f"  {rel}: skipped ({e})")


if __name__ == "__main__":
    main()
