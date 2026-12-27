#!/bin/bash
# Images for test-vfs.sh: the same files as ISO 9660 and as UDF.
set -e
cd "$(dirname "$0")"
rm -rf out && mkdir -p out/tree && cd out
head -c 100 /dev/urandom > tree/small
head -c 4097 /dev/urandom > tree/page1
head -c 7000001 /dev/urandom > tree/large
yes text | head -c 300000 > tree/text
(cd tree && sha256sum -- * > sha256)
genisoimage -quiet -R -o iso9660.img tree
genisoimage -quiet -udf -R -o udf.img tree
truncate -s 60M fat.img
mkfs.vfat -F 32 fat.img
truncate -s 60M ntfs.img
mkfs.ntfs -q -F ntfs.img
rm -rf tree
gzip ./*.img
cp ../test-vfs.sh .
ls -la
