"""Match IMU jerk spikes to audio clicks event-by-event inside given windows (same watch).
python match_events.py <session_folder> t0 t1 [t0 t1 ...]"""
import sys, glob, os, wave
import numpy as np, pandas as pd
folder = sys.argv[1]; w = list(map(float, sys.argv[2:]))
imu = pd.read_csv(glob.glob(os.path.join(folder, "*_imu.csv"))[0])
with wave.open(glob.glob(os.path.join(folder, "*_audio.wav"))[0]) as f:
    sr = f.getframerate(); x = np.frombuffer(f.readframes(f.getnframes()), "<i2").astype(float) / 32768
t = imu.t_us.values / 1e6
mag = np.sqrt(imu.ax_g**2 + imu.ay_g**2 + imu.az_g**2).values
jerk = np.abs(np.diff(mag, prepend=mag[0]))
hop = sr // 1000
env = np.abs(x[: len(x) // hop * hop]).reshape(-1, hop).max(1)
onset = np.maximum(np.diff(env, prepend=env[0]), 0); ta = np.arange(len(env)) / 1000.0

def peaks(tt, v, thr_frac, gap):
    idx = np.where(v > thr_frac * v.max())[0]; out = []
    for i in idx[np.argsort(-v[idx])]:
        if all(abs(tt[i] - tt[j]) >= gap for j in out): out.append(i)
    return np.sort(tt[out])
alld = []
for t0, t1 in zip(w[::2], w[1::2]):
    mi = (t >= t0) & (t <= t1); ma = (ta >= t0) & (ta <= t1)
    pi = peaks(t[mi], jerk[mi], 0.3, 0.12); pa = peaks(ta[ma], onset[ma], 0.3, 0.12)
    d = []
    for x_ in pi:
        j = np.argmin(np.abs(pa - x_)) if len(pa) else None
        if j is not None and abs(pa[j] - x_) < 0.06: d.append((pa[j] - x_) * 1e3)
    alld += d
    print(f"{t0:5.1f}-{t1:5.1f}s  IMU spikes {len(pi):2d}  audio clicks {len(pa):2d}  matched {len(d):2d}  "
          f"audio-IMU ms: " + " ".join(f"{v:+.0f}" for v in d))
a = np.array(alld)
print(f"ALL matched {len(a)}: median {np.median(a):+.1f} ms, mean {a.mean():+.1f}, IQR {np.percentile(a,25):+.0f}..{np.percentile(a,75):+.0f}, "
      f"range {a.min():+.0f}..{a.max():+.0f} ms   (IMU sample = 10 ms)")
