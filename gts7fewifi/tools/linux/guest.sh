#!/bin/bash
[[ $$ == 1 && -b /dev/vdb && -e /dev/ttyAMA0 ]] || exit 2
set -euo pipefail
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
mount -t proc proc /proc
mount -t sysfs sysfs /sys
export LC_ALL=C
date -s @1798194000
for folder in /tmp /mnt /run /var; do mount -t tmpfs tmpfs "$folder"; done
mkdir -p /mnt/stateful_partition /dev/shm /dev/pts
mount -t devpts devpts /dev/pts
mount -t tmpfs tmpfs /dev/shm
mount /dev/vda1 /mnt/stateful_partition
cd /mnt/stateful_partition
mkdir work
cd work
tar -xf /dev/vdc
echo 'Unpacking base'
mkdir debian
tar --numeric-owner -C debian -xJf trixie.tar.xz
mv archive debian/repo
cd debian
for folder in dev sys; do mount --rbind /$folder "$folder"; mount --make-rslave "$folder"; done
mount -t proc proc proc
mount -t tmpfs tmpfs run
mv etc/apt/sources.list etc/apt/sources.list.online
echo 'deb file:/repo trixie main' >etc/apt/sources.list
printf '#!/bin/sh\nexit 101\n' >usr/sbin/policy-rc.d
chmod 755 usr/sbin/policy-rc.d
rm -f etc/resolv.conf
touch etc/resolv.conf
chroot . /bin/bash -se <<'INSTALL'
export DEBIAN_FRONTEND=noninteractive LC_ALL=C.UTF-8
apt-get -o Acquire::Languages=none -o Acquire::By-Hash=no -o Acquire::Retries=0 update
packages=(python3 sudo locales dbus ca-certificates curl mesa-vulkan-drivers libegl-mesa0 libgl1-mesa-dri xwayland openbox pulseaudio pulseaudio-utils alsa-utils xdg-utils fonts-wqy-zenhei wayland-utils vulkan-tools mesa-utils mousepad xauth x11-utils openssh-sftp-server usbutils)
apt-get -y install --no-install-recommends "${packages[@]}"
ln -s /run/cros/libcras.so /usr/lib/aarch64-linux-gnu/libcras.so
cat >/etc/asound.conf <<'ALSA'
pcm_type.cras { lib "/run/cros/libasound_module_pcm_cras.so" }
pcm.cras { type cras }
pcm.!default { type plug slave.pcm "cras" }
ALSA
printf 'en_US.UTF-8 UTF-8\nzh_CN.UTF-8 UTF-8\n' >/etc/locale.gen
locale-gen
apt-get clean
python3 -c 'import os; print(os.uname())'
INSTALL
umount run proc
for folder in sys dev; do umount -R "$folder"; done
if grep -F '/mnt/stateful_partition/work/debian/' /proc/mounts; then exit 1; fi
mv etc/apt/sources.list.online etc/apt/sources.list
sed -i 's@http://deb.debian.org/@https://deb.debian.org/@g' etc/apt/sources.list
rm -f usr/sbin/policy-rc.d var/cache/apt/*.bin etc/.resolv.conf.systemd-resolved.bak
rm -rf repo var/lib/apt/lists/*
truncate -s0 etc/machine-id
du -sh .
tar --numeric-owner --sort=name --format=gnu -cf - . | tee /dev/vdd | wc -c
echo 'ARCHIVE_READY'
