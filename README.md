# Radikal Bikers Fix

Correzioni e miglioramenti per la versione PC di **Radikal Bikers** (Gaelco, 1998), il `radikalb.exe` che emula la scheda arcade.
È tutto in un unico file, `DSOUND.dll`, da copiare nella cartella del gioco: l'eseguibile non viene modificato.

*English summary at the bottom.*

## Cosa fa

**Video**
- Qualsiasi risoluzione e rapporto d'aspetto (16:9, 21:9, 32:9…) senza stiramenti: l'immagine viene allargata, non deformata.
- Rapporto d'aspetto a scelta con bande nere (per esempio 21:9 su uno schermo 1920×1080).
- Schermo intero, finestra o finestra senza bordi, sul monitor che scegli.

**Launcher e controlli**
- Nuovo launcher al posto della vecchia finestra di configurazione.
- Tasti della tastiera e pulsanti del joypad rimappabili per ogni comando.
- Joypad moderni: XInput (Xbox e compatibili) e joystick di Windows (DualSense, DualShock 4 e altri). Manubrio analogico con la levetta sinistra.

**Gioco a due (link tra cabinati)**
- Emula il collegamento seriale tra due cabinati, come in sala giochi.
- **Online / LAN:** un PC ospita (Cabinato 1) e l'altro si unisce con l'indirizzo dell'host (Cabinato 2). Funziona anche con una VPN tipo Radmin. Testato a 60 fps con 36 ms di ping.
- **Stesso PC:** due copie del gioco, ognuna con il suo schermo, rapporto d'aspetto e joypad. Il numero del cabinato viene assegnato in automatico in base all'ordine di avvio.

**Audio**
- Audio continuo: niente interruzioni quando il gioco ha piccoli rallentamenti.
- Musica esterna: la musica viene suonata dal DLL da file WAV invece che dal processore sonoro emulato, senza scatti tra un pezzo e l'altro. Ogni colonna sonora può essere un unico file e può essere sostituita con una registrazione migliore.
- Volume della musica regolabile dal launcher.

## Requisiti

