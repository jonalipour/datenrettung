# Datenrettung – Sektor-Rettung v3

Windows-Programm, das Daten von beschädigten Festplatten, SSDs und USB-Sticks rettet.
Wo der Explorer oder `copy` bei einem defekten Sektor hängen bleiben oder abbrechen,
überspringt dieses Programm die defekte Stelle, kopiert alles Lesbare weiter und kommt
danach zurück, um aus den Fehlerzonen noch so viel wie möglich herauszuholen.

## So funktioniert es

Die Rettung läuft in zwei Phasen (Prinzip wie bei GNU *ddrescue*):

1. **Phase 1 – Kopieren:** Alle Dateien werden in 1-MB-Blöcken gelesen. Bei einem Fehler
   wird die Stelle sofort übersprungen. Folgen mehrere Fehler hintereinander, wächst die
   Sprungweite (1 MB, 2 MB, 4 MB, …), damit eine kaputte Zone die Platte nicht stundenlang
   beschäftigt. So ist das Gesunde schnell gesichert, bevor die Platte evtl. ganz ausfällt.
2. **Phase 2 – Nacharbeiten:** Erst wenn alles Leichte gerettet ist, geht das Programm zu den
   beschädigten Dateien zurück und grenzt jede Fehlerzone in 4-KB-Schritten von vorne und
   hinten ein. Den Rest liest es Sektor für Sektor, auf Wunsch mehrfach.

Was trotzdem unlesbar bleibt, wird im Ziel mit Nullen gefüllt – die Datei hat also die
richtige Größe und ist oft noch nutzbar (Fotos mit grauem Streifen, Videos mit kurzem Ruckler …).

### Schutz gegen Hänger

- Jeder Lesebefehl hat ein hartes **Timeout**. Antwortet die Platte nicht, wird der Befehl
  im Treiber abgebrochen; hängt selbst das, wird er aufgegeben und mit einem neuen Zugriff
  weitergemacht. Das Programm friert nicht ein.
- Auch das Öffnen von Dateien und das Auflisten von Ordnern wird von einem **Wachhund**
  überwacht, weil auch das auf defekten Platten hängen kann.
- Gelesen wird **ungepuffert** (ohne Windows-Cache und ohne Vorauslesen), damit Windows
  nicht von sich aus in defekte Bereiche liest.
- Ein beschädigter Ordner bricht die Rettung nicht ab – er wird protokolliert, der Rest läuft weiter.
- Trennt sich das Laufwerk (Wackelkontakt, USB-Adapter), **pausiert** das Programm
  automatisch. Nach dem Wiederanstecken auf *Weiter* klicken.
- Windows geht während der Rettung nicht in den Standby.

### Fortsetzen

Abbrechen ist jederzeit möglich. Startet man danach erneut mit denselben Pfaden:

- fertig kopierte Dateien werden übersprungen,
- bei beschädigten Dateien werden **nur die fehlenden Stellen** neu gelesen.

Dafür liegt neben jeder unvollständigen Datei eine versteckte Datei `*.rettung-map`
(Liste der noch fehlenden Bereiche). Ist die Datei vollständig, wird sie gelöscht.

## Bedienung

