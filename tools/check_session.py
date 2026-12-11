"""Check one recorded session folder (one watch) and report whether the data are usable.

  python check_session.py <session_folder> [--plot out.png]

Reports
  * IMU   : rows, slot coverage at 100 Hz, gaps, timing jitter, effective rate
  * Audio : duration, zero-filled gaps, clipping, sample rate measured against the watch clock
  * Claps : sharp spikes found in the IMU and in the audio, matched to each other.
            Since audio and IMU share the watch clock, matched claps should line up
            within a few tens of ms -- this is the within-watch sync check.
"""
import argparse, glob, json, os, sys, wave
import numpy as np
import pandas as pd


def load(folder):
    f = lambda suffix: glob.glob(os.path.join(folder, f"*_{suffix}"))[0]
    meta = json.load(open(f("meta.json")))
    imu = pd.read_csv(f("imu.csv"))
    try:
        ev = pd.read_csv(f("events.csv"))
    except Exception as e:  # e.g. power cut while the file was being updated
        print(f"!! events.csv unreadable ({type(e).__name__}); using the nominal 16 kHz clock")
        ev = pd.DataFrame(columns=["t_us", "audio_sample", "event", "detail"])
    with wave.open(f("audio.wav")) as w:
        sr = w.getframerate()
        audio = np.frombuffer(w.readframes(w.getnframes()), dtype="<i2").astype(np.float32) / 32768
    return meta, imu, ev, audio, sr


def audio_clock(ev, sr):
    """Fit audio_sample = a + b * t_us from the 1 s anchors (watch clock)."""
    an = ev[ev.event == "anchor"]
    if len(an) < 3:
        return None
    t, s = an.t_us.values.astype(float), an.audio_sample.values.astype(float)
    b, a = np.polyfit(t, s, 1)
    res = s - (a + b * t)
    return a, b, res


