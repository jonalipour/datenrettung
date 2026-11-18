#!/bin/bash
# Ende-zu-Ende-Tests der Windows-Version unter Wine (Linux).
# Aufruf: tests/e2e_wine.sh <sector_rescue_gui.exe> <ordner-mit-testabbildern> <arbeitsordner>
# Der Testabbild-Ordner braucht: sd.img (exFAT/MBR), hdd.img (NTFS/GPT), fat.img (FAT32), ntfs_mft_vorn.img
# sowie ref_exfat/ ref_ntfs/ (Originaldateien) und deleted_exfat/ (gelöschte Originale).
# Erzeugen mit: tests/make_e2e_images.sh <ordner>
EXE=$1; IMG=$2; W=$3
export LANG=C.UTF-8 LC_ALL=C.UTF-8 WINEDEBUG=-all
export WINEPREFIX=${WINEPREFIX:-$W/wineprefix}
PASS=0; FAIL=0
ok()   { echo "  OK    $1"; PASS=$((PASS+1)); }
bad()  { echo "  FEHLER $1"; FAIL=$((FAIL+1)); }
wine64() { /usr/lib/wine/wine64 "$@"; }
run()  { env DATENRETTUNG_TESTFEHLER="$FAULTS" timeout ${TMO:-600} /usr/lib/wine/wine64 "$EXE" "$@" >$W/last.out 2>&1; }
log()  { cat "$1"/rettungs_protokoll.txt 2>/dev/null; }
# Nur Bytes in erlaubten Bereichen dürfen sich unterscheiden: cmp_except a b "start-end ..."
cmp_except() { python3 - "$1" "$2" "$3" <<'PY'
import sys
a=open(sys.argv[1],'rb').read(); b=open(sys.argv[2],'rb').read()
allowed=[tuple(map(int,r.split('-'))) for r in sys.argv[3].split()] if sys.argv[3] else []
if len(a)!=len(b): print('Groesse', len(a), len(b)); sys.exit(1)
i=0; n=len(a); step=1<<20; bad=0
for o in range(0,n,step):
    if a[o:o+step]==b[o:o+step]: continue
    for k in range(o,min(o+step,n)):
        if a[k]!=b[k] and not any(s<=k<e for s,e in allowed): bad+=1
sys.exit(1 if bad else 0)
PY
}
mkdir -p $W; rm -rf $W/t*; mkdir -p $W/wp
ln -sfn $W $WINEPREFIX/dosdevices/t: 2>/dev/null || { wine64 cmd /c exit >/dev/null 2>&1; ln -sfn $W $WINEPREFIX/dosdevices/t:; }
Z="Z:$IMG"

echo "== 1. Komplett sichern (exFAT, ohne Fehler)"
FAULTS="" run --cli "$Z/sd.img" 'T:\t1' --als-laufwerk
cmp -s $IMG/sd.img $W/t1/sd.img && ok "Abbild bitgenau" || bad "Abbild weicht ab"
log $W/t1 | grep -q "135 Dateien gefunden" && ok "Dateiliste vorab gelesen (135)" || bad "Dateiliste fehlt"
[ ! -f $W/t1/sd.img.rettung-map ] && ok "Karte nach Abschluss gelöscht" || bad "Karte noch da"

echo "== 2. Komplett sichern mit Defekten (Lesefehler, Hänger, wackelige Sektoren)"
FAULTS="bad:52428800-52436992,bad:104857600-105381888,hang:150994944-151027712,flaky:31457280-31461376:2" run --cli "$Z/sd.img" 'T:\t2' --als-laufwerk
cmp_except $IMG/sd.img $W/t2/sd.img "52428800-52436992 104857600-105381888 150994944-151027712" && ok "nur defekte Bereiche fehlen" || bad "falsche Bytes im Abbild"
python3 - $W/t2/sd.img.rettung-map <<'PY' && ok "Karte = genau die defekten Bereiche (wackelige gerettet)" || bad "Karte stimmt nicht"
import sys
m=[tuple(map(int,l.split())) for l in open(sys.argv[1]) if l[0].isdigit()]
exp=[(52428800,52436992),(104857600,105381888),(150994944,151027712)]
print('  Karte:', m); sys.exit(0 if m==exp else 1)
PY

