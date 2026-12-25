export HAIKU_REVISION=hrev60072+4306 HAIKU_IMAGE_LABEL=RenkuOS RENKUOS_BUILD=beelink-test PATH=/home/user/tc/bin:$PATH
cd /home/user/full/gen
[ -f build/BuildConfig ] || ../configure --cross-tools-prefix /home/user/gen/cross-tools-arm64/bin/aarch64-unknown-haiku- --distro-compatibility default --no-downloads
jam -j4 "$@"
