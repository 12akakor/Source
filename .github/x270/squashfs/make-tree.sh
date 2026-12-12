# Test images only: the tree that goes into the SquashFS test images.
# Builds the test tree: sizes around block and fragment borders, sparse,
# empty, symlinks, deep and wide directories, odd names.
set -e
T=$1; rm -rf $T; mkdir -p $T
cd $T
: > empty
echo "Hello from SquashFS" > hello.txt
head -c 4095 /dev/urandom > b4095; head -c 4096 /dev/urandom > b4096
head -c 131071 /dev/urandom > b131071; head -c 131072 /dev/urandom > b131072
head -c 131073 /dev/urandom > b131073
head -c 3000000 /dev/urandom > big-random
yes "compressible text line for squashfs" | head -c 5000000 > big-text
truncate -s 10M sparse; printf 'end' >> sparse
mkdir -p deep/a/b/c/d/e/f/g/h/i/j && echo deep > deep/a/b/c/d/e/f/g/h/i/j/file
mkdir wide; for i in $(seq 1 1200); do echo $i > wide/file-$i; done
ln -s hello.txt link-to-hello; ln -s deep/a/b/c link-to-dir; ln -s /nonexistent dangling
ln -s ../hello.txt deep/up-link
mkdir emptydir; echo "spaces" > "name with spaces"; echo x > "$(printf 'n%.0s' $(seq 1 255))"
echo hard > hard1; ln hard1 hard2
chmod 600 b4095; chmod 755 hello.txt
# extended attributes: plain Linux ones, Haiku ones in the build tools'
# "user.haiku." form (type in the first 4 bytes, little endian), a value
# shared by two files (stored out of line), a large value and a long name
setfattr -n user.comment -v "hello attr" hello.txt
setfattr -n user.haiku.BEOS:TYPE -v 0x534d494d746578742f706c61696e00 hello.txt
setfattr -n user.haiku.BEOS:TYPE -v 0x534d494d746578742f706c61696e00 b4095
big=0x$(head -c 3000 /dev/urandom | od -An -tx1 -v | tr -d ' \n')
setfattr -n user.big -v $big b4096
setfattr -n user.big -v $big b131071
setfattr -n user.$(printf 'a%.0s' $(seq 1 200)) -v long-name b131073
setfattr -n user.haiku.dir:note -v 0x52545343646972 deep/a
