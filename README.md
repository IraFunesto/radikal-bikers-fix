# Radikal Bikers Fix

**[Italiano](#italiano) · [English](#english)**

---

<a name="italiano"></a>
## Italiano

Correzioni e miglioramenti per la versione PC di **Radikal Bikers** (Gaelco, 1998), il `radikalb.exe` che emula la scheda arcade.
È tutto in un unico file, `DSOUND.dll`, da copiare nella cartella del gioco. L'eseguibile resta com'è; solo se accetti la proposta dei 4 GB di memoria (vedi [Texture](#texture-in-alta-risoluzione-facoltative)) ne viene cambiato un bit, conservando l'originale.

**[⬇ Scarica l'ultima versione](../../releases/latest)** · **[🛵 Mod: personaggi e scooter della versione PS1 (GameBanana)](https://gamebanana.com/mods/747682/)** · **[🎭 Mod: personaggi di Zero Comico (GameBanana)](https://gamebanana.com/mods/750504)**

### Cosa fa

**Video**
- Qualsiasi risoluzione e rapporto d'aspetto (16:9, 21:9, 32:9…) senza stiramenti: l'immagine viene allargata, non deformata.
- Rapporto d'aspetto a scelta con bande nere (per esempio 21:9 su uno schermo 1920×1080).
- Schermo intero, finestra o finestra senza bordi, sul monitor che scegli.
- Impostazioni per monitor: frequenza, risoluzione e formato vengono ricordati per ogni modello di monitor. Collegando un altro monitor tornano quelli scelti per lui; per uno mai usato, la sua risoluzione e la sua frequenza più alta.
- Renderer nativo Direct3D 11 (predefinito): disegna il gioco al posto dell'emulatore, con le texture HD sulla scheda video e senza cali.
- Antialiasing 2×, 4× o 8×, frequenza dello schermo a scelta e VSync dal launcher.
- **Risoluzione interna** fino a 4× quella dello schermo e **nitidezza** regolabile dal 10 al 100%.
- 60 fps costanti: il limitatore dell'emulatore saltava un fotogramma ogni 250 ms ed è sostituito da uno preciso; su schermi a 60, 120 o 240 Hz con VSync il ritmo lo dà lo schermo stesso.
- Correzioni di immagine: niente righe sui volti dei personaggi, niente giunture tra le texture, le schermate di presentazione (titolo, power-up) mostrate una volta sola al centro, niente pareti o strada che spariscono ai lati, esplosioni senza macchie bianche, la X del logo intera anche in formato largo.
- HUD regolabile: dimensione dal 50 al 150% e posizione del punteggio e del contagiri (originale, angoli dello schermo in alto o in basso, in basso). I punteggi finali si possono mettere ai lati dello schermo o al centro.

**Salvataggi**
- Salva e carica la partita in qualsiasi momento: 3 slot, da un menu in gioco usabile anche col joypad (F1 o R3, riassegnabili). Gli stati restano anche dopo aver chiuso il gioco.

**Piloti e scooter della versione PS1 (mod, facoltativa)**
- Con la [mod da GameBanana](https://gamebanana.com/mods/747682/) installata, nella scelta del pilota si sceglie per Nina, Sofia, Gino e Carlo il modello originale o uno dei 7 piloti della versione PlayStation, e per ognuno lo scooter (originale o uno dei 7 PS1), bauletti compresi. Le animazioni restano quelle arcade. Vedi [come si usa](#piloti-e-scooter-ps1-mod).
- La [mod Zero Comico](https://gamebanana.com/mods/750504) aggiunge 12 personaggi dei tre comici italiani Aldo, Giovanni e Giacomo, con le loro animazioni nella scelta del pilota. I modelli sono stati estratti da Zero Comico, un videogioco italiano per PC del 2001. Comprende anche i piloti e gli scooter PS1.
- Nella scelta della pizza e del pilota il tempo non scade e il TIME non si vede.

**Launcher e controlli**
- Nuovo launcher al posto della vecchia finestra di configurazione, in italiano o in inglese (casella in basso; in automatico segue la lingua di Windows).
- Tasti della tastiera e pulsanti del joypad rimappabili per ogni comando.
- Joypad moderni: XInput (Xbox e compatibili) e joystick di Windows (DualSense, DualShock 4 e altri). Manubrio analogico con la levetta sinistra.
- **Giroscopio** (DualSense, DualSense Edge, DualShock 4): inclinando il joypad si sterza, si alza il manubrio e si impenna, e ci si muove anche nelle schermate di scelta.
- **Volante**: sterzo con corsa regolabile e pedali assegnabili. *Non ancora provato su un volante vero.*
- **Free play**: si gioca senza gettoni, basta Start (casella nel launcher).

**Gioco a due (link tra cabinati)**
- Emula il collegamento seriale tra due cabinati, come in sala giochi.
- **Online / LAN:** un PC ospita (Cabinato 1) e l'altro si unisce con l'indirizzo dell'host (Cabinato 2). Funziona anche con una VPN tipo Radmin. Testato a 60 fps con 36 ms di ping.
- **Stesso PC:** due copie del gioco, ognuna con il suo schermo, rapporto d'aspetto e joypad. Il numero del cabinato viene assegnato in automatico in base all'ordine di avvio.

**Audio**
- Audio continuo: niente interruzioni quando il gioco ha piccoli rallentamenti.
- Musica esterna: la musica viene suonata dal DLL da file WAV invece che dal processore sonoro emulato, senza scatti tra un pezzo e l'altro. Ogni colonna sonora può essere un unico file e può essere sostituita con una registrazione migliore.
- Volume della musica regolabile dal launcher.
- Con la pausa del gioco (P) la musica si ferma subito e riprende dallo stesso punto.
- Texture in alta risoluzione: il DLL estrae le texture del gioco (senza bisogno di giocare) e usa al loro posto quelle rifatte o ingrandite che metti in una cartella.

### Requisiti

- La versione PC di Radikal Bikers (`radikalb.exe`). **I file del gioco non sono inclusi.**
- Windows 10 o 11.
- Consigliato: [dgVoodoo 2](https://dege.freeweb.hu/dgVoodoo2/) versione 2.87.6 o successiva. Le versioni più vecchie si bloccano con alcuni programmi di registrazione video (per esempio Action!). Senza il `D3D8.dll` di dgVoodoo nella cartella del gioco, OBS con "Cattura gioco" fa chiudere il gioco quando parte la registrazione: in quel caso usa "Cattura finestra".

### Installazione

1. Scarica `DSOUND.dll` dalla pagina [Releases](../../releases) (oppure compilalo, vedi sotto).
2. Copialo nella cartella del gioco, accanto a `radikalb.exe`.
3. Avvia il gioco: si apre il nuovo launcher. Le impostazioni vengono salvate in `radikalb_fix.ini`.

#### Musica esterna (facoltativa ma consigliata)

La musica non è inclusa: si estrae dal proprio gioco con il pulsante **Estrai la musica dal gioco...** del launcher (riquadro "Video e audio"). Non serve nessun altro programma.

Il gioco parte in una piccola finestra, senza suoni, e nel titolo mostra l'avanzamento ("Estrazione musica: 120 / 256"). Ci vogliono circa 2 minuti, poi compare un messaggio, il gioco si chiude e viene creata la cartella `musica` con:
- `snd_XX.wav`: i singoli frammenti musicali;
- `brano_*.wav` e `brani.txt`: le colonne sonore intere, nell'ordine in cui le suona il gioco (preso dalle tabelle della ROM).

Riavvia il gioco per giocare con la musica esterna. Se la cartella `musica` c'era già, viene conservata come `musica (vecchia 1)`, `musica (vecchia 2)`… Una volta fatto, il pulsante diventa **Estrai di nuovo la musica...**.

Finché il gioco segue la sequenza del brano, il file viene suonato di seguito, senza giunzioni. Ai cambi di scena (fine gara, menu, pausa) il DLL segue i comandi del gioco.

#### Sostituire un brano con una registrazione migliore

1. Crea la cartella `musica\sostituzioni`.
2. Mettici la registrazione in formato **WAV** (8, 16, 24 o 32 bit) oppure **FLAC**, mono o stereo, qualsiasi frequenza, con il nome del brano che sostituisce (estensione `.wav` o `.flac`):

   | File | Brano |
   |---|---|
   | `gara_diavola.wav` | gare di **Margherita e Diavola** ("I'm the Pizza Man": il gioco usa lo stesso brano per tutte e due) |
   | `gara_capricciosa.wav` | gara di **Capricciosa** |
   | `menu.wav`, `selezione.wav`, `titoli.wav`, `finale.wav`, `breve.wav` | gli altri brani |

3. Avvia il gioco. Il DLL confronta la registrazione con il brano estratto dal gioco: trova dove inizia, misura la sua velocità e dove cade ogni pezzo, la porta allo stesso volume degli altri suoni e la suona al posto dell'originale. Silenzi all'inizio o alla fine e piccole differenze di velocità non sono un problema. Se la registrazione ha le sezioni in un altro ordine o ne manca qualcuna, ogni pezzo viene cercato in tutta la registrazione; quelli che mancano restano del gioco.
4. L'esito è scritto in `musica\sostituzioni\risultato.txt`, per esempio:
   `gara_diavola: OK, 33 pezzi su 49 riconosciuti, inizio 18 ms, velocita' +0.27 %, volume x0.20`.
   Se la registrazione non è dello stesso brano, il file lo dice e resta la musica originale.

Le registrazioni MP3 o M4A vanno prima convertite in WAV o FLAC (per esempio con Audacity: File → Esporta). La cartella `sostituzioni` viene conservata anche se si rifà l'estrazione.

#### Texture in alta risoluzione (facoltative)

Le texture del gioco si possono sostituire con versioni rifatte o ingrandite (per esempio con un programma di upscaling).

1. Nel launcher premi **Estrai le texture dal gioco...**: il gioco parte in una finestra, salva tutte le texture in `texture\estratte` (`textures\dump` con il launcher in inglese) e si chiude. Non serve giocare.
2. I file sono porzioni PNG di 256 × 256 pixel della memoria texture del gioco, con un nome come `0123456789ABCDEF.png`; ogni parte ha i colori con cui il gioco la disegna. Molte texture il gioco le disegna anche con altre tavolozze (la stessa immagine più chiara o più scura, o con altri colori): queste varianti il DLL le ricava da sola dall'immagine ingrandita. Per ritoccare a mano una variante, aggiungi un file con `_pNNN` prima di `.png` (NNN = numero della tavolozza). Lascia nella cartella il file `palettes.bin` creato dall'estrazione: serve a calcolare le varianti. Il file `tiles.txt` dice dove sta ogni immagine nella memoria texture (16 porzioni in larghezza, 32 in altezza), utile per ingrandire ogni immagine con il bordo delle vicine ed evitare giunture.
3. Ingrandisci o ritocca le tessere che vuoi **senza cambiare il nome**, in PNG quadrato multiplo di 256 (512 × 512 per 2×, 1024 × 1024 per 4×), e mettile in `texture\sostituzioni` (o `textures\replacements`). La trasparenza viene dal canale alfa: opaco da 128 in su.
4. Avvia il gioco: le tessere presenti vengono usate al posto delle originali. Quelle che mancano restano originali.

Il gioco è un programma a 32 bit, quindi le texture vengono usate al massimo a 2× (le immagini 4× vengono ridotte a 2× con una media). Tutte le immagini vengono caricate all'avvio, quindi durante il gioco non ci sono cali.

Se l'eseguibile può usare solo 2 GB di memoria, il DLL propone di portarlo a 4 GB (un solo bit): l'originale resta come `radikalb_2gb.exe`. Si può rifiutare.

Con il renderer nativo le varianti di colore vengono ricostruite sulla scheda video: anche le scritte e i personaggi disegnati con tavolozze molto diverse da quella dell'immagine ingrandita restano nitidi e con i colori esatti.

Consiglio per l'upscaling (Real-ESRGAN ncnn): **UltraMix Balanced 4×** per ambienti e scritte, **realesrgan-x4plus** per i personaggi (le porzioni nelle righe 8-11 di `tiles.txt`, cioè numeri 132-191), dove UltraMix lascia la pelle granulosa.

#### Salvataggi (salva stato)

Durante il gioco premi **F1** (tastiera) o **R3** (pressione della levetta destra): il gioco si ferma e compare il menu con **Salva nello slot 1/2/3**, **Carica lo slot 1/2/3** e **Torna al gioco**. Ci si muove con croce direzionale, levetta o frecce; A, Invio o Spazio confermano; B, Esc o di nuovo F1/R3 chiudono. Il comando si può riassegnare nel launcher ("Menu salvataggi").

Lo stato comprende tutta la scheda emulata e la posizione della musica. Viene scritto compresso nella cartella `salvataggi` del gioco (`savestates` con il launcher in inglese), circa 85 MB per slot, e si può caricare anche dopo aver riaperto il gioco. Serve il renderer nativo; durante il gioco collegato a un altro cabinato il menu non è disponibile.

#### Piloti e scooter PS1 (mod)

**[Scarica la mod da GameBanana](https://gamebanana.com/mods/747682/)**: i dati non sono in questo repository.

1. Scarica `ps1mod.zip` e copia la cartella `ps1mod` (con `ps1mod.rbm3`) nella cartella del gioco, accanto a `radikalb.exe`.
2. Nella scelta del pilota, sinistra/destra evidenzia il personaggio e **su/giù cambia il modello** (arcade o uno dei 7 PS1). Start conferma.
3. Poi **su/giù cambia lo scooter**; un'altra conferma e si parte.

Le scelte restano salvate, si vedono anche nella demo e, nel gioco collegato, si scambiano tra i due giocatori: se un personaggio è scelto da tutti e due, vale la scelta del cabinato 1. Serve il renderer nativo. Nella scelta della pizza e del pilota il tempo non scade. Per togliere la mod basta rimuovere la cartella `ps1mod`.

La [mod Zero Comico](https://gamebanana.com/mods/750504) (`zero_comico.zip`) si installa e si usa allo stesso modo: la sua cartella `ps1mod` sostituisce quella della mod PS1, che è già compresa. Serve la v1.7 o successiva.

### Gioco online

1. Entrambi i PC devono avere **la stessa versione** di `DSOUND.dll`.
2. Nel launcher, sezione collegamento:
   - chi ospita sceglie **Ospita la partita (Cabinato 1)**;
   - l'altro sceglie **Unisciti a un host (Cabinato 2)** e scrive l'indirizzo dell'host.
3. La porta predefinita è la UDP 27500. In rete locale o con una VPN (per esempio Radmin VPN) non serve aprire porte sul router.

### Opzioni in `radikalb_fix.ini`

| Sezione | Chiave | Significato |
|---|---|---|
| `[Launcher]` | `Language=auto` | lingua del launcher: `auto` (come Windows), `it` o `en` |
| `[Audio]` | `Stream=1` | audio continuo (0 = comportamento originale) |
| `[Audio]` | `ExternalMusic=1` | musica dalla cartella `musica` (0 = musica originale) |
| `[Audio]` | `WholeTracks=1` | usa le colonne sonore intere `brano_*.wav` (0 = solo i frammenti) |
| `[Audio]` | `MusicVolume=100` | volume della musica in percento, da 0 a 200 |
| `[Video]` | `Renderer=native` | `native`: renderer Direct3D 11 proprio (più fluido, texture HD sulla scheda video); `original`: quello dell'emulatore |
| `[Video]` | `Antialiasing=0` | antialiasing del renderer nativo: 0, 2, 4 o 8 |
| `[Video]` | `VSync=1` | 1 = sincronizzato con lo schermo (60 fps costanti) |
| `[Video]` | `RefreshRate=0` | frequenza dello schermo in Hz durante il gioco (0 = quella di Windows) |
| `[Video]` | `InternalScale=100` | risoluzione interna in percento dello schermo (100-400) |
| `[Video]` | `Sharpness=0` | nitidezza in percento (0-100, 0 = spenta) |
| `[Video]` | `HudResults=0` | punteggi finali: 0 ai lati dello schermo, 1 al centro |
| `[Video]` | `HudScale=100` | dimensione dell'HUD in percento (50-150) |
| `[Video]` | `HudScorePos=0`, `HudRevPos=0` | posizione del punteggio e del contagiri: 0 originale, 1 angolo dello schermo in alto, 2 angolo in basso, 3 in basso |
| `[Input]` | `SteerMode` | sterzo: 0 tastiera o joypad, 1 mouse, 2 giroscopio (sterzo e manubrio su), 3 giroscopio solo sterzo, 4 giroscopio solo manubrio su, 5 volante |
| `[Input]` | `GyroAngle=35`, `GyroUpAngle=22` | gradi per lo sterzo pieno e per alzare il manubrio |
| `[Input]` | `WheelTravel=40` | corsa del volante in percento |
| `[Game]` | `FreePlay=0` | 1 = si gioca senza gettoni |
| `[Launcher]` | `Memory4GB` | 1 o 2 = la proposta dei 4 GB è stata rifiutata |
| `[Textures]` | `Replace=1` | usa le texture di `texture\sostituzioni` (0 = solo le originali) |
| `[Textures]` | `MaxScale=2` | ingrandimento delle texture sostituite: 1 o 2 |
| `[Textures]` | `MapLog=0` | 1 = annota in `texture_map.bin` quali colori usa ogni texture, per completare l'estrazione |
| `[Link]` | `Id` | 0 = spento, 1 o 2 = numero di questo cabinato |
| `[Link]` | `Mode` | `udp` (altro PC) oppure `local` (altra copia sullo stesso PC) |
| `[Link]` | `Port`, `Peer` | porta UDP e indirizzo dell'altro PC |
| `[Link]` | `MaxLead` | quanti fotogrammi un cabinato può essere avanti all'altro (6 in rete, 2 in locale) |
| `[Mod]` | `Rider1`-`Rider4`, `Scooter1`-`Scooter4` | piloti PS1 per Nina, Sofia, Gino, Carlo e i loro scooter: 0 originale, 1-7 PS1 (si impostano nella scelta del pilota) |
| `[Mod]` | `File=ps1mod\ps1mod.rbm3` | dove sono i dati della mod |
| `[Mod]` | `FreezeSelectTimer` | 1 = nella scelta della pizza e del pilota il tempo non scade (predefinito con la mod installata) |
| `[Debug]` | `FrameLog=0` | 1 = scrive in `radikalb_frames.log` i fotogrammi in ritardo e dove è andato il tempo |
| `[Debug]` | `TestKeys=0` | 1 = tasti di prova F8-F11 per confrontare le correzioni del renderer nativo |

Il resto si imposta dal launcher.

### Compilare

Serve [MinGW-w64](https://www.mingw-w64.org/) a 32 bit (`i686-w64-mingw32-gcc` nel PATH):

```
build.bat
```

`src/dsound_proxy.c` include gli altri file (`input_launcher.c`, `link.c`, `music.c`, `textures.c`, `native.c`, `gyro.c`, `savestate.c`, `ssmenu.c`, `ps1mod.c`), quindi si compila un solo file.

### Come funziona, in breve

- `dsound_proxy.c`: proxy di `DSOUND.dll`. Al caricamento corregge la proiezione 3D per il rapporto d'aspetto, la distanza di visuale, il cielo e l'audio. Inoltra a `dsound.dll` di sistema.
- `input_launcher.c`: launcher, rimappatura dei comandi, joypad, finestre e monitor.
- `link.c`: emulazione del chip seriale Gaelco. Le letture del chip nella ROM 68020 vengono deviate verso piccole routine, e il DLL scambia i byte tramite memoria condivisa (stesso PC) o UDP (rete). La sincronizzazione dei fotogrammi passa fuori banda, con un margine di anticipo, per restare a 60 fps anche con il ping.
- `music.c`: lettore musicale esterno. Intercetta i comandi musicali che il 68020 manda al processore sonoro, lascia al processore sonoro gli effetti e suona la musica da file con un proprio buffer DirectSound.
- `textures.c`: estrazione delle texture e caricamento delle immagini ingrandite.
- `native.c`: renderer Direct3D 11. Legge la lista dei poligoni preparata dal DSP emulato e la disegna con la stessa prospettiva dell'hardware Gaelco, la memoria texture e le tavolozze del gioco, e le immagini ingrandite.
- `gyro.c`: giroscopio dei joypad PlayStation.
- `ps1mod.c`: mod dei modelli PS1. I modelli 3D del gioco stanno nella ROM del DSP (un oggetto, le sue parti, facce con texture proiettate); i modelli convertiti vengono scritti in una zona di memoria del DSP che il gioco non usa, con zone fisse per ogni personaggio e scooter, e le loro texture, con tavolozze proprie, in righe aggiunte alla copia sulla scheda video.
- `savestate.c`, `ssmenu.c`: salvataggi. L'emulatore tiene tutta la scheda arcade nella sezione `.data` dell'eseguibile: uno stato ne è la copia, presa tra due fotogrammi; al caricamento restano intatti i pochi valori che appartengono all'avvio in corso (puntatori, dispositivi, timer). Il menu è disegnato dal renderer nativo.

### Avvertenze

Progetto amatoriale, non ufficiale e non collegato a Gaelco. Non contiene file del gioco, ROM o musica. Usalo solo con una copia del gioco che possiedi.

Se il gioco si chiude per un errore dentro Windows, il DLL scrive in `radikalb_crash.log` (nella cartella del gioco) dove è successo e quali programmi c'entravano: è utile allegarlo a una segnalazione.


---

<a name="english"></a>
## English

Fixes and improvements for the PC version of **Radikal Bikers** (Gaelco, 1998), the `radikalb.exe` that emulates the arcade board.
Everything is in a single file, `DSOUND.dll`, that you copy into the game folder. The executable stays as it is; only if you accept the 4 GB memory offer (see [Textures](#high-resolution-textures-optional)) one bit of it is changed, and the original is kept.

**[⬇ Download the latest version](../../releases/latest)** · **[🛵 Mod: PS1 characters and scooters (GameBanana)](https://gamebanana.com/mods/747682/)** · **[🎭 Mod: Zero Comico characters (GameBanana)](https://gamebanana.com/mods/750504)**

### Features

**Video**
- Any resolution and aspect ratio (16:9, 21:9, 32:9…) without stretching: the picture is widened, not distorted.
- Optional aspect ratio with black bars (for example 21:9 on a 1920×1080 screen).
- Fullscreen, windowed or borderless window, on the monitor you choose.
- Per-monitor settings: refresh rate, resolution and aspect are remembered for each monitor model. Plugging in another monitor brings back the ones chosen for it; for one never used, its own resolution and highest refresh rate.
- Native Direct3D 11 renderer (default): it draws the game instead of the emulator, with the HD textures on the GPU and no frame drops.
- 2×, 4× or 8× antialiasing, refresh rate and VSync from the launcher.
- **Internal resolution** up to 4× the screen's and adjustable **sharpness**, 10 to 100%.
- Steady 60 fps: the emulator's limiter skipped a frame every 250 ms and is replaced by an exact one; on 60, 120 or 240 Hz screens with VSync the screen itself sets the pace.
- Picture fixes: no lines across the characters' faces, no seams between textures, the attract screens (title, power-ups) shown once in the middle, no walls or road vanishing at the sides, explosions without white patches, the logo's X whole in wide formats too.
- Adjustable HUD: size from 50 to 150% and position of the score panel and the rev counter (original, top or bottom screen corners, bottom). The final scores can go at the sides of the screen or in the middle.

**Save states**
- Save and load the game at any time: 3 slots, from an in-game menu that works with a gamepad too (F1 or R3, remappable). States are kept after the game is closed.

**PS1 riders and scooters (optional mod)**
- With the [mod from GameBanana](https://gamebanana.com/mods/747682/) installed, on the biker select you choose for Nina, Sofia, Gino and Carlo the original model or one of the 7 riders of the PlayStation version, and for each the scooter (original or one of the 7 PS1 ones), pizza boxes included. The animations stay the arcade ones. See [how to use it](#ps1-riders-and-scooters-mod).
- The [Zero Comico mod](https://gamebanana.com/mods/750504) adds 12 characters of the three Italian comedians Aldo, Giovanni and Giacomo, with their own animations on the biker select. The models were extracted from Zero Comico, an Italian PC video game from 2001. It also includes the PS1 riders and scooters.
- On the pizza and biker select screens the time does not run out and the TIME is hidden.

**Launcher and controls**
- New launcher in place of the old setup dialog, in Italian or English (box at the bottom; by default it follows the Windows language).
- Keyboard keys and gamepad buttons can be remapped for every action.
- Modern gamepads: XInput (Xbox and compatible) and Windows joysticks (DualSense, DualShock 4 and others). Analog handlebars with the left stick.
- **Gyroscope** (DualSense, DualSense Edge, DualShock 4): tilting the gamepad steers, lifts the handlebars and does wheelies, and moves on the selection screens too.
- **Steering wheel**: adjustable travel and assignable pedals. *Not yet tested on a real wheel.*
- **Free play**: no coins needed, just Start (box in the launcher).

**Two-player (cabinet link)**
- Emulates the serial link between two cabinets, as in the arcade.
- **Online / LAN:** one PC hosts (Cabinet 1) and the other joins with the host's address (Cabinet 2). Also works over a VPN such as Radmin. Tested at 60 fps with 36 ms ping.
- **Same PC:** two copies of the game, each with its own screen, aspect ratio and gamepad. The cabinet number is assigned automatically by start order.

**Audio**
- Continuous audio: no dropouts when the game hitches briefly.
- External music: the DLL plays the music from WAV files instead of the emulated sound CPU, with no stutter between pieces. Each soundtrack can be a single file and can be replaced with a better recording.
- Music volume adjustable from the launcher.
- With the game's pause (P) the music stops at once and resumes from the same point.
- High-resolution textures: the DLL extracts the game's textures (no need to play) and uses remade or enlarged ones you put in a folder instead.

### Requirements

- The PC version of Radikal Bikers (`radikalb.exe`). **Game files are not included.**
- Windows 10 or 11.
- Recommended: [dgVoodoo 2](https://dege.freeweb.hu/dgVoodoo2/) version 2.87.6 or later. Older versions crash with some video recording tools (for example Action!). Without dgVoodoo's `D3D8.dll` in the game folder, OBS with "Game Capture" makes the game close when recording starts: use "Window Capture" then.

### Installation

1. Download `DSOUND.dll` from the [Releases](../../releases) page (or build it, see below).
2. Copy it into the game folder, next to `radikalb.exe`.
3. Start the game: the new launcher opens. Settings are saved in `radikalb_fix.ini`.

#### External music (optional but recommended)

The music is not included: you extract it from your own copy of the game with the launcher's **Extract the music from the game...** button ("Video and audio" box). No other program is needed.

The game starts in a small window, without sound, and shows the progress in its title ("Extracting music: 120 / 256"). It takes about 2 minutes; then a message appears, the game closes and the `musica` folder is created with:
- `snd_XX.wav`: the individual music pieces;
- `brano_*.wav` and `brani.txt`: the whole soundtracks, in the order the game plays them (taken from the ROM tables).

Start the game again to play with the external music. If a `musica` folder was already there, it is kept as `musica (vecchia 1)`, `musica (vecchia 2)`… Once done, the button reads **Extract the music again...**.

While the game follows the soundtrack's sequence, the file plays straight through, with no joins. On scene changes (end of race, menus, pause) the DLL follows the game's commands.

#### Replacing a soundtrack with a better recording

1. Create the folder `musica\sostituzioni`.
2. Put the recording there as a **WAV** (8, 16, 24 or 32 bit) or **FLAC** file, mono or stereo, any sample rate, named after the soundtrack it replaces (`.wav` or `.flac` extension):

   | File | Soundtrack |
   |---|---|
   | `gara_diavola.wav` | **Margherita and Diavola** races ("I'm the Pizza Man": the game uses the same soundtrack for both) |
   | `gara_capricciosa.wav` | **Capricciosa** race |
   | `menu.wav`, `selezione.wav`, `titoli.wav`, `finale.wav`, `breve.wav` | the other soundtracks |

3. Start the game. The DLL compares the recording with the soundtrack extracted from the game: it finds where it starts, measures its speed and where every piece falls, brings it to the same loudness as the other sounds and plays it instead of the original. Silence at the start or end and small speed differences are not a problem. If the recording has the sections in another order or misses some, every piece is looked for anywhere in it; missing ones stay the game's own.
4. The result is written to `musica\sostituzioni\risultato.txt`, for example:
   `gara_diavola: OK, 33 pieces of 49 recognised, start 18 ms, speed +0.27 %, volume x0.20`.
   If the recording is not the same soundtrack, the file says so and the original music stays.

MP3 or M4A recordings must be converted to WAV or FLAC first (for example with Audacity: File → Export). The `sostituzioni` folder is kept when the music is extracted again.

#### High-resolution textures (optional)

The game's textures can be replaced with remade or enlarged versions (for example with an upscaling program).

1. In the launcher press **Extract the textures from the game...**: the game starts in a window, saves every texture to `textures\dump` (`texture\estratte` with the launcher in Italian) and closes. No need to play.
2. The files are 256 × 256 PNG parts of the game's texture memory, named like `0123456789ABCDEF.png`; each part has the colours the game draws it with. The game also draws many textures with other palettes (the same picture lighter, darker or in other colours): the DLL makes these variants from the enlarged picture by itself. To retouch a variant by hand, add a file with `_pNNN` before `.png` (NNN = palette number). Leave the `palettes.bin` file made by the extraction in the folder: it is used to compute the variants. The `tiles.txt` file tells where each picture sits in the texture memory (16 parts across, 32 down), useful to enlarge each picture with the edges of its neighbours and avoid seams.
3. Enlarge or retouch the tiles you want **without renaming them**, as square PNGs that are a multiple of 256 (512 × 512 for 2×, 1024 × 1024 for 4×), and put them in `textures\replacements` (or `texture\sostituzioni`). Transparency comes from the alpha channel: opaque from 128 up.
4. Start the game: the tiles that are there are used instead of the original ones. Missing ones stay original.

The game is a 32-bit program, so textures are used at 2× at most (4× pictures are averaged down to 2×). All pictures are loaded at start, so there are no drops while playing.

If the executable can use only 2 GB of memory, the DLL offers to raise that to 4 GB (a single bit): the original is kept as `radikalb_2gb.exe`. You can refuse.

With the native renderer the colour variants are rebuilt on the GPU: even lettering and characters drawn with palettes very different from the enlarged picture's stay sharp and with exact colours.

Upscaling tip (Real-ESRGAN ncnn): **UltraMix Balanced 4×** for scenery and lettering, **realesrgan-x4plus** for the characters (the parts in rows 8-11 of `tiles.txt`, numbers 132-191), where UltraMix leaves grainy skin.

#### Save states

While playing press **F1** (keyboard) or **R3** (right stick press): the game stops and a menu shows **Save to slot 1/2/3**, **Load slot 1/2/3** and **Back to the game**. Move with the d-pad, stick or arrows; A, Enter or Space confirm; B, Esc or F1/R3 again close it. The control can be remapped in the launcher ("Save-state menu").

A state holds the whole emulated board and the music position. It is written compressed to the game's `savestates` folder (`salvataggi` with the launcher in Italian), about 85 MB per slot, and can be loaded after the game is restarted. It needs the native renderer; while linked to another cabinet the menu is not available.

#### PS1 riders and scooters (mod)

**[Download the mod from GameBanana](https://gamebanana.com/mods/747682/)**: its data is not in this repository.

1. Download `ps1mod.zip` and copy the `ps1mod` folder (with `ps1mod.rbm3`) into the game folder, next to `radikalb.exe`.
2. On the biker select, left/right highlights the character and **up/down changes the model** (arcade or one of the 7 PS1 ones). Start confirms.
3. Then **up/down changes the scooter**; confirm again and off you go.

The choices are saved, show in the attract demo too and, in a linked game, are exchanged between the two players: when both set the same character, cabinet 1's choice wins. It needs the native renderer. On the pizza and biker select screens the time does not run out. To remove the mod, just remove the `ps1mod` folder.

The [Zero Comico mod](https://gamebanana.com/mods/750504) (`zero_comico.zip`) is installed and used the same way: its `ps1mod` folder replaces the PS1 mod's one, which is already included. It needs v1.7 or later.

### Online play

1. Both PCs must have **the same version** of `DSOUND.dll`.
2. In the launcher, link section:
   - the host chooses **Host the game (Cabinet 1)**;
   - the other player chooses **Join a host (Cabinet 2)** and enters the host's address.
3. The default port is UDP 27500. On a local network or over a VPN (for example Radmin VPN) no router ports need to be opened.

### Options in `radikalb_fix.ini`

| Section | Key | Meaning |
|---|---|---|
| `[Launcher]` | `Language=auto` | launcher language: `auto` (same as Windows), `it` or `en` |
| `[Audio]` | `Stream=1` | continuous audio (0 = original behaviour) |
| `[Audio]` | `ExternalMusic=1` | music from the `musica` folder (0 = original music) |
| `[Audio]` | `WholeTracks=1` | use the whole soundtracks `brano_*.wav` (0 = pieces only) |
| `[Audio]` | `MusicVolume=100` | music volume in percent, 0 to 200 |
| `[Video]` | `Renderer=native` | `native`: own Direct3D 11 renderer (smoother, HD textures on the GPU); `original`: the emulator's |
| `[Video]` | `Antialiasing=0` | native renderer antialiasing: 0, 2, 4 or 8 |
| `[Video]` | `VSync=1` | 1 = synced to the screen (steady 60 fps) |
| `[Video]` | `RefreshRate=0` | screen refresh rate in Hz while playing (0 = the Windows one) |
| `[Video]` | `InternalScale=100` | internal resolution in percent of the screen (100-400) |
| `[Video]` | `Sharpness=0` | sharpness in percent (0-100, 0 = off) |
| `[Video]` | `HudResults=0` | final scores: 0 at the sides of the screen, 1 in the middle |
| `[Video]` | `HudScale=100` | HUD size in percent (50-150) |
| `[Video]` | `HudScorePos=0`, `HudRevPos=0` | score panel and rev counter position: 0 original, 1 top screen corner, 2 bottom screen corner, 3 bottom |
| `[Input]` | `SteerMode` | steering: 0 keyboard or gamepad, 1 mouse, 2 gyroscope (steering and handlebars up), 3 gyroscope steering only, 4 gyroscope handlebars up only, 5 steering wheel |
| `[Input]` | `GyroAngle=35`, `GyroUpAngle=22` | degrees for full steering and to lift the handlebars |
| `[Input]` | `WheelTravel=40` | steering wheel travel in percent |
| `[Game]` | `FreePlay=0` | 1 = no coins needed |
| `[Launcher]` | `Memory4GB` | 1 or 2 = the 4 GB offer was refused |
| `[Textures]` | `Replace=1` | use the textures in `textures\replacements` (0 = originals only) |
| `[Textures]` | `MaxScale=2` | size of the replaced textures: 1 or 2 |
| `[Textures]` | `MapLog=0` | 1 = record in `texture_map.bin` which colours each texture uses, to complete the extraction |
| `[Link]` | `Id` | 0 = off, 1 or 2 = this cabinet's number |
| `[Link]` | `Mode` | `udp` (other PC) or `local` (other copy on the same PC) |
| `[Link]` | `Port`, `Peer` | UDP port and address of the other PC |
| `[Link]` | `MaxLead` | how many frames one cabinet may run ahead of the other (6 online, 2 local) |
| `[Mod]` | `Rider1`-`Rider4`, `Scooter1`-`Scooter4` | PS1 riders for Nina, Sofia, Gino, Carlo and their scooters: 0 original, 1-7 PS1 (set on the biker select) |
| `[Mod]` | `File=ps1mod\ps1mod.rbm3` | where the mod's data is |
| `[Mod]` | `FreezeSelectTimer` | 1 = the time does not run out on the pizza and biker select screens (default with the mod installed) |
| `[Debug]` | `FrameLog=0` | 1 = write the late frames and where their time went to `radikalb_frames.log` |
| `[Debug]` | `TestKeys=0` | 1 = F8-F11 test keys to compare the native renderer's fixes |

Everything else is set in the launcher.

### Building

You need 32-bit [MinGW-w64](https://www.mingw-w64.org/) (`i686-w64-mingw32-gcc` in the PATH):

```
build.bat
```

`src/dsound_proxy.c` includes the other files (`input_launcher.c`, `link.c`, `music.c`, `textures.c`, `native.c`, `gyro.c`, `savestate.c`, `ssmenu.c`, `ps1mod.c`), so only one file is compiled.

### How it works, in short

- `dsound_proxy.c`: `DSOUND.dll` proxy. On load it fixes the 3D projection for the aspect ratio, the draw distance, the sky and the audio. It forwards to the system `dsound.dll`.
- `input_launcher.c`: launcher, control remapping, gamepads, windows and monitors.
- `link.c`: emulation of the Gaelco serial chip. The chip reads in the 68020 ROM are redirected to small routines, and the DLL exchanges the bytes through shared memory (same PC) or UDP (network). Frame sync travels out of band, with a lead margin, to stay at 60 fps even with ping.
- `music.c`: external music player. It intercepts the music commands the 68020 sends to the sound CPU, leaves the sound effects to the sound CPU, and plays the music from files with its own DirectSound buffer.
- `textures.c`: texture extraction and loading of the enlarged pictures.
- `native.c`: Direct3D 11 renderer. It reads the polygon list prepared by the emulated DSP and draws it with the same perspective as the Gaelco hardware, the game's texture memory and palettes, and the enlarged pictures.
- `gyro.c`: the PlayStation gamepads' gyroscope.
- `ps1mod.c`: the PS1 models mod. The game's 3D models are in the DSP ROM (an object, its parts, faces with projected textures); the converted models are written to DSP memory the game does not use, with fixed rooms per character and scooter, and their textures, with palettes of their own, to rows added to the graphics card's copy.
- `savestate.c`, `ssmenu.c`: save states. The emulator keeps the whole arcade board in the executable's `.data` section: a state is a copy of it, taken between two frames; on load the few values that belong to the current run (pointers, devices, timers) are left untouched. The menu is drawn by the native renderer.

### Disclaimer

Hobby project, unofficial and not affiliated with Gaelco. It contains no game files, ROMs or music. Use it only with a copy of the game you own.

If the game closes because of an error inside Windows, the DLL writes to `radikalb_crash.log` (in the game folder) where it happened and which programs were involved: attach it to a report.