echo "== 3. Absturz mitten in der Sicherung, danach fortsetzen"
FAULTS="hang:20971520-21233664,hang:62914560-63176704,hang:94371840-94633984,hang:136314880-136577024" TMO=8 run --cli "$Z/sd.img" 'T:\t3' --als-laufwerk
pkill -9 -f "sector_rescue_gui.exe --cli" 2>/dev/null; sleep 2
[ -f $W/t3/sd.img.rettung-map ] && ok "Fortschrittskarte nach Absturz vorhanden" || bad "keine Karte nach Absturz"
FAULTS="" run --cli "$Z/sd.img" 'T:\t3' --als-laufwerk
log $W/t3 | grep -q "Setze frühere Rettung fort" && ok "Fortsetzung erkannt" || bad "nicht fortgesetzt"
cmp -s $IMG/sd.img $W/t3/sd.img && ok "Abbild nach Fortsetzung bitgenau" || bad "Abbild nach Fortsetzung falsch"

echo "== 4. Explorer-Modus: durchsuchen + alles wiederherstellen (exFAT)"
FAULTS="" run --test-explorer "$Z/sd.img" 'T:\t4cache' 'T:\t4ziel' --geloeschte
diff -r $IMG/ref_exfat $W/t4ziel/SDKARTE 2>&1 | grep -v "leerer Ordner\|: Steuer$" | grep -q . && bad "Dateien weichen ab" || ok "alle vorhandenen Dateien bitgenau"
cmp -s $IMG/deleted_exfat/IMG_0003.JPG "$W/t4ziel/Gelöschte Dateien/SDKARTE/DCIM/100CANON/IMG_0003.JPG" && ok "gelöschte Datei bitgenau" || bad "gelöschte Datei falsch"
used=$(du -k $W/t4cache/sd.img | cut -f1); [ $used -lt 120000 ] && ok "nur Benötigtes gelesen (${used} KB Zwischenspeicher)" || bad "zu viel gelesen (${used} KB)"

