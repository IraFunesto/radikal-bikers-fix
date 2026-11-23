"""Turn the YouTube recording of the Diavola race music into brano_gara_diavola.wav + its lines in brani.txt.
usage: ytbuild.py <recording.wav> <musica dir>"""
import numpy as np, sys, os, wave
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import makebrani as mb
from scipy.signal import resample_poly, butter, sosfilt
rec, M = sys.argv[1], sys.argv[2]
ids = mb.SONGS[0][1]
song, starts = mb.build(M, ids, "")
w = wave.open(rec); assert w.getframerate() == 48000 and w.getsampwidth() == 2
yt = np.frombuffer(w.readframes(w.getnframes()), np.int16).reshape(-1, w.getnchannels()).astype(float)
if yt.shape[1] == 1: yt = np.repeat(yt, 2, 1)
o8 = resample_poly(song.mean(1), 8000, 20833); y8 = resample_poly(yt.mean(1), 1, 6)
sos = butter(4, [150, 3500], btype='band', fs=8000, output='sos'); ob, yb = sosfilt(sos, o8), sosfilt(sos, y8)
t = np.array(starts) / 20833 * 1000                        # ms, our piece starts
guess = t + (-21.8 + 0.0023 * t)
pos, rr = [], []
for k in range(len(ids)):
    s = int(t[k] * 8); g = int(guess[k] * 8); q = ob[s:s + 4000]
    lo = max(0, g - 800); seg = yb[lo:g + 800 + len(q)]
    cc = np.correlate(seg, q, 'valid'); e = np.sqrt(np.convolve(seg ** 2, np.ones(len(q)), 'valid') * (q * q).sum()) + 1
    r = cc / e; j = r.argmax(); pos.append((lo + j) / 8); rr.append(r[j])
pos, rr = np.array(pos), np.array(rr)
good = rr >= 0.35
off = pos - t
off[~good] = np.interp(t[~good], t[good], off[good])          # unsure ones: from the neighbours
pos = t + off
start0 = pos[0]
end41 = pos[-1] + (song.shape[0] - starts[-1]) / 20833 * 1000 * 1.0023
a, b = int(round(start0 * 48)), int(round(end41 * 48))
out = yt[a:b]
# same loudness as the built soundtrack
ours48 = resample_poly(song, 48000, 20833, axis=0)
g = np.sqrt((ours48 ** 2).mean()) / np.sqrt((out ** 2).mean())
peak = np.abs(out).max() * g
if peak > 32767: g *= 32767 / peak
out = np.clip(np.round(out * g), -32768, 32767).astype(np.int16)
fn = "brano_gara_diavola.wav"
ww = wave.open(os.path.join(M, fn), "wb"); ww.setnchannels(2); ww.setsampwidth(2); ww.setframerate(48000)
ww.writeframes(out.tobytes()); ww.close()
cut = [int(round((p - start0) * 48)) for p in pos] + [len(out)]
lines = ["%s %02X %d %d" % (fn, pid, cut[k], cut[k + 1] - cut[k]) for k, pid in enumerate(ids)] + ["loop %s 0" % fn]
bt = os.path.join(M, "brani.txt")
old = [l for l in open(bt).read().splitlines() if fn not in l]
head = [l for l in old if l.startswith("#")]; rest = [l for l in old if not l.startswith("#")]
open(bt, "w").write("\n".join(head + lines + rest) + "\n")
print("guadagno / gain %.2f, %d pezzi / pieces, %.2f s (from %.3f to %.3f s of the recording), %d unsure positions interpolated"
      % (g, len(ids), len(out) / 48000, start0 / 1000, end41 / 1000, (~good).sum()))
