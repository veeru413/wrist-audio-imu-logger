"""Align the LEFT and RIGHT watch recordings of one session and write merged files.

  python sync_pair.py <L_session_folder> <R_session_folder> --out <out_folder> [--plot]

How it works
  1. Inside each watch, audio and IMU share the watch clock (1-s anchors in events.csv map
     audio sample index -> watch time).
  2. Both microphones hear the same sounds (the "SYNC NOW" + 3 claps, speech, room noise).
     The audio onset envelopes of L and R are cross-correlated: first coarsely over the whole
     start of the recording, then in short windows along the session. A straight-line fit of
     those offsets gives   t_R = a + b * t_L   (a = start offset, b - 1 = clock drift).
  3. Check: the clap spikes in the L and R IMU must coincide after the mapping.

Outputs (in --out)
  <P_S>_imu_LR_100Hz.csv   t_s (L clock), L_ax..L_gz, R_ax..R_gz on one 100 Hz grid (overlap only)
  <P_S>_audio_L.wav, <P_S>_audio_R.wav   16 kHz, both on the same timeline as the CSV (t_s = 0 at sample 0)
  <P_S>_audio_L_1kHz.wav, <P_S>_audio_R_1kHz.wav   low-pass + 1 kHz (speech unintelligible; for release)
  <P_S>_sync.json          mapping, drift, residuals, checks
"""
import argparse, glob, json, os, wave
import numpy as np
import pandas as pd
from scipy.signal import fftconvolve, resample_poly

FS_ENV = 1000  # Hz, envelope rate used for alignment


def load_watch(folder):
    g = lambda s: glob.glob(os.path.join(folder, f"*_{s}"))[0]
    imu = pd.read_csv(g("imu.csv"))
    meta = json.load(open(g("meta.json")))
    with wave.open(g("audio.wav")) as w:
        sr = w.getframerate()
        x = np.frombuffer(w.readframes(w.getnframes()), "<i2").astype(np.float32) / 32768
    try:
        ev = pd.read_csv(g("events.csv"))
        an = ev[ev.event == "anchor"]
    except Exception:
        an = pd.DataFrame()
    if len(an) >= 3:   # audio_sample = a + b * t_us
        b, a = np.polyfit(an.t_us.values.astype(float), an.audio_sample.values.astype(float), 1)
        clock = ("anchors", a, b)
    else:
        clock = ("nominal", 0.0, sr / 1e6)
    return dict(folder=folder, imu=imu, meta=meta, x=x, sr=sr, clock=clock,
                name=meta.get("session", os.path.basename(folder)))


def audio_time(w, sample_idx):
    _, a, b = w["clock"]
    return (np.asarray(sample_idx, float) - a) / b / 1e6      # watch seconds