1. **Quelle** wählen: Ordner, einzelne Datei, ganzes Laufwerk (`E:\`) – oder per Drag & Drop.
2. **Ziel** wählen: ein Ordner auf einer **anderen, intakten** Platte.
3. *Rettung starten*.

Während der Rettung zeigt das Programm:

- **Gesichert** – wie viel schon kopiert ist (beim Laufwerk-Modus: „X von Y GB“),
- **Tempo** und **Restzeit** (geschätzt, Phase 1),
- **Defekt** – wie viele Bytes bisher nicht lesbar waren (grün = keine Fehler),
- die **Blockkarte**: jedes Kästchen ist ein Abschnitt des Datenträgers bzw. der Datei –
  grün = gesichert, rot = defekt, grau = noch offen, blau = wird gerade gelesen.

Im Laufwerk-Modus werden keine einzelnen Dateien gezählt: Es wird der ganze Datenträger
Sektor für Sektor kopiert, die Dateien stecken danach im Image.

Im Zielordner entstehen zusätzlich:

- `rettungs_protokoll.txt` – alles, was passiert ist,
- `Rettungsbericht.txt` – Liste der teilweise geretteten und unlesbaren Dateien.

### Einstellungen

| Feld | Bedeutung | Standard |
|---|---|---|
| Timeout (ms) | So lange wird auf einen Lesebefehl gewartet. Kleiner = schneller über Fehler hinweg, größer = mehr Chancen bei langsamen Platten. | 1500 |
| Sprungweite (KB) | Erster Sprung hinter einer Fehlerstelle in Phase 1. | 1024 |
| Wiederholungen | Zusätzliche Durchgänge über die verbliebenen Fehlerstellen in Phase 2. | 1 |
| Nacharbeiten | Phase 2 ein/aus. Aus = nur schnelles Kopieren. | an |

### Laufwerk durchsuchen – eigener Datei-Explorer, unabhängig von Windows

Über **Laufwerk…** den Datenträger wählen (oder einen Laufwerksbuchstaben wie `E:` eingeben)
und **„Laufwerk durchsuchen“** klicken. Das Programm liest den Datenträger direkt – ohne
Windows-Laufwerksbuchstaben, auch wenn Windows ihn „formatieren“ will oder der Explorer hängt:

- Nach Sekunden erscheint der Explorer mit **allen vorhandenen und gelöschten Dateien**
  (umschaltbar: *Vorhandene* / *Gelöschte*), Ordnerbaum, Typ-Filter, Suche und Vorschau.
- Es werden **nur die Verwaltungsdaten** gelesen. Der Inhalt einer Datei wird erst gelesen,
  wenn man sie ansieht oder kopiert – mit denselben Schutzmechanismen (Timeout, Überspringen,
  Nachlesen). Bei einer 128-GB-Karte, von der man nur die Fotos braucht, spart das Stunden
  und schont die Karte.
- Häkchen setzen → **„Ausgewählte wiederherstellen …“** → Dateien werden mit Ordnern, Namen und
  Zeitstempeln kopiert; gelöschte landen unter „Gelöschte Dateien“.
- Das Gelesene landet in einem Zwischenspeicher im Zielordner (`.img`, platzsparend als
  Sparse-Datei auf NTFS). Ein späteres „Komplett sichern“ mit demselben Ziel baut darauf auf.

### Komplett sichern – mit Dateiliste, Vorschau und Auswahl (empfohlen bei starken Defekten)

Über **Laufwerk…** die defekte Festplatte, SD-Karte oder den USB-Stick wählen und **„Komplett sichern“** klicken.
Das Programm arbeitet dann so:

1. **Verwaltungsdaten zuerst:** Es liest gezielt die Ordner- und Dateiverwaltung des
   Datenträgers (FAT32, exFAT, NTFS – auch mehrere Partitionen). Nach Sekunden bis wenigen
   Minuten öffnet sich das Fenster **„Gefundene Dateien“** – während die Sicherung weiterläuft.
2. **Alles kopieren:** Danach wird der Datenträger Sektor für Sektor in eine `.img`-Datei
   gesichert (mit Überspringen, Nacharbeiten und Fortsetzen wie oben).
3. **Auswählen und wiederherstellen:** Im Fenster „Gefundene Dateien“:
   - Ordnerbaum wie im Explorer, Filter nach **Bilder, Videos, Dokumente, Musik, E-Mails,
     Archive**, Suche nach Namen,
   - **Zustand jeder Datei**: *Intakt*, *Wird gesichert …*, *Beschädigt (x KB fehlen)*,
     *Gelöscht – gut erhalten*, *Gelöscht – überschrieben* – das Programm weiß genau, welche
     Datei einen defekten Bereich berührt,
   - **Vorschau** für Fotos (auch gedreht nach EXIF) und Textdateien, Prüfung ob der Dateikopf
     zum Dateityp passt,
   - Häkchen setzen (auch ganze Ordner) → **„Ausgewählte wiederherstellen …“**. Ordnerstruktur,
     Dateinamen und Zeitstempel bleiben erhalten; gelöschte Dateien landen getrennt unter
     „Gelöschte Dateien“. Ein *Wiederherstellungsbericht.txt* listet beschädigte Dateien.
   - **„Zuerst sichern“**: ausgewählte Dateien werden sofort vorgezogen, statt zu warten,
     bis die Kopie an ihrer Stelle angekommen ist – wichtig, wenn die Platte bald ganz ausfällt.

Gelesen wird beim Wiederherstellen nur aus dem Abbild – die defekte Platte wird nicht erneut
belastet. Gelöschte Dateien werden ebenfalls gefunden (bei NTFS und exFAT meist mit Namen und
Ordner; bei FAT fehlt bei kurzen Namen der erste Buchstabe).

**Abbild öffnen …** öffnet ein schon vorhandenes Abbild (auch von anderen Programmen, z. B. `.img`
oder `.dd`) und zeigt dieselbe Dateiliste.

### Keine Dateien gefunden? Diagnose und Tiefensuche

Findet das Programm im Dateisystem keine Dateien (Karte formatiert, Verwaltungsdaten zerstört,
unbekanntes Format), zeigt es eine **Diagnose**: Partitionstabelle, Bootsektoren und wie viel des
Datenträgers nur leere Sektoren (Nullen/FF) enthält. Liefert eine Karte fast nur Nullen, gibt ihr
Controller keine Daten mehr heraus – dann hilft keine Software, nur ein Labor.

Die **Tiefensuche** (Knopf „Tiefensuche …“) durchsucht jeden Sektor nach Dateianfängen und
bestimmt die Länge aus dem Dateiaufbau: JPEG, PNG, GIF, BMP, HEIC, CR2/CR3/TIFF, MP4/MOV/3GP,
MKV/WEBM, AVI, MP3/M4A/WAV, PDF, DOCX/XLSX/PPTX/ODT/EPUB/ZIP, DOC/XLS/PPT/MSG, 7z. Namen und Ordner
gehen dabei verloren; Fotos und Videos werden nach Aufnahmedatum benannt
(„Foto 2024-07-01 15-30-12.jpg“). Stark zerstückelte Dateien kann keine Tiefensuche sicher
zusammensetzen – bei Foto- und Video-Karten liegen die Dateien aber meist am Stück.

**Hinweis zur Abbild-Datei:** Nicht per Doppelklick öffnen – Windows hält Festplatten-Abbilder
für CD-Abbilder und meldet „beschädigt“, obwohl alles in Ordnung ist. Neue Abbilder heißen deshalb
`.dd`. Zum Ansehen „Abbild öffnen …“ in diesem Programm verwenden.

### Partitionstabelle gelöscht („clean“ in diskpart, versehentlich initialisiert)

`clean` löscht nur die Partitionstabelle am Anfang und Ende der Platte – die Daten selbst sind
noch da. Das Programm sucht dann selbst an den üblichen Stellen (und hinter jeder gefundenen
Partition) nach Dateisystemen und zeigt sie ganz normal an. **Wichtig:** Windows bietet danach an,
den Datenträger zu „initialisieren“ – das ablehnen und nichts auf die Platte schreiben, bis die
Daten gesichert sind.

### BitLocker-verschlüsselte Laufwerke

BitLocker-Laufwerke werden erkannt (auch ohne Partitionstabelle, auch „BitLocker To Go“ auf
USB-Sticks) und als **gesperrt** angezeigt. Gesichert wird immer roh, Sektor für Sektor – für das
Abbild braucht man also **keinen** Schlüssel, es bleibt verschlüsselt.

Zum Ansehen und Wiederherstellen fragt das Programm nach dem **Wiederherstellungsschlüssel**
(48 Ziffern, steht im Microsoft-Konto unter <https://aka.ms/myrecoverykey>, auf einem Ausdruck
oder in einer Datei „BitLocker-Wiederherstellungsschlüssel ….txt“) oder dem BitLocker-Kennwort.
Entschlüsselt wird nur im Speicher, beim Anzeigen und Wiederherstellen; das Abbild bleibt
unverändert verschlüsselt. Tippfehler im Wiederherstellungsschlüssel erkennt das Programm und nennt
den falschen Block. Ist BitLocker „angehalten“, öffnet sich das Laufwerk ohne Schlüssel.

Unterstützt: AES-XTS und AES-CBC (128/256 Bit, Windows 8 bis 11), AES-CBC mit Diffusor
(Windows 7), 512- und 4096-Byte-Sektoren. Defekte Sektoren betreffen nur die Datei, in der sie
liegen; von den drei Kopien der BitLocker-Verwaltungsdaten reicht eine. Ohne Schlüssel lässt sich
BitLocker nicht öffnen – das kann keine Software.

Kommandozeile: `--schluessel <Wiederherstellungsschlüssel>` zusätzlich angeben.

### Mac-Festplatten (APFS und HFS+)

Festplatten aus einem Mac lassen sich ganz normal unter Windows sichern: Über **Laufwerk…** die
ganze Platte wählen, dann **Komplett sichern**. Gesichert wird immer die gesamte Platte, Sektor
für Sektor – also auch die Mac-Partition, egal welches Dateisystem darauf ist.

Die Dateiliste zeigt auch die Mac-Dateien an:

- **APFS** (macOS ab 10.13, alle Volumes eines Containers, z. B. „Macintosh HD – Data“)
- **HFS+ / Mac OS Extended** (ältere Macs, viele externe Mac-Platten), auch mit der alten
  Apple-Partitionstabelle
- Umlaute in Mac-Dateinamen werden für Windows richtig zusammengesetzt.

Grenzen: Mit **FileVault** verschlüsselte Volumes werden mitgesichert, ihre Dateien lassen sich aber
nur auf einem Mac mit dem Kennwort öffnen. Von macOS **komprimiert** gespeicherte Dateien (fast nur
Programm- und Systemdateien) werden angezeigt, aber beim Wiederherstellen übersprungen. Die
eingebauten SSDs neuerer Macs (T2-Chip, Apple Silicon) sind fest verlötet und verschlüsselt – die
lassen sich nicht an einem Windows-PC auslesen.

### Ganzes Laufwerk als Image (bei schweren Schäden)

Ist das Dateisystem selbst beschädigt (Ordner leer/unlesbar, Laufwerk will formatiert
werden), über **Laufwerk…** die ganze Festplatte wählen. Das Programm sichert sie dann
Sektor für Sektor in eine `.img`-Datei (gleiches Verfahren mit Überspringen, Nacharbeiten
und Fortsetzen). Das Image kann man anschließend gefahrlos und beliebig oft mit Programmen
wie **TestDisk/PhotoRec**, R-Studio o. ä. auswerten – die kranke Platte wird dabei nicht
mehr belastet. Benötigt Administratorrechte und so viel freien Platz, wie die Platte groß ist.

## Wichtige Tipps

- **Nie** auf die defekte Platte schreiben und **kein** `chkdsk` darauf laufen lassen –
  das kann Daten endgültig zerstören. Erst retten, dann reparieren.
- Am besten **als Administrator** starten: dann sind auch geschützte Ordner (z. B. andere
  Benutzerprofile einer alten Windows-Platte) lesbar.
- Eine Platte, die klackert, schleift oder nicht anläuft, hat meist einen mechanischen
  Schaden. Jede Minute Betrieb kann sie weiter beschädigen. Bei sehr wichtigen Daten
  dann besser gleich ein professionelles Datenrettungslabor.
- Wichtigstes zuerst retten: lieber erst den Ordner mit den Fotos als die ganze Platte.
- Physisch defekte Sektoren kann keine Software reparieren. „Repariert“ heißt hier: Der
  Sektor ließ sich bei einem weiteren Versuch doch noch lesen.

## Bauen

Fertige `.exe`: Unter **Actions → Build → letzter Lauf → Artifacts → sector_rescue_gui**
herunterladen (wird bei jedem Push automatisch gebaut).

Selbst bauen mit Visual Studio 2022: Ordner öffnen (CMake wird erkannt) → *Release* →
*Erstellen*. Oder in der Kommandozeile:

```
cmake -S . -B build -A x64
cmake --build build --config Release
```

Die Tests für den Rettungs-Kern laufen auch unter Linux (`ctest --test-dir build`); sie
simulieren eine Platte mit defekten, hängenden und „wackeligen“ Sektoren.

Für Skripte gibt es Kommandozeilen-Optionen:

- `sector_rescue_gui.exe --cli <Quelle> <Ziel> [Timeout-ms]` – Rettung ohne Oberfläche
- `sector_rescue_gui.exe --abbild <datei.img>` – Abbild direkt im Fenster „Gefundene Dateien“ öffnen
- `sector_rescue_gui.exe --alle-wiederherstellen <datei.img> <Zielordner> [--geloeschte]` – alle Dateien eines Abbilds wiederherstellen

### Aufbau

| Datei | Inhalt |
|---|---|
| `src/rescue_core.*` | Rettungs-Algorithmus und Bereichskarte (plattformunabhängig, getestet) |
| `src/win_io.*` | Windows: Lesen mit Timeout, Wachhund, Ordner auflisten, Laufwerksliste |
| `src/rescue_job.*` | Ablauf: Ordner durchgehen, Phasen, Verwaltungsdaten zuerst, Vorrang, Bericht |
| `src/fs/*` | Dateisystem-Leser (Partitionen MBR/GPT, FAT12/16/32, exFAT, NTFS inkl. gelöschter und komprimierter Dateien), Tiefensuche und Diagnose (`carve.cpp`), BitLocker (`bitlocker.cpp`, `crypto.cpp`), Mac-Dateisysteme (`apfs.cpp`, `hfs.cpp`) |
| `src/results_window.*` | Fenster „Gefundene Dateien“: Baum, Filter, Vorschau, Auswahl, Wiederherstellen |
| `src/main_gui.cpp` | Hauptfenster |
| `tests/test_core.cpp` | Tests mit simulierter defekter Platte |
| `tests/test_fs.cpp`, `tests/data` | Tests der Dateisystem-Leser mit echten kleinen Datenträgern (`make_testdata.sh` erzeugt sie neu, `make_bitlocker.sh` das BitLocker-Testlaufwerk) |
| `tests/e2e_wine.sh` | Ende-zu-Ende-Tests der Windows-Version unter Wine (Testabbilder: `make_e2e_images.sh`) |
