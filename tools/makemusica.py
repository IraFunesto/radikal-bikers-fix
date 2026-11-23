"""Build the 'musica' folder from the extracted sounds.
usage: makemusica.py <extract dir> <output musica dir>
Keeps pieces of at least 0.3 s that ended by themselves (looping sounds hit the
30 s limit and are skipped). The player only uses a file when the game plays
that id on channel 0 (the music channel), so extra files are harmless."""
import os, re, sys, shutil
src, dst = sys.argv[1], sys.argv[2]
os.makedirs(dst, exist_ok=True)
kept = []
for line in open(os.path.join(src, "index.txt")):
    m = re.match(r"([0-9A-F]{2}) (\d+) ms(.*)", line.strip())
    if not m: continue
    sid, ms, rest = m.group(1), int(m.group(2)), m.group(3)
    if ms < 300 or "max length" in rest: continue
    shutil.copy(os.path.join(src, "snd_%s.wav" % sid), os.path.join(dst, "snd_%s.wav" % sid))
    kept.append((sid, ms))
print("tenuti / kept", len(kept), "frammenti / pieces")
with open(os.path.join(dst, "LEGGIMI - README.txt"), "w", encoding="utf-8") as f:
    f.write("Musica di Radikal Bikers riprodotta dal DSOUND.dll invece che dal processore sonoro emulato.\n\n"
            "snd_XX.wav = frammento numero XX (esadecimale). La musica del gioco e' una catena di frammenti\n"
            "sul canale 0: il DLL li attacca senza giunture, indipendentemente dagli scatti del gioco.\n\n"
            "Si possono sostituire con versioni migliori (WAV PCM 8 o 16 bit, mono o stereo, qualsiasi\n"
            "frequenza): conta solo che ogni frammento abbia la stessa durata dell'originale, altrimenti\n"
            "le giunzioni non coincidono. Il silenzio iniziale e finale viene tolto automaticamente.\n\n"
            "Per tornare alla musica originale: radikalb_fix.ini, sezione [Audio], ExternalMusic=0\n"
            "(oppure rinominare questa cartella).\n\n"
            "brano_*.wav + brani.txt = colonne sonore intere (vedi makebrani.py).\n\n"
            "----------------------------------------------------------------------\n\n"
            "Radikal Bikers music played by DSOUND.dll instead of the emulated sound CPU.\n\n"
            "snd_XX.wav = piece number XX (hexadecimal). The game's music is a chain of pieces on\n"
            "channel 0: the DLL joins them seamlessly, regardless of the game's hitches.\n\n"
            "They can be replaced with better versions (PCM WAV 8 or 16 bit, mono or stereo, any\n"
            "sample rate): each piece must only keep the original length, otherwise the joins do\n"
            "not line up. Leading and trailing silence is removed automatically.\n\n"
            "To go back to the original music: radikalb_fix.ini, section [Audio], ExternalMusic=0\n"
            "(or rename this folder).\n\n"
            "brano_*.wav + brani.txt = whole soundtracks (see makebrani.py).\n\n"
            "Frammenti (durata) / Pieces (length):\n")
    for sid, ms in kept: f.write("  snd_%s.wav  %d ms\n" % (sid, ms))
