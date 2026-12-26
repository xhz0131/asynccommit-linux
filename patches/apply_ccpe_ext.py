#!/usr/bin/env python3
"""
Apply lightweight sysfs evaluation extensions on top of unified AsyncCommit Linux 7.3.9 tree
(asynccommit_linux7_3_9.patch):
  1. /sys/kernel/async_commit/prealloc_blks (0 = adaptive 4..512, >0 = fixed blks)
  2. /sys/kernel/async_commit/trim_enable   (1 = close() trim enabled, 0 = disabled)
  3. /sys/kernel/async_commit/max_waiters   (adaptive single-mount waiter backpressure cap)
"""
from pathlib import Path


def patch_file(path: str, old: str, new: str):
    p = Path(path)
    text = p.read_text()
    if new in text:
        print(f"Already patched: {path}")
        return
    assert old in text, f"Target not found in {path}:\n{old}"
    p.write_text(text.replace(old, new, 1))
    print(f"Patched: {path}")


# 1. include/linux/async_commit.h
patch_file(
    "include/linux/async_commit.h",
    "extern int async_commit_mode;\n",
    "extern int async_commit_mode;\n"
    "extern int async_commit_prealloc_blks;\n"
    "extern int async_commit_trim_enable;\n"
    "extern int async_commit_max_waiters;\n",
)

# 2. fs/ext4/fast_commit.c (runtime tunable adaptive waiter cap)
patch_file(
    "fs/ext4/fast_commit.c",
    "\tint max_w = EXT4_FC_ASYNC_MAX_WAITERS;\n",
    "\tint max_w = READ_ONCE(async_commit_max_waiters);\n",
)

# 3. fs/ext4/file.c (gate close() trim on async_commit_trim_enable)
patch_file(
    "fs/ext4/file.c",
    "\tif ((filp->f_mode & FMODE_WRITE) &&\n"
    "\t    (atomic_read(&inode->i_writecount) == 1) &&\n"
    "\t    ext4_test_inode_state(inode, EXT4_STATE_ASYNC_PREALLOC)) {",
    "\tif ((filp->f_mode & FMODE_WRITE) &&\n"
    "\t    (atomic_read(&inode->i_writecount) == 1) &&\n"
    "\t    READ_ONCE(async_commit_trim_enable) &&\n"
    "\t    ext4_test_inode_state(inode, EXT4_STATE_ASYNC_PREALLOC)) {",
)

# 4. fs/ext4/inode.c (support fixed vs adaptive preallocation window)
patch_file(
    "fs/ext4/inode.c",
    "\t\text4_lblk_t cur_blks =\n"
    "\t\t\t(ext4_lblk_t)(i_size_read(inode) >> inode->i_blkbits);\n"
    "\t\tunsigned int target = 4;\n\n"
    "\t\tif (cur_blks >= 512)\n"
    "\t\t\ttarget = 512;\n"
    "\t\telse if (cur_blks >= 4)\n"
    "\t\t\ttarget = min_t(unsigned int, 512U,\n"
    "\t\t\t\t       (unsigned int)roundup_pow_of_two(cur_blks));\n",
    "\t\tint fixed_blks = READ_ONCE(async_commit_prealloc_blks);\n"
    "\t\tunsigned int target = 4;\n\n"
    "\t\tif (fixed_blks > 0) {\n"
    "\t\t\ttarget = (unsigned int)fixed_blks;\n"
    "\t\t} else {\n"
    "\t\t\text4_lblk_t cur_blks =\n"
    "\t\t\t\t(ext4_lblk_t)(i_size_read(inode) >> inode->i_blkbits);\n"
    "\t\t\tif (cur_blks >= 512)\n"
    "\t\t\t\ttarget = 512;\n"
    "\t\t\telse if (cur_blks >= 4)\n"
    "\t\t\t\ttarget = min_t(unsigned int, 512U,\n"
    "\t\t\t\t\t       (unsigned int)roundup_pow_of_two(cur_blks));\n"
    "\t\t}\n",
)

# 5. io_uring/sync.c (export vars and sysfs knobs)
patch_file(
    "io_uring/sync.c",
    "int async_commit_mode = 1;\nEXPORT_SYMBOL_GPL(async_commit_mode);\n",
    "int async_commit_mode = 1;\nEXPORT_SYMBOL_GPL(async_commit_mode);\n\n"
    "int async_commit_prealloc_blks = 0;\nEXPORT_SYMBOL_GPL(async_commit_prealloc_blks);\n\n"
    "int async_commit_trim_enable = 1;\nEXPORT_SYMBOL_GPL(async_commit_trim_enable);\n\n"
    "int async_commit_max_waiters = EXT4_FC_ASYNC_MAX_WAITERS;\n"
    "EXPORT_SYMBOL_GPL(async_commit_max_waiters);\n",
)

