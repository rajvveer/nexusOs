/* A second, independent instance of the ext4 driver (ext4_mount.c).
 *
 * ext4.c and ext4_journal.c keep one volume in file-scope state: the ROOT filesystem. ext4_mount.c compiles both
 * files once more, in one translation unit, with every external name of theirs renamed by this header, so the copy
 * has its own state, block cache and journal and talks to its own device seam (the ext4_dev_* functions defined in
 * ext4_mount.c). The root driver is not touched.
 *
 * Every function or variable with external linkage that ext4.c, ext4_journal.c or ext4_dev.c defines must be listed
 * here: a missing one is a duplicate symbol at link time (add it below, nothing else is needed). */
#ifndef NEXUS_EXT4_SECOND_H
#define NEXUS_EXT4_SECOND_H
/* ext4.c */
#define ext4 ext4b
#define ext4_quarantine_pressure ext4b_quarantine_pressure
#define ext4_after_checkpoint ext4b_after_checkpoint
#define ext4_after_commit ext4b_after_commit
#define ext4_create ext4b_create
#define ext4_create_unlinked ext4b_create_unlinked
#define ext4_fail ext4b_fail
#define ext4_fallocate ext4b_fallocate
#define ext4_file_extents ext4b_file_extents
#define ext4_is_mounted ext4b_is_mounted
#define ext4_is_readonly ext4b_is_readonly
#define ext4_link ext4b_link
#define ext4_link_unlinked ext4b_link_unlinked
#define ext4_log ext4b_log
#define ext4_lookup ext4b_lookup
#define ext4_mount ext4b_mount
#define ext4_mount_pages ext4b_mount_pages
#define ext4_next_event ext4b_next_event
#define ext4_now_ns ext4b_now_ns
#define ext4_poll ext4b_poll
#define ext4_prepare_commit ext4b_prepare_commit
#define ext4_probe ext4b_probe
#define ext4_quarantine_full ext4b_quarantine_full
#define ext4_read ext4b_read
#define ext4_read_dir ext4b_read_dir
#define ext4_refresh ext4b_refresh
#define ext4_release ext4b_release
#define ext4_rename ext4b_rename
#define ext4_rename2 ext4b_rename2
#define ext4_seek_data ext4b_seek_data
#define ext4_xattr_get ext4b_xattr_get
#define ext4_xattr_list ext4b_xattr_list
#define ext4_xattr_set ext4b_xattr_set
#define ext4_setattr ext4b_setattr
#define ext4_statfs ext4b_statfs
#define ext4_sync ext4b_sync
#define ext4_truncate ext4b_truncate
#define ext4_unlink ext4b_unlink
#define ext4_unmount_clean ext4b_unmount_clean
#define ext4_write ext4b_write
/* ext4_journal.c */
#define ext4_bdirty ext4b_bdirty
#define ext4_bforget_range ext4b_bforget_range
#define ext4_bnew ext4b_bnew
#define ext4_bread ext4b_bread
#define ext4_brelse ext4b_brelse
#define ext4_cache_drop ext4b_cache_drop
#define ext4_cache_free_buffers ext4b_cache_free_buffers
#define ext4_cache_init ext4b_cache_init
#define ext4_checkpoint ext4b_checkpoint
#define ext4_crc32c ext4b_crc32c
#define ext4_journal_idle ext4b_journal_idle
#define ext4_journal_idle_at ext4b_journal_idle_at
#define ext4_journal_load_extents ext4b_journal_load_extents
#define ext4_journal_present ext4b_journal_present
#define ext4_test_poweroff_after_commits ext4b_test_poweroff_after_commits
#define ext4_txn_active ext4b_txn_active
#define ext4_txn_age_ns ext4b_txn_age_ns
#define ext4_txn_begin ext4b_txn_begin
#define ext4_txn_blocks ext4b_txn_blocks
#define ext4_txn_commit ext4b_txn_commit
#define ext4_txn_end ext4b_txn_end
/* ext4_dev.c (the device seam: ext4_mount.c defines the second instance's) */
#define ext4_dev_find ext4b_dev_find
#define ext4_dev_flush ext4b_dev_flush
#define ext4_dev_partition ext4b_dev_partition
#define ext4_dev_read ext4b_dev_read
#define ext4_dev_readonly ext4b_dev_readonly
#define ext4_dev_sectors ext4b_dev_sectors
#define ext4_dev_write ext4b_dev_write
#endif