- La versione PC di Radikal Bikers (`radikalb.exe`). **I file del gioco non sono inclusi.**
- Windows 10 o 11.
- Consigliato: [dgVoodoo 2](https://dege.freeweb.hu/dgVoodoo2/) versione 2.87.6 o successiva. Le versioni più vecchie si bloccano con alcuni programmi di registrazione video (per esempio Action!).
- Per estrarre la musica: [Python 3](https://www.python.org/) con `numpy` e `scipy` (`pip install numpy scipy`).

## Installazione

1. Scarica `DSOUND.dll` dalla pagina [Releases](../../releases) (oppure compilalo, vedi sotto).
2. Copialo nella cartella del gioco, accanto a `radikalb.exe`.
3. Avvia il gioco: si apre il nuovo launcher. Le impostazioni vengono salvate in `radikalb_fix.ini`.

### Musica esterna (facoltativa ma consigliata)

La musica non è inclusa: si estrae dal proprio gioco con lo script apposito.

```
python tools\estrai_musica.py "C:\percorso\del\gioco"
```

Il gioco parte muto, suona ogni suono da solo e il DLL lo salva. Ci vogliono circa 20-30 minuti, poi il gioco viene chiuso e viene creata la cartella `musica` con:
- `snd_XX.wav`: i singoli frammenti musicali;
- `brano_*.wav` e `brani.txt`: le colonne sonore intere, nell'ordine in cui le suona il gioco (preso dalle tabelle della ROM).

Finché il gioco segue la sequenza del brano, il file viene suonato di seguito, senza giunzioni. Ai cambi di scena (fine gara, menu, pausa) il DLL segue i comandi del gioco.

**Sostituire un brano con una registrazione.** `tools/ytbuild.py` allinea una registrazione WAV a 48 kHz del brano della gara di Diavola ("I'm the Pizza Man") ai pezzi del gioco e scrive `brano_gara_diavola.wav` e le sue righe in `brani.txt`:

```
python tools\ytbuild.py registrazione.wav "C:\percorso\del\gioco\musica"
```

## Gioco online

1. Entrambi i PC devono avere **la stessa versione** di `DSOUND.dll`.
2. Nel launcher, sezione collegamento:
   - chi ospita sceglie **Ospita la partita (Cabinato 1)**;
   - l'altro sceglie **Unisciti a un host (Cabinato 2)** e scrive l'indirizzo dell'host.
3. La porta predefinita è la UDP 27500. In rete locale o con una VPN (per esempio Radmin VPN) non serve aprire porte sul router.

## Opzioni in `radikalb_fix.ini`

| Sezione | Chiave | Significato |
|---|---|---|
| `[Audio]` | `Stream=1` | audio continuo (0 = comportamento originale) |
| `[Audio]` | `ExternalMusic=1` | musica dalla cartella `musica` (0 = musica originale) |
| `[Audio]` | `WholeTracks=1` | usa le colonne sonore intere `brano_*.wav` (0 = solo i frammenti) |
| `[Audio]` | `MusicVolume=100` | volume della musica in percento, da 0 a 200 |
| `[Link]` | `Id` | 0 = spento, 1 o 2 = numero di questo cabinato |
| `[Link]` | `Mode` | `udp` (altro PC) oppure `local` (altra copia sullo stesso PC) |
| `[Link]` | `Port`, `Peer` | porta UDP e indirizzo dell'altro PC |
| `[Link]` | `MaxLead` | quanti fotogrammi un cabinato può essere avanti all'altro (6 in rete, 2 in locale) |

Il resto si imposta dal launcher.

## Compilare

Serve [MinGW-w64](https://www.mingw-w64.org/) a 32 bit (`i686-w64-mingw32-gcc` nel PATH):

```
build.bat
```

`src/dsound_proxy.c` include gli altri file (`input_launcher.c`, `link.c`, `music.c`), quindi si compila un solo file.

## Come funziona, in breve

- `dsound_proxy.c`: proxy di `DSOUND.dll`. Al caricamento corregge la proiezione 3D per il rapporto d'aspetto, la distanza di visuale, il cielo e l'audio. Inoltra a `dsound.dll` di sistema.
- `input_launcher.c`: launcher, rimappatura dei comandi, joypad, finestre e monitor.
- `link.c`: emulazione del chip seriale Gaelco. Le letture del chip nella ROM 68020 vengono deviate verso piccole routine, e il DLL scambia i byte tramite memoria condivisa (stesso PC) o UDP (rete). La sincronizzazione dei fotogrammi passa fuori banda, con un margine di anticipo, per restare a 60 fps anche con il ping.
- `music.c`: lettore musicale esterno. Intercetta i comandi musicali che il 68020 manda al processore sonoro, lascia al processore sonoro gli effetti e suona la musica da file con un proprio buffer DirectSound.

## Avvertenze

Progetto amatoriale, non ufficiale e non collegato a Gaelco. Non contiene file del gioco, ROM o musica. Usalo solo con una copia del gioco che possiedi.

---

## English summary

Unofficial fixes for the PC version of **Radikal Bikers** (Gaelco, 1998), packed in a single `DSOUND.dll` that you drop next to `radikalb.exe`:

- correct aspect ratio at any resolution, with optional black bars, and monitor/borderless choice;
- new launcher, remappable controls, modern gamepads with analog steering;
- two-cabinet link: online/LAN (host/join over UDP, works over VPNs) or two copies on the same PC with separate screens and pads;
- continuous audio streaming and an external music player that plays whole soundtracks from WAV files (`tools/estrai_musica.py` extracts them from your own copy of the game).

No game files, ROMs or music are included. Build with `build.bat` (32-bit MinGW-w64).