patch_file(
    "io_uring/sync.c",
    "static struct kobj_attribute ac_mode_attr =\n"
    "\t__ATTR(mode, 0644, ac_mode_show, ac_mode_store);\n"
    "static struct kobj_attribute ac_stats_attr =\n"
    "\t__ATTR(stats, 0644, ac_stats_show, ac_stats_store);\n\n"
    "static struct attribute *ac_attrs[] = {\n"
    "\t&ac_mode_attr.attr,\n"
    "\t&ac_stats_attr.attr,\n"
    "\tNULL,\n"
    "};",
    "static ssize_t ac_prealloc_show(struct kobject *kobj, struct kobj_attribute *attr,\n"
    "\t\t\t\tchar *buf)\n"
    "{\n"
    "\treturn sysfs_emit(buf, \"%d\\n\", READ_ONCE(async_commit_prealloc_blks));\n"
    "}\n\n"
    "static ssize_t ac_prealloc_store(struct kobject *kobj, struct kobj_attribute *attr,\n"
    "\t\t\t\t const char *buf, size_t count)\n"
    "{\n"
    "\tint val;\n"
    "\tif (kstrtoint(buf, 10, &val) || val < 0 || val > 2048)\n"
    "\t\treturn -EINVAL;\n"
    "\tWRITE_ONCE(async_commit_prealloc_blks, val);\n"
    "\treturn count;\n"
    "}\n\n"
    "static ssize_t ac_trim_show(struct kobject *kobj, struct kobj_attribute *attr,\n"
    "\t\t\t    char *buf)\n"
    "{\n"
    "\treturn sysfs_emit(buf, \"%d\\n\", READ_ONCE(async_commit_trim_enable));\n"
    "}\n\n"
    "static ssize_t ac_trim_store(struct kobject *kobj, struct kobj_attribute *attr,\n"
    "\t\t\t     const char *buf, size_t count)\n"
    "{\n"
    "\tint val;\n"
    "\tif (kstrtoint(buf, 10, &val) || (val != 0 && val != 1))\n"
    "\t\treturn -EINVAL;\n"
    "\tWRITE_ONCE(async_commit_trim_enable, val);\n"
    "\treturn count;\n"
    "}\n\n"
    "static ssize_t ac_maxw_show(struct kobject *kobj, struct kobj_attribute *attr,\n"
    "\t\t\t    char *buf)\n"
    "{\n"
    "\treturn sysfs_emit(buf, \"%d\\n\", READ_ONCE(async_commit_max_waiters));\n"
    "}\n\n"
    "static ssize_t ac_maxw_store(struct kobject *kobj, struct kobj_attribute *attr,\n"
    "\t\t\t     const char *buf, size_t count)\n"
    "{\n"
    "\tint val;\n"
    "\tif (kstrtoint(buf, 10, &val) || val < 1 || val > 65536)\n"
    "\t\treturn -EINVAL;\n"
    "\tWRITE_ONCE(async_commit_max_waiters, val);\n"
    "\treturn count;\n"
    "}\n\n"
    "static struct kobj_attribute ac_mode_attr =\n"
    "\t__ATTR(mode, 0644, ac_mode_show, ac_mode_store);\n"
    "static struct kobj_attribute ac_stats_attr =\n"
    "\t__ATTR(stats, 0644, ac_stats_show, ac_stats_store);\n"
    "static struct kobj_attribute ac_prealloc_attr =\n"
    "\t__ATTR(prealloc_blks, 0644, ac_prealloc_show, ac_prealloc_store);\n"
    "static struct kobj_attribute ac_trim_attr =\n"
    "\t__ATTR(trim_enable, 0644, ac_trim_show, ac_trim_store);\n"
    "static struct kobj_attribute ac_maxw_attr =\n"
    "\t__ATTR(max_waiters, 0644, ac_maxw_show, ac_maxw_store);\n\n"
    "static struct attribute *ac_attrs[] = {\n"
    "\t&ac_mode_attr.attr,\n"
    "\t&ac_stats_attr.attr,\n"
    "\t&ac_prealloc_attr.attr,\n"
    "\t&ac_trim_attr.attr,\n"
    "\t&ac_maxw_attr.attr,\n"
    "\tNULL,\n"
    "};",
)
print("CCPE sysfs extension applied successfully.")
