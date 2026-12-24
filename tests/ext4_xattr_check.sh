dumpe2fs -h $D 2>&1 | grep -i -E 'features|Inode size'
debugfs -R "ea_list /xattr-keep" $D 2>&1 | sed 's/^/LXV EA file /'
debugfs -R "ea_list /xattr-keep-dir" $D 2>&1 | sed 's/^/LXV EA dir /'
mount -t ext4 -o ro $D /mnt && echo "LXV MOUNTED $(cat /mnt/xattr-keep)" || echo "LXV MOUNT FAILED"
umount /mnt
fsck_n
