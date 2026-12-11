"""Within-watch audio/IMU alignment: cross-correlate IMU jerk with the audio onset envelope.
python xcorr_check.py <session_folder> [t0 t1 ...pairs of window bounds in seconds] [--plot out.png]"""
import sys, glob, os, wave
import numpy as np, pandas as pd

folder = sys.argv[1]
args = [a for a in sys.argv[2:] if not a.startswith("--")]
plot = sys.argv[sys.argv.index("--plot") + 1] if "--plot" in sys.argv else None
if plot in args: args.remove(plot)
wins = [(float(args[i]), float(args[i + 1])) for i in range(0, len(args), 2)] or [(0, 1e9)]
imu = pd.read_csv(glob.glob(os.path.join(folder, "*_imu.csv"))[0])
with wave.open(glob.glob(os.path.join(folder, "*_audio.wav"))[0]) as w:
    sr = w.getframerate(); x = np.frombuffer(w.readframes(w.getnframes()), "<i2").astype(float) / 32768

fs = 1000  # common 1 kHz grid on the watch clock
t_imu = imu.t_us.values / 1e6
mag = np.sqrt(imu.ax_g**2 + imu.ay_g**2 + imu.az_g**2).values
gyr = np.sqrt(imu.gx_dps**2 + imu.gy_dps**2 + imu.gz_dps**2).values / 200
T = min(t_imu[-1], len(x) / sr)
grid = np.arange(0, T, 1 / fs)
jerk = np.abs(np.gradient(np.interp(grid, t_imu, mag)))
hop = sr // fs
env = np.abs(x[: len(grid) * hop]).reshape(-1, hop).max(1)
onset = np.maximum(np.diff(env, prepend=env[0]), 0)

def xc(a, b, maxlag):
    a = (a - a.mean()) / (a.std() + 1e-12); b = (b - b.mean()) / (b.std() + 1e-12)
    lags = np.arange(-maxlag, maxlag + 1)
    c = [np.mean(a[max(0, -l): len(a) - max(0, l)] * b[max(0, l): len(b) - max(0, -l)]) for l in lags]
    return lags, np.array(c)

for t0, t1 in wins:
    i0, i1 = int(max(0, t0) * fs), int(min(T, t1) * fs)
    lags, c = xc(jerk[i0:i1], onset[i0:i1], 300)
    k = np.argmax(c)
    print(f"window {t0:6.1f}-{min(T,t1):6.1f} s: best lag audio-vs-IMU = {lags[k]:+d} ms  (corr {c[k]:.2f}, "
          f"2nd best {np.sort(c)[-30]:.2f})")

if plot:
    import matplotlib; matplotlib.use("Agg"); import matplotlib.pyplot as plt
    fig, ax = plt.subplots(len(wins), 1, figsize=(12, 3.2 * len(wins)))
    ax = np.atleast_1d(ax)
    for a, (t0, t1) in zip(ax, wins):
        m = (grid >= t0) & (grid <= t1)
        a.plot(grid[m], jerk[m] / jerk[m].max(), lw=0.8, label="IMU jerk |d|acc|/dt|")
        a.plot(grid[m], -env[m] / env[m].max(), lw=0.8, label="audio envelope (flipped)")
        a.set_xlabel("watch time (s)"); a.legend(loc="lower right", fontsize=8)
    fig.tight_layout(); fig.savefig(plot, dpi=110); print("plot ->", plot)
