#!/bin/bash
# Erzeugt kleine Test-Datenträger (exFAT/MBR, FAT32, FAT16, NTFS/GPT) für test_fs.
# Braucht Linux mit root, exfat-fuse, ntfs-3g, mtools, sfdisk. Ergebnis: tests/data/*.blk
set -e
cd "$(dirname "$0")"
W=$(mktemp -d); OUT=$PWD/data; mkdir -p $OUT
export LC_ALL=C.UTF-8 MTOOLS_SKIP_CHECK=1
pattern() {  # Datei mit Prüfmuster: Byte i = (fnv(name) + i*131) & 255
python3 - "$1" "$2" <<'PY'
import sys
path, size = sys.argv[1], int(sys.argv[2])
name = path.split('/')[-1].encode('utf-8')
h = 2166136261
for c in name: h = ((h ^ c) * 16777619) & 0xffffffff
open(path,'wb').write(bytes(((h + i*131) & 255) for i in range(size)))
PY
}
fill() {
  M=$1
  mkdir -p "$M/DCIM/100CANON" "$M/Urlaub Köln/Tag 1" "$M/Dokumente" "$M/a/b/c"
  pattern "$M/DCIM/100CANON/IMG_0001.JPG" 70000
  pattern "$M/DCIM/100CANON/IMG_0002.JPG" 33333
  pattern "$M/DCIM/100CANON/GELOESCHT.JPG" 45000
  pattern "$M/Urlaub Köln/Tag 1/Strand äöü ß – langer Name.jpg" 123457
  pattern "$M/Dokumente/notiz.txt" 100
  pattern "$M/Dokumente/leer.txt" 0
  pattern "$M/a/b/c/tief.pdf" 5000
  pattern "$M/frag1.bin" 20000; pattern "$M/frag2.bin" 20000; rm "$M/frag1.bin"
  pattern "$M/zerstueckelt.mov" 60000
  sync
  rm "$M/DCIM/100CANON/GELOESCHT.JPG"; sync
}
tosparse() { python3 - "$1" "$2" <<'PY'
import sys, struct
d = open(sys.argv[1],'rb').read(); out = open(sys.argv[2],'wb')
out.write(struct.pack('<Q', len(d)))
for o in range(0, len(d), 4096):
    blk = d[o:o+4096]
    if blk.strip(b'\0'): out.write(struct.pack('<Q', o)); out.write(blk.ljust(4096, b'\0'))
PY
}
cd $W; mkdir mnt
# exFAT mit MBR (wie eine SD-Karte)
truncate -s 6M ex.img; printf 'label: dos\nstart=2048, type=7\n' | sfdisk -q ex.img
L=$(losetup -f --show -o 1048576 ex.img); mkfs.exfat -q -L SDKARTE $L >/dev/null
mount.exfat-fuse $L mnt; fill mnt; fusermount3 -u mnt; sleep 1; losetup -d $L; tosparse ex.img $OUT/exfat_mbr.blk
# NTFS mit GPT
truncate -s 10M nt.img; printf 'label: gpt\nstart=2048, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7\n' | sfdisk -q nt.img
L=$(losetup -f --show -o 1048576 nt.img); mkfs.ntfs -q -F -f -L WINDOWS $L >/dev/null 2>&1
ntfs-3g $L mnt; fill mnt; fusermount3 -u mnt; sleep 1; losetup -d $L; tosparse nt.img $OUT/ntfs_gpt.blk
# FAT16 und FAT32 ohne Partitionstabelle (über mtools befüllt)
for T in 16 32; do
  S=6M; [ $T = 32 ] && S=34M
  truncate -s $S f$T.img; mkfs.vfat -F $T -n USBSTICK f$T.img >/dev/null 2>&1 || mkfs.vfat -F $T -s 1 -n USBSTICK f$T.img >/dev/null
  rm -rf src; mkdir src; fill src
  pattern src/GELOESCHT.JPG 45000
  mcopy -s -i f$T.img src/* ::/; mdel -i f$T.img ::/GELOESCHT.JPG
  tosparse f$T.img $OUT/fat$T.blk
done
rm -rf $W; ls -la $OUT