def onset_env(w):
    """1 kHz onset envelope on a uniform grid of watch time (s). Returns (t0, env)."""
    hop = w["sr"] // FS_ENV
    x = w["x"][: len(w["x"]) // hop * hop]
    env = np.abs(x).reshape(-1, hop).max(1)
    on = np.maximum(np.diff(env, prepend=env[0]), 0)
    t = audio_time(w, np.arange(len(env)) * hop + hop / 2)
    grid = np.arange(t[0], t[-1], 1 / FS_ENV)
    on = np.interp(grid, t, on)
    on = np.log1p(on / (np.median(on) + 1e-6))          # compress loud claps vs quiet room
    return grid[0], on


def xcorr_lag(a, b, max_lag):
    """Lag (samples) that best aligns b to a: a[n] ~ b[n + lag]."""
    a = (a - a.mean()) / (a.std() + 1e-9)
    b = (b - b.mean()) / (b.std() + 1e-9)
    c = fftconvolve(b, a[::-1], mode="full")            # index k -> lag k - (len(a) - 1)
    lags = np.arange(len(c)) - (len(a) - 1)
    m = np.abs(lags) <= max_lag
    k = np.argmax(np.where(m, c, -np.inf))
    peak = c[k] / len(a)
    second = np.sort(np.where(m & (np.abs(lags - lags[k]) > 50), c, -np.inf))[-1] / len(a)
    return lags[k], peak, second


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("left"); ap.add_argument("right")
    ap.add_argument("--out", required=True)
    ap.add_argument("--max-start-diff", type=float, default=120, help="max seconds between the two START presses")
    ap.add_argument("--plot", action="store_true")
    a = ap.parse_args()
    L, R = load_watch(a.left), load_watch(a.right)
    os.makedirs(a.out, exist_ok=True)
    tag = L["name"][:-2] if L["name"].endswith("_L") else L["name"]
    print(f"L {L['name']}  clock={L['clock'][0]}   R {R['name']}  clock={R['clock'][0]}")

    tl0, el = onset_env(L)
    tr0, er = onset_env(R)
    # ---- coarse: first 4 minutes of each, lags up to --max-start-diff
    n = min(len(el), len(er), int(240 * FS_ENV))
    lag, pk, sec = xcorr_lag(el[:n], er[: n + int(a.max_start_diff * FS_ENV)] if len(er) > n else er[:n],
                             int(a.max_start_diff * FS_ENV))
    off0 = (tr0 - tl0) + lag / FS_ENV        # t_R = t_L + off0
    print(f"coarse offset t_R - t_L = {off0:+.3f} s  (peak {pk:.3f}, next {sec:.3f})")

    # ---- fine: 20 s windows every 30 s, +-100 ms around the coarse offset
    rows = []
    T = min(tl0 + len(el) / FS_ENV, tr0 + len(er) / FS_ENV - off0)
    for ts in np.arange(tl0 + 5, T - 20, 30.0):
        i0 = int((ts - tl0) * FS_ENV); seg_l = el[i0: i0 + 20 * FS_ENV]
        j0 = int((ts + off0 - tr0) * FS_ENV) - 200
        if j0 < 0: continue
        seg_r = er[j0: j0 + 20 * FS_ENV + 400]
        if len(seg_r) < 20 * FS_ENV + 400 or seg_l.std() == 0: continue
        lg, p, s2 = xcorr_lag(seg_l, seg_r, 200)
        off = (tr0 + j0 / FS_ENV) - ts + lg / FS_ENV
        rows.append((ts + 10, off, p, p / max(s2, 1e-6)))
    fine = pd.DataFrame(rows, columns=["t_L", "offset", "peak", "ratio"])
    good = fine[(fine.peak > 0.15) & (fine.ratio > 1.3)]
    if len(good) >= 2 and good.t_L.max() - good.t_L.min() > 120:
        # robust line fit: iteratively drop windows > 15 ms off the line
        use = good.copy()
        for _ in range(5):
            b1, a1 = np.polyfit(use.t_L, use.offset, 1)
            r = use.offset - (a1 + b1 * use.t_L)
            keep = np.abs(r) < max(0.015, 3 * np.median(np.abs(r)))
            if keep.all(): break
            use = use[keep]
        drift, a_off = b1, a1
    elif len(good) >= 1:
        drift, a_off, use = 0.0, float(np.median(good.offset)), good
    else:
        drift, a_off, use = 0.0, off0, good
    res_ms = (use.offset - (a_off + drift * use.t_L)).values * 1e3 if len(use) else np.array([np.nan])
    print(f"fine: {len(good)}/{len(fine)} windows usable, {len(use)} in fit; t_R = t_L + {a_off:+.4f} s "
          f"+ {drift*1e6:+.1f} ppm * t_L ; residual |max| {np.nanmax(np.abs(res_ms)):.1f} ms")
    to_r = lambda t: t + a_off + drift * t     # L watch seconds -> R watch seconds

    # ---- IMU check: jerk spikes on both wrists (claps) must coincide
    def jerk(w):
        t = w["imu"].t_us.values / 1e6
        m = np.sqrt(w["imu"].ax_g**2 + w["imu"].ay_g**2 + w["imu"].az_g**2).values
        return t, np.abs(np.diff(m, prepend=m[0]))
    tl, jl = jerk(L); trr, jr = jerk(R)
    pk_l = tl[np.argsort(-jl)[:40]]
    checks = []
    for t in pk_l:
        m = np.abs(trr - to_r(t)) < 0.1
        if m.any() and jr[m].max() > 0.5 * np.percentile(jr, 99.9):
            checks.append((trr[m][np.argmax(jr[m])] - to_r(t)) * 1e3)
    imu_check = (float(np.median(checks)), len(checks)) if checks else (None, 0)
    print(f"IMU check: {imu_check[1]} big spikes seen on both wrists; median R-L after mapping = "
          f"{imu_check[0] if imu_check[0] is None else round(imu_check[0],1)} ms (IMU sample = 10 ms)")

    # ---- merged 100 Hz IMU on the L clock, overlap only
    from_r = lambda t: (t - a_off) / (1 + drift)   # R watch seconds -> L watch seconds
    t_start = max(tl[0], from_r(trr[0]))
    t_end = min(tl[-1], from_r(trr[-1]))
    grid = np.arange(np.ceil(t_start * 100) / 100, t_end, 0.01)
    cols = ["ax_g", "ay_g", "az_g", "gx_dps", "gy_dps", "gz_dps"]
    out = {"t_s": np.round(grid - grid[0], 2)}
    for c in cols: out["L_" + c] = np.round(np.interp(grid, tl, L["imu"][c].values), 4)
    for c in cols: out["R_" + c] = np.round(np.interp(to_r(grid), trr, R["imu"][c].values), 4)
    csv = os.path.join(a.out, f"{tag}_imu_LR_100Hz.csv")
    pd.DataFrame(out).to_csv(csv, index=False)

    # ---- audio on the same timeline (t_s = 0 at sample 0)
    def write_wav(path, y, sr):
        with wave.open(path, "wb") as w:
            w.setnchannels(1); w.setsampwidth(2); w.setframerate(sr)
            w.writeframes((np.clip(y, -1, 1) * 32767).astype("<i2").tobytes())
    for side, w, tmap in (("L", L, lambda t: t), ("R", R, to_r)):
        sr = w["sr"]
        tt = grid[0] + np.arange(int((grid[-1] - grid[0]) * sr)) / sr          # L-clock time of each output sample
        _, a0, b0 = w["clock"]
        src = a0 + b0 * 1e6 * tmap(tt)                                         # fractional source sample index
        y = np.interp(src, np.arange(len(w["x"])), w["x"])
        write_wav(os.path.join(a.out, f"{tag}_audio_{side}.wav"), y, sr)
        write_wav(os.path.join(a.out, f"{tag}_audio_{side}_1kHz.wav"), resample_poly(y, 1, sr // 1000), 1000)

    info = {"left": L["name"], "right": R["name"], "mapping": "t_R = t_L + offset_s + drift * t_L (watch seconds)",
            "offset_s": a_off, "drift_ppm": drift * 1e6, "coarse_offset_s": off0,
            "fine_windows": int(len(fine)), "fine_used": int(len(use)),
            "residual_ms_max": float(np.nanmax(np.abs(res_ms))), "residual_ms_median": float(np.nanmedian(np.abs(res_ms))),
            "imu_check_median_ms": imu_check[0], "imu_check_n": imu_check[1],
            "clock_L": L["clock"][0], "clock_R": R["clock"][0],
            "merged_start_L_clock_s": float(grid[0]), "merged_duration_s": float(grid[-1] - grid[0])}
    json.dump(info, open(os.path.join(a.out, f"{tag}_sync.json"), "w"), indent=2)
    print(f"wrote {csv} ({len(grid)} rows, {grid[-1]-grid[0]:.1f} s) + audio + sync.json")

    if a.plot and len(fine):
        import matplotlib; matplotlib.use("Agg"); import matplotlib.pyplot as plt
        fig, ax = plt.subplots(figsize=(10, 4))
        ax.plot(fine.t_L, fine.offset * 1e3, "o", alpha=0.4, label="window offsets")
        if len(use): ax.plot(use.t_L, use.offset * 1e3, "o", label="used")
        tt = np.linspace(tl0, T, 50); ax.plot(tt, (a_off + drift * tt) * 1e3, "-", label=f"fit, drift {drift*1e6:+.1f} ppm")
        ax.set_xlabel("L watch time (s)"); ax.set_ylabel("t_R - t_L (ms)"); ax.legend()
        fig.tight_layout(); fig.savefig(os.path.join(a.out, f"{tag}_sync.png"), dpi=110)


if __name__ == "__main__":
    main()
