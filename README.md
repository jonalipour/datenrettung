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

Für Skripte gibt es einen Kommandozeilenmodus:
`sector_rescue_gui.exe --cli <Quelle> <Ziel> [Timeout-ms]`

### Aufbau

| Datei | Inhalt |
|---|---|
| `src/rescue_core.*` | Rettungs-Algorithmus und Bereichskarte (plattformunabhängig, getestet) |
| `src/win_io.*` | Windows: Lesen mit Timeout, Wachhund, Ordner auflisten, Laufwerksliste |
| `src/rescue_job.*` | Ablauf: Ordner durchgehen, Phasen, Fortsetzen, Protokoll, Bericht |
| `src/main_gui.cpp` | Oberfläche |
| `tests/test_core.cpp` | Tests mit simulierter defekter Platte |
