"""Estrae la musica di Radikal Bikers dal gioco e prepara la cartella 'musica'.

uso:  python estrai_musica.py "<cartella del gioco>"

Avvia il gioco (con il DSOUND.dll di questo progetto gia' installato) in modalita'
estrazione: il processore sonoro emulato suona ogni suono da solo e il DLL salva
snd_XX.wav in <gioco>\\estrazione. Ci vogliono circa 20-30 minuti; il gioco resta
muto e viene chiuso automaticamente alla fine. Poi crea <gioco>\\musica con i frammenti
musicali e i brani interi (makemusica.py + makebrani.py).

Richiede Python 3 con numpy e scipy (pip install numpy scipy)."""
import os, subprocess, sys, time

here = os.path.dirname(os.path.abspath(__file__))
game = os.path.abspath(sys.argv[1])
out = os.path.join(game, "estrazione")
os.makedirs(out, exist_ok=True)
idx = os.path.join(out, "index.txt")
if os.path.exists(idx): os.remove(idx)
env = dict(os.environ, RB_AUTOSTART="1", RB_SNDEXTRACT=out,
           RB_SNDIDS=" ".join("%02X" % i for i in range(256)), RB_SNDMAXSEC="30")
p = subprocess.Popen([os.path.join(game, "radikalb.exe")], cwd=game, env=env)
print("estrazione in corso (circa 20-30 minuti)...")
t0 = time.time()
while time.time() - t0 < 3600:
    time.sleep(10)
    if p.poll() is not None: break
    n = open(idx).read().count("\n") if os.path.exists(idx) else 0
    print("\r  %d / 256 suoni" % n, end="", flush=True)
    if n >= 256: break
if p.poll() is None: p.kill()
print()
musica = os.path.join(game, "musica")
subprocess.check_call([sys.executable, os.path.join(here, "makemusica.py"), out, musica])
subprocess.check_call([sys.executable, os.path.join(here, "makebrani.py"), musica])
print("fatto: cartella", musica)
