#!/usr/bin/busybox sh
export PATH=/usr/bin:/usr/sbin
/usr/bin/busybox --install -s /usr/bin || exit 1
mount -t devtmpfs devtmpfs /dev
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t tmpfs tmpfs /run
mkdir -p /run/user/1000 /run/wpa_supplicant /var/lib/misc /var/run /dev/shm /dev/pts
mount -t devpts devpts /dev/pts
mount -t tmpfs tmpfs /dev/shm
chmod 1777 /tmp /dev/shm
chmod 700 /run/user/1000 /run/wpa_supplicant
echo 'root:x:0:0:root:/root:/bin/sh' >/etc/passwd
echo 'nexus:x:1000:1000:Nexus:/home/nexus:/bin/sh' >>/etc/passwd
echo 'nexus:x:1000:' >/etc/group
chown 1000:1000 /home/nexus /run/user/1000
export HOME=/home/nexus XDG_RUNTIME_DIR=/run/user/1000
ip link set lo up
. /load-drivers
cd /run
glslang -V /triangle.vert -o triangle.vert.spv && glslang -V /triangle.frag -o triangle.frag.spv || echo 'Shader compile failed'
glslang -V /sky.vert -o sky.vert.spv && glslang -V /sky.frag -o sky.frag.spv || echo 'Sky shader compile failed'
icds=/usr/share/vulkan/icd.d
export VK_DRIVER_FILES=$icds/radeon_icd.json:$icds/nouveau_icd.json
export NEXUS_VULKAN_SKY=1 NEXUS_LINUX_INPUT=1 NEXUS_EXTERNAL_NETWORK=1
cat >/usr/bin/start-aurora <<'EOF'
#!/bin/sh
chown 1000:1000 /dev/dri/* /dev/fb0 /dev/input/event* 2>/dev/null
cd /home/nexus
exec su -s /bin/sh -c 'exec desktop --aurora /bin/aurora-app home' nexus
EOF
chmod 755 /usr/bin/start-aurora
if grep -qw 'nexus.test' /proc/cmdline; then
    export VK_DRIVER_FILES=$icds/lvp_icd.json
    if nexus-gpu; then
        echo 'Unexpected hardware match on CPU'
        poweroff -f
    fi
    echo 'CPU excluded from hardware results'
    timeout 50 nexus-gpu --software || echo 'Vulkan test failed'
    . /load-simulation
    timeout 35 nexus-wifi simulate || echo 'Wi-Fi simulation failed'
    if grep -qw 'nexus.demo' /proc/cmdline; then
        start-aurora
    else
        start-aurora &
        sleep 6
    fi
    poweroff -f
    exit 1
fi
timeout 60 nexus-gpu || echo 'No validated hardware graphics result'
echo 'Use nexus-wifi status or nexus-wifi connect wlan0 /run/private.conf'
echo 'Run start-aurora to launch the desktop'
while true; do setsid cttyhack sh; sleep 1; done