def peaks(x, thr, min_gap):
    """Indices of local maxima above thr, at least min_gap apart (greedy, strongest first)."""
    idx = np.where(x > thr)[0]
    out = []
    for i in idx[np.argsort(-x[idx])]:
        if all(abs(i - j) >= min_gap for j in out):
            out.append(i)
    return sorted(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("folder")
    ap.add_argument("--plot")
    a = ap.parse_args()
    meta, imu, ev, audio, sr = load(a.folder)
    ok = True
    print(f"== {meta['session']}  wrist={meta['wrist']}  storage={meta['storage']}  complete={meta['complete']}  "
          f"stop={meta['stop_reason']}  fw={meta['firmware']}")

    # ---------------- IMU
    n, t = imu.n.values, imu.t_us.values / 1e6
    slots = n[-1] + 1
    dn = np.diff(n)
    dt = np.diff(imu.t_us.values) / 1e3
    rate = (len(imu) - 1) / (t[-1] - t[0])
    print(f"IMU   rows {len(imu)}  span {t[-1]-t[0]:.2f} s  rate {rate:.3f} Hz  slots {slots}  coverage "
          f"{100*len(imu)/slots:.2f}%  gaps {int((dn>1).sum())} (max {dn.max()-1} missing)")
    print(f"      read interval ms: median {np.median(dt):.2f}  p1 {np.percentile(dt,1):.2f}  p99 {np.percentile(dt,99):.2f}  "
          f"max {dt.max():.2f}   slot-time error vs n*10ms: p99 {np.percentile(np.abs(imu.t_us.values/1e3 - n*10 - (imu.t_us.values[0]/1e3)),99):.2f} ms")
    mag = np.sqrt(imu.ax_g**2 + imu.ay_g**2 + imu.az_g**2).values
    print(f"      |acc| median {np.median(mag):.3f} g (1.0 at rest)  max {mag.max():.2f} g  "
          f"gyro max {np.abs(imu[['gx_dps','gy_dps','gz_dps']].values).max():.0f} dps")
    if abs(rate - 100) > 0.5 or len(imu) / slots < 0.99:
        ok = False
        print("      !! IMU rate/coverage out of spec")

    # ---------------- audio
    dur_a = len(audio) / sr
    clip = float((np.abs(audio) > 0.995).mean() * 100)
    print(f"AUDIO {sr} Hz  {dur_a:.2f} s  (IMU span {t[-1]:.2f} s, diff {dur_a - t[-1]:+.2f} s)  "
          f"zero-filled {meta['audio'].get('zero_filled_samples', 0)} samples  clipped {clip:.3f}% of samples  "
          f"rms {20*np.log10(np.sqrt(np.mean(audio**2))+1e-9):.1f} dBFS")
    fit = audio_clock(ev, sr)
    if fit:
        a0, b, res = fit
        print(f"      audio rate vs watch clock: {b*1e6:.3f} Hz ({(b*1e6/sr-1)*1e6:+.0f} ppm)  "
              f"audio sample at t=0: {a0:+.0f} ({a0/sr*1e3:+.1f} ms)  anchor residual max {np.abs(res).max():.0f} samples")
    else:
        print("      (too few anchors for a clock fit)")
    drops = ev[ev.event == "audio_drop"]
    if len(drops):
        ok = False
        print(f"      !! {len(drops)} audio drop events")
    marks = ev[ev.event == "mark"]
    if len(marks):
        print(f"MARKS {len(marks)} at t = " + ", ".join(f"{x/1e6:.1f}s" for x in marks.t_us.values[:20]))

    # ---------------- claps: IMU jerk spikes vs audio transients
    jerk = np.abs(np.diff(mag, prepend=mag[0]))
    ip = peaks(jerk, max(0.8, np.percentile(jerk, 99.9) * 0.5), 20)          # >= 200 ms apart
    hop = sr // 200                                                          # 5 ms envelope
    env = np.abs(audio[: len(audio) // hop * hop]).reshape(-1, hop).max(1)
    onset = np.maximum(env - np.convolve(env, np.ones(20) / 20, mode="same"), 0)  # transient above 100 ms average
    apk = peaks(onset, max(0.15, onset.max() * 0.3), 40)
    if fit:
        a0, b, _ = fit
        a_t = ((np.array(apk) * hop) - a0) / b / 1e6     # audio peak -> watch seconds
    else:
        a_t = np.array(apk) * hop / sr
    i_t = imu.t_us.values[ip] / 1e6 if len(ip) else np.array([])
    print(f"CLAPS IMU spikes {len(i_t)}  audio transients {len(a_t)}")
    pairs = []
    for x in i_t:
        if len(a_t):
            j = np.argmin(np.abs(a_t - x))
            if abs(a_t[j] - x) < 0.15:
                pairs.append((x, a_t[j] - x))
    if pairs:
        d = np.array([p[1] for p in pairs]) * 1e3
        print(f"      matched {len(pairs)}: audio - IMU = median {np.median(d):+.1f} ms, spread (IQR) "
              f"{np.percentile(d,75)-np.percentile(d,25):.1f} ms, range {d.min():+.1f}..{d.max():+.1f} ms")
        for x, dd in pairs[:12]:
            print(f"        t={x:8.3f} s  offset {dd*1e3:+6.1f} ms")
    print("RESULT", "OK" if ok else "CHECK WARNINGS ABOVE")

    if a.plot:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
        fig, ax = plt.subplots(3, 1, figsize=(12, 7), sharex=True)
        ax[0].plot(t, mag, lw=0.6); ax[0].set_ylabel("|acc| g")
        ax[1].plot(t, imu[["gx_dps", "gy_dps", "gz_dps"]].values, lw=0.5); ax[1].set_ylabel("gyro dps")
        ta = np.arange(len(env)) * hop
        ta = (ta - fit[0]) / fit[1] / 1e6 if fit else ta / sr
        ax[2].plot(ta, env, lw=0.5); ax[2].set_ylabel("audio |x|")
        for x in i_t: ax[0].axvline(x, color="r", lw=0.5, alpha=0.6)
        for x in a_t: ax[2].axvline(x, color="r", lw=0.5, alpha=0.6)
        ax[2].set_xlabel("watch time (s)")
        fig.suptitle(meta["session"]); fig.tight_layout(); fig.savefig(a.plot, dpi=110)
        print("plot ->", a.plot)


if __name__ == "__main__":
    main()
