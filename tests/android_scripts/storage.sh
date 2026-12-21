# tests/test_x64_android.py --actions T:sh:storage.sh (as root inside the container): what each view sees
echo "== /dev/snd"; ls -ln /dev/snd
id audioserver 2>&1
for name in vold zygote64 com.android.providers.media.module; do
  for p in $(pidof $name); do
    echo "== $name $p mounts"; grep -E "storage|pass_through|mnt/user|fuse" /proc/$p/mountinfo
  done
done
for p in $(pidof com.android.providers.media.module); do
  echo "== MediaProvider $p sees"; ls -la /proc/$p/root/storage/emulated/ /proc/$p/root/storage/emulated/0/Android 2>&1 | head -20
done
echo "== root view"; ls -la /mnt/pass_through/0/emulated/ /mnt/user/0/emulated/ /data/media/0/Android 2>&1 | head -20
