# mkusb.sh <system image> <loader> <out>
set -e
S=$1 L=$2 O=$3; E=$(mktemp)
truncate -s 64M $E; mkfs.fat -F 32 -s 1 -n RENKU-ESP $E >/dev/null
mmd -i $E ::EFI ::EFI/BOOT; mcopy -i $E $L ::EFI/BOOT/BOOTX64.EFI
M=$(( ($(stat -c %s $S) + 1048575) / 1048576 ))
rm -f $O; truncate -s $((M+66))M $O
sgdisk -n1:1M:+64M -t1:ef00 -c1:"RenkuOS EFI" -n2:65M:+${M}M -t2:42465331-3BA3-10F1-802A-4861696B7521 -c2:RenkuOS $O
dd if=$E of=$O bs=1M seek=1 conv=notrunc status=none
dd if=$S of=$O bs=1M seek=65 conv=notrunc status=none; rm $E