echo "== 5. Explorer-Modus NTFS mit defektem Sektor in einer Datei"
OFF=$(python3 -c "
d=open('$IMG/ref_ntfs/Urlaub Köln 2024/Tag 1/Strand ÄÖÜ äöü ß.jpg','rb').read()[:4096]
i=open('$IMG/hdd.img','rb').read(); print(i.find(d))")
FAULTS="bad:$((OFF+8192))-$((OFF+12288))" run --test-explorer "$Z/hdd.img" 'T:\t5cache' 'T:\t5ziel'
grep -q "BESCHÄDIGT.*Strand" $W/t5ziel/Wiederherstellungsbericht.txt && ok "beschädigte Datei korrekt gemeldet" || bad "Beschädigung nicht gemeldet"
n=$(grep -c "BESCHÄDIGT" $W/t5ziel/Wiederherstellungsbericht.txt); [ "$n" = 1 ] && ok "genau 1 beschädigte Datei" || bad "$n beschädigte statt 1"
P="$W/t5ziel/WINDOWS"; cmp -s "$IMG/ref_ntfs/komprimiert/text.txt" "$P/komprimiert/text.txt" && ok "NTFS-komprimierte Datei bitgenau" || bad "komprimierte Datei falsch"

echo "== 6. Laufwerk fällt während der Sicherung aus, danach fortsetzen"
FAULTS="lostafter:80000000" run --cli "$Z/sd.img" 'T:\t6' --als-laufwerk
log $W/t6 | grep -q "antwortet nicht mehr" && ok "Ausfall erkannt und pausiert" || bad "Ausfall nicht erkannt"
FAULTS="" run --cli "$Z/sd.img" 'T:\t6' --als-laufwerk
cmp -s $IMG/sd.img $W/t6/sd.img && ok "nach Wiederanschluss bitgenau" || bad "nach Wiederanschluss falsch"

echo "== 7. Karte rutscht aus dem Leser (jeder Zugriff scheitert sofort)"
FAULTS="deadafter:100000000" TMO=300 run --cli "$Z/sd.img" 'T:\t7' --als-laufwerk
log $W/t7 | grep -q "vermutlich getrennt" && ok "erkannt statt Rest als defekt zu markieren" || bad "nicht erkannt"
FAULTS="" run --cli "$Z/sd.img" 'T:\t7' --als-laufwerk
cmp -s $IMG/sd.img $W/t7/sd.img && ok "danach vollständig" || bad "danach unvollständig"

echo "== 8. Vorhandenes vollständiges Abbild: Dateiliste trotzdem lesen"
FAULTS="" run --test-explorer "$Z/sd.img" 'T:\t1' 'T:\t8ziel'
log $W/t1 | grep -q "bereits ein vollständiges Abbild" && ok "vorhandenes Abbild erkannt" || bad "nicht erkannt"
diff -r $IMG/ref_exfat $W/t8ziel/SDKARTE 2>&1 | grep -v "leerer Ordner\|: Steuer$" | grep -q . && bad "Dateien weichen ab" || ok "Wiederherstellung aus vorhandenem Abbild bitgenau"

echo "== 9. Abbild öffnen + alles wiederherstellen (FAT32)"
FAULTS="" run --alle-wiederherstellen "$Z/fat.img" 'T:\t9'
diff -r $IMG/ref_exfat $W/t9/USBSTICK 2>&1 | grep -v "leerer Ordner\|: Steuer$" | grep -q . && bad "FAT32 weicht ab" || ok "FAT32 bitgenau"

echo "== 10. Ordner-Modus mit defektem Sektor in einer Datei"
rm -rf $W/t10src; mkdir -p $W/t10src/sub; head -c 3000000 /dev/urandom > $W/t10src/sub/gross.bin; head -c 1000 /dev/urandom > $W/t10src/klein.txt
FAULTS="bad:1048576-1052672" run --cli 'T:\t10src' 'T:\t10'
cmp -s $W/t10src/klein.txt $W/t10/klein.txt && ok "intakte Datei bitgenau" || bad "intakte Datei falsch"
cmp_except $W/t10src/sub/gross.bin $W/t10/sub/gross.bin "1048576-1052672" && ok "defekte Datei: nur defekter Sektor fehlt" || bad "defekte Datei falsch"
grep -q "gross.bin" $W/t10/Rettungsbericht.txt && ok "im Bericht aufgeführt" || bad "nicht im Bericht"

echo "== 11. Großer echter Defektbereich (30 MB) auf gesundem Laufwerk: keine Fehl-Pause"
FAULTS="bad:41943040-73400320" run --cli "$Z/sd.img" 'T:\t11' --als-laufwerk
log $W/t11 | grep -q "antwortet nicht mehr" && bad "fälschlich pausiert" || ok "keine Fehl-Pause"
cmp_except $IMG/sd.img $W/t11/sd.img "41943040-73400320" && ok "Rest bitgenau" || bad "Rest falsch"

echo "== 12. Defekte und hängende Sektoren in den Verwaltungsdaten (exFAT-FAT + Ordner)"
FATOFF=$(python3 -c "
import struct; d=open('$IMG/sd.img','rb').read(1048576+512); b=d[1048576:]
print(1048576 + struct.unpack_from('<I',b,80)[0]*512)")
FAULTS="bad:$FATOFF-$((FATOFF+4096)),hang:$((FATOFF+8192))-$((FATOFF+12288))" TMO=900 run --test-explorer "$Z/sd.img" 'T:\t12cache' 'T:\t12ziel'
n=$(find $W/t12ziel -type f | wc -l); [ $n -ge 130 ] && ok "Dateiliste trotz defekter Verwaltungsdaten ($n Dateien)" || bad "nur $n Dateien"
[ -f $W/t12ziel/Wiederherstellungsbericht.txt ] && ok "Ablauf beendet, kein Hänger" || bad "Ablauf nicht beendet"

echo "== 13. Datenträger ohne Dateisystem (Tiefensuche-Fall) im Explorer: Diagnose statt Absturz"
head -c 33554432 /dev/zero > $W/leer.img
FAULTS="" run --test-explorer "Z:$W/leer.img" 'T:\t13cache' 'T:\t13ziel'
grep -q "Stichprobe" $W/t13cache/rettungs_protokoll.txt && ok "Diagnose im Protokoll" || bad "keine Diagnose"

echo "== 14. BitLocker nach diskpart „clean“: finden, mit Wiederherstellungsschlüssel entsperren"
DATA=$(cd "$(dirname "$0")" && pwd)/data
python3 - $DATA/bitlocker_clean.blk $W/bl.img <<'PY'
import sys, struct
f = open(sys.argv[1], 'rb'); size = struct.unpack('<Q', f.read(8))[0]
out = open(sys.argv[2], 'wb'); out.truncate(size)
while True:
    h = f.read(8)
    if len(h) < 8: break
    out.seek(struct.unpack('<Q', h)[0]); out.write(f.read(4096))
PY
RP=235818-357951-253979-013365-241120-245575-342914-591910
checkbl() {  # $1 = Ordner der entsperrten Partition
python3 - "$1" $DATA/bitlocker_expected.txt <<'PY'
import sys, os
ok = 0; lines = [l.rstrip('\n').split('\t') for l in open(sys.argv[2], encoding='utf-8') if l.strip()]
for rel, size, h in lines:
    p = os.path.join(sys.argv[1], *rel.split('\\'))
    if not os.path.exists(p): print('  fehlt', rel); continue
    b = open(p, 'rb').read(); x = 0xcbf29ce484222325
    for c in b: x = ((x ^ c) * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
    if len(b) == int(size) and '%016x' % x == h: ok += 1
    else: print('  falsch', rel)
sys.exit(0 if ok == len(lines) else 1)
PY
}
FAULTS="" run --alle-wiederherstellen "Z:$W/bl.img" 'T:\t14a'
[ -f $W/t14a/ZWEITE/zweite.txt ] && [ ! -d $W/t14a/Daten ] && ok "ohne Schlüssel: Partition hinter BitLocker gefunden, BitLocker bleibt zu" || bad "ohne Schlüssel falsch"
FAULTS="" run --alle-wiederherstellen "Z:$W/bl.img" 'T:\t14b' --geloeschte --schluessel "$RP"
checkbl $W/t14b/Daten && ok "mit Schlüssel: alle Dateien bitgenau entschlüsselt" || bad "entschlüsselte Dateien falsch"
grep -q "Diese Datei wird gelöscht" "$W/t14b/Gelöschte Dateien/Daten/gelöscht.txt" 2>/dev/null && ok "gelöschte Datei im BitLocker-Laufwerk" || bad "gelöschte Datei fehlt"
META=$(python3 -c "
import struct; d=open('$W/bl.img','rb'); d.seek(16*1048576); b=d.read(512); print(16*1048576+struct.unpack_from('<Q',b,176)[0])")
FAULTS="bad:$META-$((META+4096))" run --test-explorer "Z:$W/bl.img" 'T:\t14cache' 'T:\t14ziel' --schluessel "$RP"
checkbl $W/t14ziel/Daten && ok "Explorer: defekte BitLocker-Verwaltungskopie übersprungen, Dateien bitgenau" || bad "Explorer mit BitLocker falsch"
used=$(du -k $W/t14cache/bl.img | cut -f1); [ $used -lt 20000 ] && ok "Explorer: nur Benötigtes gelesen (${used} KB)" || bad "zu viel gelesen (${used} KB)"

echo "== 15. Explorer-Modus: NTFS mit Dateitabelle direkt am Anfang"
FAULTS="" run --test-explorer "$Z/ntfs_mft_vorn.img" 'T:\t15cache' 'T:\t15ziel'
n=$(find $W/t15ziel/DATEN -type f 2>/dev/null | wc -l); [ "$n" = 9 ] && ok "alle 9 Dateien gefunden und kopiert" || bad "$n statt 9 Dateien"

echo
echo "Ergebnis: $PASS bestanden, $FAIL fehlgeschlagen"
[ $FAIL = 0 ]
