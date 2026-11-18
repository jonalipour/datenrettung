#!/bin/bash
# Erzeugt die Testabbilder für tests/e2e_wine.sh:
#   sd.img   exFAT mit MBR (256 MB, "SDKARTE"), 134 Dateien + 1 gelöschtes Foto
#   hdd.img  NTFS mit GPT (64 MB, "WINDOWS"), mit Umlauten und NTFS-komprimiertem Ordner
#   fat.img  FAT32 ohne Partitionstabelle (128 MB, "USBSTICK"), gleiche Dateien wie sd.img
#   ref_exfat/ ref_ntfs/ deleted_exfat/  die Originaldateien zum Vergleichen
# Aufruf (als root, braucht exfat-fuse, ntfs-3g, attr, mtools, sfdisk, ImageMagick):
#   tests/make_e2e_images.sh <zielordner>
set -e
OUT=$(realpath "${1:?Zielordner fehlt}"); mkdir -p "$OUT"
W=$(mktemp -d)
export LC_ALL=C.UTF-8 MTOOLS_SKIP_CHECK=1

# Dateibaum: Fotos (echte JPEGs), Dokumente, Musik, tiefe Ordner, Umlaute, leerer Ordner "Steuer"
R=$OUT/ref_exfat; mkdir -p "$R"
mkdir -p "$R/DCIM/100CANON" "$R/Dokumente/Briefe" "$R/Musik/Alben/Live 2019" "$R/Urlaub Köln 2024/Tag 1" "$R/a/b/c/d/e" "$R/Steuer"
for i in $(seq 1 40); do
  n=$(printf "%04d" $i)
  convert -size $((320 + i * 8))x240 plasma:fractal -quality 90 "$R/DCIM/100CANON/IMG_$n.JPG"
done
python3 - "$R" <<'PY'
import os, random, sys
R = sys.argv[1]; random.seed(42)
def text(p, n):
    open(p, 'w').write(''.join('Zeile %d von %s: %s\n' % (i, os.path.basename(p), 'äöü ß ' * (i % 5)) for i in range(n)))
def rnd(p, n):
    open(p, 'wb').write(random.randbytes(n))
for i in range(30): text('%s/Dokumente/Notiz %02d.txt' % (R, i), 50 + i * 40)
for i in range(20): text('%s/Dokumente/Briefe/Brief an Müller %02d.txt' % (R, i), 300 + i * 10)
for i in range(20): rnd('%s/Musik/Alben/Live 2019/Titel %02d.mp3' % (R, i), 400000 + i * 37000)
for i in range(10): rnd('%s/Urlaub Köln 2024/Tag 1/Video %02d.mov' % (R, i), 900000 + i * 101)
for i in range(14): text('%s/a/b/c/d/e/tief %02d.txt' % (R, i), 10 + i)
rnd('%s/Urlaub Köln 2024/Tag 1/großes Archiv.zip' % R, 5 * 1024 * 1024 + 7)
PY
mkdir -p "$OUT/deleted_exfat"
convert -size 640x480 plasma:fractal -quality 92 "$OUT/deleted_exfat/IMG_0003.JPG"
# im Abbild liegt das gelöschte Foto an Stelle von IMG_0003 (wird zuletzt gelöscht)
mv "$R/DCIM/100CANON/IMG_0003.JPG" "$W/ignored.jpg"

fill() {  # $1 = eingehängtes Dateisystem
  cp -r "$R/." "$1/"
  cp "$OUT/deleted_exfat/IMG_0003.JPG" "$1/DCIM/100CANON/IMG_0003.JPG"
  sync; rm "$1/DCIM/100CANON/IMG_0003.JPG"; sync
}

mkdir "$W/mnt"
# exFAT mit MBR (wie eine SD-Karte)
truncate -s 256M "$OUT/sd.img"; printf 'label: dos\nstart=2048, type=7\n' | sfdisk -q "$OUT/sd.img"
L=$(losetup -f --show -o 1048576 --sizelimit $((255 * 1048576)) "$OUT/sd.img"); mkfs.exfat -q -L SDKARTE "$L" >/dev/null
mount.exfat-fuse "$L" "$W/mnt"; fill "$W/mnt"; fusermount3 -u "$W/mnt"; sleep 1; losetup -d "$L"

# FAT32 ohne Partitionstabelle (USB-Stick), gleiche Dateien
truncate -s 128M "$OUT/fat.img"; mkfs.vfat -F 32 -n USBSTICK "$OUT/fat.img" >/dev/null
mcopy -s -i "$OUT/fat.img" "$R"/* ::/
mcopy -i "$OUT/fat.img" "$OUT/deleted_exfat/IMG_0003.JPG" ::/DCIM/100CANON/IMG_0003.JPG; mdel -i "$OUT/fat.img" ::/DCIM/100CANON/IMG_0003.JPG

# NTFS mit GPT, Umlaute und komprimierter Ordner
N=$OUT/ref_ntfs; mkdir -p "$N/Urlaub Köln 2024/Tag 1" "$N/Dokumente" "$N/komprimiert"
convert -size 1600x1200 plasma:fractal -quality 95 "$N/Urlaub Köln 2024/Tag 1/Strand ÄÖÜ äöü ß.jpg"
python3 - "$N" <<'PY'
import sys, random
N = sys.argv[1]; random.seed(3)
open(N + '/komprimiert/text.txt', 'w').write(''.join('Gut komprimierbarer Text, Zeile %d\n' % i for i in range(20000)))
open(N + '/Dokumente/Rechnung 2024.txt', 'w').write('Rechnung Nr. 4711\n' * 200)
open(N + '/Dokumente/Daten.bin', 'wb').write(random.randbytes(300000))
PY
truncate -s 64M "$OUT/hdd.img"; printf 'label: gpt\nstart=2048, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7\n' | sfdisk -q "$OUT/hdd.img"
L=$(losetup -f --show -o 1048576 --sizelimit $((62 * 1048576)) "$OUT/hdd.img"); mkfs.ntfs -q -F -f -L WINDOWS "$L" >/dev/null 2>&1
ntfs-3g -o compression "$L" "$W/mnt"
mkdir "$W/mnt/komprimiert"; setfattr -n system.ntfs_attrib_be -v 0x00000810 "$W/mnt/komprimiert"
cp -r "$N/." "$W/mnt/"
sync; fusermount3 -u "$W/mnt"; sleep 1; losetup -d "$L"
# NTFS mit Dateitabelle direkt am Anfang (Explorer-Modus fand hier früher keine Dateien)
truncate -s 100M "$W/v.img"; mkntfs -F -Q -q -s 512 -c 4096 -L DATEN "$W/v.img" 2>/dev/null
ntfs-3g "$W/v.img" "$W/mnt"; mkdir -p "$W/mnt/Bilder"
cp "$R"/DCIM/100CANON/IMG_000[1-9].JPG "$W/mnt/Bilder/"; cp "$N/Dokumente/Rechnung 2024.txt" "$W/mnt/"
sync; fusermount3 -u "$W/mnt"; sleep 1
python3 - "$W/v.img" "$OUT/ntfs_mft_vorn.img" <<'PY'
import sys, struct
v = open(sys.argv[1], 'rb').read(); d = bytearray(1 << 20) + bytearray(v) + bytearray(1 << 20)
d[446:462] = bytes([0, 0, 0, 0, 7, 0, 0, 0]) + struct.pack('<II', 2048, len(v) // 512); d[510:512] = b'\x55\xaa'
open(sys.argv[2], 'wb').write(d)
PY
rm -rf "$W"
echo "Testabbilder in $OUT"; ls -la "$OUT"
