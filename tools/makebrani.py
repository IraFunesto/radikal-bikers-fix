"""Build whole soundtrack files from the extracted pieces, in the order the game's
sound scripts (68020 ROM tables) play them.
usage: makebrani.py <musica dir>
Writes <musica>\\brano_<name>.wav (48 kHz stereo) and <musica>\\brani.txt
(one line per piece: file, piece id, start frame, frames - 48 kHz frames)."""
import os, sys, wave
import numpy as np
from scipy.signal import resample

SRC_RATE, OUT_RATE = 20833, 48000
SMOOTH = SRC_RATE * 6 // 1000            # take the waveform jump out over 6 ms at each join

LOOPS = {"gara_diavola": 0, "gara_margherita": 0, "menu": 1, "selezione": 1}   # FFF4 jumps
SONGS = [  # name, pieces (from the ROM scripts)
    ("gara_diavola", [0x39, 0x32, 0x33, 0x32, 0x34, 0x35, 0x36, 0x37, 0x38, 0x37, 0x38, 0x3C, 0x3D, 0x3F, 0x44,
                      0x43, 0x44, 0x45, 0x42, 0x51, 0x52, 0x51, 0x53, 0x3E, 0x3D, 0x40, 0x48, 0x46, 0x49, 0x3A,
                      0x54, 0x3B, 0x47, 0x55, 0x52, 0x51, 0x53, 0x4A, 0x4B, 0x4C, 0x4D, 0x4E, 0x4F, 0x50, 0x48,
                      0x46, 0x49, 0x3A, 0x41]),
    ("gara_margherita", [0xB2, 0xB3, 0xB4, 0xAA, 0xAB, 0xAC, 0xAD, 0xAE, 0xAF, 0xB0, 0xB1, 0xB2, 0xB6, 0xB6,
                         0xB7, 0xB8, 0xAC, 0xAD, 0xAE, 0xAF, 0xB3, 0xB4, 0xB5, 0xB6, 0xB6, 0xB6, 0xB7, 0xB8]),
    ("menu", [0x39, 0x32, 0x33, 0x32, 0x34]),
    ("selezione", [0x39, 0x35, 0x36, 0x37, 0x38]),
    ("titoli", [0xBE, 0xB9, 0xBB, 0xB9, 0xBB, 0xB9, 0xBA, 0xBE, 0xBD, 0xBD, 0xBD, 0xBC, 0xBF]),
    ("finale", [0x32, 0x33, 0x33, 0x32, 0x33, 0x34, 0x35, 0x36, 0x56, 0x45, 0x42, 0x51, 0x52, 0x53, 0x41]),
    ("breve", [0xB2, 0xB7, 0xB6, 0xB2, 0xB3, 0xB4, 0xB5]),
]

def load(d, pid):
    w = wave.open(os.path.join(d, "snd_%02X.wav" % pid))
    assert w.getframerate() == SRC_RATE and w.getsampwidth() == 2
    a = np.frombuffer(w.readframes(w.getnframes()), np.int16).reshape(-1, w.getnchannels())
    if a.shape[1] == 1: a = np.repeat(a, 2, 1)
    nz = np.nonzero(np.any(a != 0, axis=1))[0]
    return a[nz[0]:nz[-1] + 1].astype(np.float64)       # same trim as the player

def build(d, ids, fix=None):
    raw = [load(d, pid).copy() for pid in ids]
    parts, starts, pos = [], [], 0
    for p in raw:
        p = p.copy()
        if parts:                                     # smooth the join
            step = parts[-1][-1] - p[0]
            n = min(SMOOTH, len(p))
            p[:n] += step[None, :] * (np.arange(n, 0, -1) / SMOOTH)[:, None]
        starts.append(pos); parts.append(p); pos += len(p)
    return np.concatenate(parts), starts

def main(d):
    index = []
    for name, ids in SONGS:
        song, starts = build(d, ids)
        outn = int(round(len(song) * OUT_RATE / SRC_RATE))
        out = resample(song, outn, axis=0)
        out = np.clip(np.round(out), -32768, 32767).astype(np.int16)
        fn = "brano_%s.wav" % name
        w = wave.open(os.path.join(d, fn), "wb"); w.setnchannels(2); w.setsampwidth(2); w.setframerate(OUT_RATE)
        w.writeframes(out.tobytes()); w.close()
        cut = [int(round(s * OUT_RATE / SRC_RATE)) for s in starts] + [outn]
        for k, pid in enumerate(ids):
            index.append("%s %02X %d %d" % (fn, pid, cut[k], cut[k + 1] - cut[k]))
        if name in LOOPS: index.append("loop %s %d" % (fn, LOOPS[name]))
        print("%-18s %3d pieces  %6.1f s" % (name, len(ids), outn / OUT_RATE))
    with open(os.path.join(d, "brani.txt"), "w") as f:
        f.write("# file  pezzo  inizio  durata   (frame a 48000 Hz) - generato da makebrani.py\n")
        f.write("# file  piece  start   length   (48000 Hz frames) - made by makebrani.py; 'loop <file> <n>' = loop point\n")
        f.write("\n".join(index) + "\n")

if __name__ == "__main__": main(sys.argv[1])
