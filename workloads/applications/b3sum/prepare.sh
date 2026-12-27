#!/bin/bash
set -euo pipefail
umask 022
export LC_ALL=C TZ=UTC
export PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin

if [[ $# != 1 || $EUID == 0 ]]; then
    echo "Run as an ordinary user with a new directory on ext4" >&2
    exit 1
fi
mkdir -- "$1"
cd -- "$1"
test "$(findmnt -n -o FSTYPE -T .)" = ext4
mkdir -p home rootfs/{bin,etc,dev,sys,proc,tmp,usr/bin,usr/sbin}
cp /bin/busybox rootfs/bin/
for app in sh ls cp cat mkdir rm echo mount grep uname; do
    ln -s busybox rootfs/bin/"$app"
done
cp /etc/os-release rootfs/etc/
truncate -s 256M rootfs.img
mkfs.ext4 -q -F -d rootfs rootfs.img
e2fsck -fn rootfs.img
stat -c '%n size=%s blocks=%b' rootfs.img
b3sum rootfs.img > manifest
sha256sum rootfs.img "$(command -v b3sum)" manifest "$(command -v mkfs.ext4)" \
    rootfs/bin/busybox rootfs/etc/os-release > inputs.sha256
