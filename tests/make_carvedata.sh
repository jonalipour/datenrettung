#!/bin/bash
# Erzeugt tests/data/carve.blk: Datenträger ohne Dateisystem mit verstreuten Dateien
# (für die Tiefensuche) und carve_expected.txt (Endung, Größe, Prüfsumme).
# Braucht ffmpeg, ImageMagick (convert), python3.
set -e
cd "$(dirname "$0")"
W=$(mktemp -d)
convert -size 640x480 plasma:orange-blue -quality 85 $W/a.jpg
convert -size 300x200 gradient:red-yellow $W/b.png
convert -size 120x80 gradient:green-white $W/c.gif
convert -size 200x150 plasma: $W/d.pdf
ffmpeg -loglevel error -f lavfi -i testsrc=duration=1:size=160x120:rate=10 -pix_fmt yuv420p $W/e.mp4
ffmpeg -loglevel error -f lavfi -i testsrc=duration=1:size=160x120:rate=10 -pix_fmt yuv420p $W/f.mov
ffmpeg -loglevel error -f lavfi -i testsrc=duration=1:size=160x120:rate=10 $W/g.mkv
ffmpeg -loglevel error -f lavfi -i sine=frequency=440:duration=2 -id3v2_version 3 -metadata title=Test $W/h.mp3
ffmpeg -loglevel error -f lavfi -i sine=frequency=440:duration=1 $W/i.wav
python3 - "$W" <<'PY'
import sys, zipfile, struct, random, os
W = sys.argv[1]
# Word-Datei
with zipfile.ZipFile(W + '/j.docx', 'w') as z:
    z.writestr('[Content_Types].xml', '<Types/>')
    z.writestr('word/document.xml', '<w:document>Hallo Rettung</w:document>')
# JPEG mit EXIF-Aufnahmedatum 2024:07:01 15:30:12
jpg = open(W + '/a.jpg', 'rb').read()
date = b'2024:07:01 15:30:12\0'
tiff = bytearray(b'II*\0' + struct.pack('<I', 8))
ifd0 = struct.pack('<H', 1) + struct.pack('<HHII', 0x8769, 4, 1, 26) + struct.pack('<I', 0)
exif = struct.pack('<H', 1) + struct.pack('<HHII', 0x9003, 2, 20, 44) + struct.pack('<I', 0)
tiff += ifd0 + exif + date
app1 = b'Exif\0\0' + bytes(tiff)
jpg2 = jpg[:2] + b'\xFF\xE1' + struct.pack('>H', len(app1) + 2) + app1 + jpg[2:]
open(W + '/k.jpg', 'wb').write(jpg2)
files = ['a.jpg', 'k.jpg', 'b.png', 'c.gif', 'd.pdf', 'e.mp4', 'f.mov', 'g.mkv', 'h.mp3', 'i.wav', 'j.docx']
random.seed(7)
size = 24 * 1024 * 1024
img = bytearray(size)
pos = 1024 * 1024
exp = []
for f in files:
    d = open(W + '/' + f, 'rb').read()
    # etwas Datenmüll davor
    junk = os.urandom(random.randint(1, 8) * 512)
    img[pos:pos + len(junk)] = junk
    pos += len(junk)
    img[pos:pos + len(d)] = d
    h = 0xcbf29ce484222325
    for c in d: h = ((h ^ c) * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
    exp.append('%s %d %016x' % (f.split('.')[1], len(d), h))
    pos += (len(d) + 511) // 512 * 512 + random.randint(0, 4) * 512
open('data/carve_expected.txt', 'w').write('\n'.join(exp) + '\n')
out = open('data/carve.blk', 'wb')
out.write(struct.pack('<Q', size))
for o in range(0, size, 4096):
    blk = img[o:o+4096]
    if any(blk): out.write(struct.pack('<Q', o)); out.write(bytes(blk))
PY
rm -rf $W
ls -la data/carve*; cat data/carve_expected.txt
