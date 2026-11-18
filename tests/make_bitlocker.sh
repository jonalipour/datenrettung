#!/bin/bash
# Erzeugt tests/data/bitlocker_clean.blk: eine Festplatte nach "clean" (keine Partitionstabelle)
# mit einem BitLocker-Laufwerk (XTS-AES 128, NTFS mit Dateien und einer gelöschten Datei) bei 16 MB
# und einer FAT16-Partition dahinter.
#
# Der BitLocker-Kopf (Verwaltungsdaten, Schlüssel) stammt aus den unter Windows erzeugten
# Testabbildern von cryptsetup (https://gitlab.com/cryptsetup/cryptsetup, tests/bitlk-images,
# GPL-2.0). Mit dem bekannten Wiederherstellungsschlüssel wird ein eigenes NTFS hineinverschlüsselt.
# Braucht Linux mit root, ntfs-3g, mkntfs, mtools, ImageMagick, g++.
set -e
cd "$(dirname "$0")"
W=$(mktemp -d); OUT=$PWD/data; mkdir -p "$OUT"
export LC_ALL=C.UTF-8 MTOOLS_SKIP_CHECK=1
RP=235818-357951-253979-013365-241120-245575-342914-591910   # aus images.conf von cryptsetup

g++ -O2 -std=c++17 -o "$W/fs_tool" fs_tool.cpp ../src/rescue_core.cpp ../src/fs/*.cpp
curl -sSfL -o "$W/bitlk.tar.xz" https://gitlab.com/cryptsetup/cryptsetup/-/raw/main/tests/bitlk-images.tar.xz
tar -C "$W" -xJf "$W/bitlk.tar.xz" bitlk-images/bitlk-aes-xts-128.img

# Klartext-NTFS mit Dateien
truncate -s 104857600 "$W/plain.img"
mkntfs -F -Q -q -s 512 -c 4096 -L Daten "$W/plain.img" 2>/dev/null
mkdir "$W/mnt"; ntfs-3g "$W/plain.img" "$W/mnt"
mkdir -p "$W/mnt/Eigene Bilder/Urlaub 2023" "$W/mnt/Dokumente"
convert -size 800x600 plasma:fractal -quality 85 "$W/mnt/Eigene Bilder/Urlaub 2023/Strand.jpg"
python3 - "$W/mnt/" <<'PY'
import random, sys
random.seed(7); M = sys.argv[1]
open(M + 'Dokumente/Steuer 2023 – Übersicht.txt', 'w').write(''.join('Zeile %d: Beleg %d EUR\n' % (i, random.randint(1, 999)) for i in range(4000)))
open(M + 'Dokumente/groß.bin', 'wb').write(bytes(random.getrandbits(8) for _ in range(1200 * 1024 + 123)))
open(M + 'gelöscht.txt', 'w').write('Diese Datei wird gelöscht\n' * 300)
PY
sync; rm "$W/mnt/gelöscht.txt"; sync
# Erwartete Dateien: Pfad, Größe, FNV-1a-64 (wie in test_fs)
python3 - "$W/mnt" > "$OUT/bitlocker_expected.txt" <<'PY'
import os, sys
root = sys.argv[1]
for d, _, fs in sorted(os.walk(root)):
    for f in sorted(fs):
        p = os.path.join(d, f); b = open(p, 'rb').read(); h = 0xcbf29ce484222325
        for c in b: h = ((h ^ c) * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
        print('%s\t%d\t%016x' % (os.path.relpath(p, root).replace('/', '\\'), len(b), h))
PY
fusermount -u "$W/mnt"

"$W/fs_tool" "$W/bitlk-images/bitlk-aes-xts-128.img" bitlocker-fill "$RP" "$W/plain.img" "$W/vol.img"

# zweite Partition (FAT16) hinter dem BitLocker-Laufwerk
truncate -s 16M "$W/fat.img"; mkfs.fat -F 16 -n ZWEITE "$W/fat.img" >/dev/null
echo "Datei auf der zweiten Partition" > "$W/zweite.txt"; mcopy -i "$W/fat.img" "$W/zweite.txt" ::/zweite.txt

python3 - "$W" "$OUT/bitlocker_clean.blk" <<'PY'
import sys, struct
W = sys.argv[1]; MB = 1 << 20
vol = open(W + '/vol.img', 'rb').read(); fat = open(W + '/fat.img', 'rb').read()
d = bytearray(16 * MB + len(vol) + MB + len(fat) + MB)   # Platte nach "clean": keine Tabelle
d[16 * MB:16 * MB + len(vol)] = vol
o = 16 * MB + len(vol) + MB; d[o:o + len(fat)] = fat
out = open(sys.argv[2], 'wb'); out.write(struct.pack('<Q', len(d)))
for o in range(0, len(d), 4096):
    blk = bytes(d[o:o + 4096])
    if blk.strip(b'\0'): out.write(struct.pack('<Q', o)); out.write(blk)
PY
rm -rf "$W"
ls -la "$OUT/bitlocker_clean.blk"
