// SPDX-License-Identifier: GPL-2.0-only
/*
 * Native mount visibility for the Linux 4.14 SUSFS port.
 *
 * Mount topology and the kernel-assigned mount IDs stay intact. A mount is
 * classified as private from where it came from (device name, the path it was
 * cloned from, the path it was attached at, or its overlay layers), and
 * non-root processes simply do not see private mounts in the proc views.
 */
#include <linux/fs.h>
#include <linux/cred.h>
#include <linux/mount.h>
#include <linux/path.h>
#include <linux/dcache.h>
#include <linux/namei.h>
#include <linux/slab.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/jump_label.h>
#include <linux/init.h>
#include <linux/string.h>
#include <linux/susfs_mount.h>
#include "mount.h"
#include "overlayfs/ovl_entry.h"

#define SUSFS_PREFIX_MAX 64
#define SUSFS_PREFIX_LEN 256
static char prefixes[SUSFS_PREFIX_MAX][SUSFS_PREFIX_LEN] = { "/data/adb/" };
static unsigned int prefix_count = 1;
static DEFINE_RWLOCK(prefix_lock);
extern struct static_key_false susfs_is_hide_sus_mnts_for_non_su_procs_enabled;
extern bool susfs_is_current_ksu_domain(void);

static bool private_path_len(const char *path, size_t len)
{
	unsigned int i;
	bool found = false;

	if (!path)
		return false;
	read_lock(&prefix_lock);
	for (i = 0; i < prefix_count; i++) {
		size_t n = strlen(prefixes[i]);

		if (n && len >= n && !strncmp(path, prefixes[i], n) &&
		    (prefixes[i][n - 1] == '/' || len == n || path[n] == '/')) {
			found = true;
			break;
		}
	}
	read_unlock(&prefix_lock);
	return found;
}

static bool private_path(const char *path)
{
	return path && private_path_len(path, strlen(path));
}

/* The 4.14 overlayfs keeps all lower layers in one colon separated string. */
static bool private_lowerdirs(const char *lowerdir)
{
	const char *p = lowerdir;

	while (p && *p) {
		const char *end = strchrnul(p, ':');

		if (private_path_len(p, end - p))
			return true;
		p = *end ? end + 1 : end;
	}
	return false;
}

bool susfs_mount_hide_current(void)
{
	return static_branch_unlikely(&susfs_is_hide_sus_mnts_for_non_su_procs_enabled) &&
	       !susfs_is_current_ksu_domain();
}

bool susfs_mount_is_private(struct mount *mnt)
{
	struct super_block *sb = mnt->mnt.mnt_sb;
	char *buf, *name;
	bool hidden;

	if (private_path(mnt->mnt_devname) || private_path(mnt->susfs_origin_path) ||
	    private_path(mnt->susfs_mountpoint_path))
		return true;
	if (sb && sb->s_type && !strcmp(sb->s_type->name, "overlay") && sb->s_fs_info) {
		struct ovl_fs *ofs = sb->s_fs_info;

		if (private_path(ofs->config.upperdir) || private_path(ofs->config.workdir) ||
		    private_lowerdirs(ofs->config.lowerdir))
			return true;
	}
	if (!mnt->mnt_parent || !mnt->mnt.mnt_root)
		return false;
	buf = __getname();
	if (!buf)
		return true;
	name = d_path(&(struct path) { .mnt = &mnt->mnt,
				      .dentry = mnt->mnt.mnt_root }, buf, PATH_MAX);
	hidden = IS_ERR(name) || private_path(name);
	__putname(buf);
	return hidden;
}

/* A reachable whole overlay is a filesystem, not just a hidden bind. */
static bool public_overlay(struct mount *mnt)
{
	struct super_block *sb = mnt->mnt.mnt_sb;
	struct path path = { .mnt = &mnt->mnt, .dentry = mnt->mnt.mnt_root };
	char *buf, *name;
	bool visible;

	if (!sb || !sb->s_type || strcmp(sb->s_type->name, "overlay") ||
	    mnt->mnt.mnt_root != sb->s_root)
		return false;
	buf = __getname();
	if (!buf)
		return false;
	name = d_path(&path, buf, PATH_MAX);
	visible = !IS_ERR(name) && !private_path(name);
	__putname(buf);
	return visible;
}

bool susfs_mount_is_hidden(struct mount *mnt)
{
	return susfs_mount_is_private(mnt) && !public_overlay(mnt);
}

/* @location is the attach point of a tree that is not committed yet, or NULL. */
bool susfs_mount_wants_high_group(struct mount *mnt, const char *location)
{
	/* Module tmpfs mounts and their binds are named "KSU", not /data/adb/. */
	if (mnt->mnt_devname && !strcmp(mnt->mnt_devname, "KSU"))
		return true;
	return private_path(location) || susfs_mount_is_hidden(mnt);
}

bool susfs_mount_redact_current(struct mount *mnt)
{
	return susfs_mount_hide_current() && susfs_mount_is_private(mnt) &&
	       public_overlay(mnt);
}

int susfs_mount_clone_origin(struct mount *mnt, struct mount *old, struct dentry *root)
{
	char *buf, *name;

	/* Internal mounts never enter a userspace mount namespace; do not
	 * allocate origin strings for every anonymous kernel mount. */
	if (IS_ERR(old->mnt_ns))
		return 0;
	if (old->susfs_mountpoint_path) {
		mnt->susfs_mountpoint_path = kstrdup(old->susfs_mountpoint_path, GFP_KERNEL);
		if (!mnt->susfs_mountpoint_path)
			return -ENOMEM;
	}
	if (root == old->mnt.mnt_root && old->susfs_origin_path) {
		mnt->susfs_origin_path = kstrdup(old->susfs_origin_path, GFP_KERNEL);
		return mnt->susfs_origin_path ? 0 : -ENOMEM;
	}
	buf = __getname();
	if (!buf)
		return -ENOMEM;
	name = d_path(&(struct path) { .mnt = &old->mnt, .dentry = root }, buf, PATH_MAX);
	if (!IS_ERR(name))
		mnt->susfs_origin_path = kstrdup(name, GFP_KERNEL);
	__putname(buf);
	if (IS_ERR(name))
		return PTR_ERR(name);
	return mnt->susfs_origin_path ? 0 : -ENOMEM;
}

char *susfs_mount_location(struct mount *parent, struct dentry *dentry)
{
	char *buf, *name, *copy;

	buf = __getname();
	if (!buf)
		return ERR_PTR(-ENOMEM);
	name = d_path(&(struct path) { .mnt = &parent->mnt, .dentry = dentry },
		      buf, PATH_MAX);
	copy = IS_ERR(name) ? name : kstrdup(name, GFP_KERNEL);
	__putname(buf);
	return copy ? copy : ERR_PTR(-ENOMEM);
}

void susfs_mount_commit_location(struct mount *mnt, char *location)
{
	if (IS_ERR_OR_NULL(location))
		return;
	/* Keep a private mount's provenance when it is moved elsewhere. Removing
	 * the prefix still makes it visible because classification rechecks the
	 * stored path. */
	if (private_path(mnt->susfs_mountpoint_path)) {
		kfree(location);
		return;
	}
	kfree(mnt->susfs_mountpoint_path);
	mnt->susfs_mountpoint_path = location;
}

void susfs_mount_origin_free(struct mount *mnt)
{
	kfree(mnt->susfs_mountpoint_path);
	kfree(mnt->susfs_origin_path);
}

/* Callers hold namespace_sem (read or write). */
struct mount *susfs_mount_visible_parent(struct mount *mnt)
{
	while (mnt != mnt->mnt_parent && susfs_mount_is_hidden(mnt))
		mnt = mnt->mnt_parent;
	return mnt;
}

int susfs_get_non_sus_mnt_id_from_mnt(struct mount *mnt)
{
	int id;

	susfs_mount_read_lock();
	id = susfs_mount_visible_parent(mnt)->mnt_id;
	susfs_mount_read_unlock();
	return id;
}

/* Returns the visible mount a statfs on @mnt should be answered from, with a
 * reference on both the vfsmount and its root dentry. */
struct vfsmount *susfs_get_non_sus_vfsmnt_from_vfsmnt(struct vfsmount *mnt)
{
	struct vfsmount *shown;

	susfs_mount_read_lock();
	shown = &susfs_mount_visible_parent(real_mount(mnt))->mnt;
	mntget(shown);
	dget(shown->mnt_root);
	susfs_mount_read_unlock();
	return shown;
}

static int prefixes_show(struct seq_file *m, void *v)
{
	unsigned int i;

	read_lock(&prefix_lock);
	seq_printf(m, "mount prefixes: %u/%u hide=%d\nprefixes:", prefix_count, SUSFS_PREFIX_MAX,
		   static_key_enabled(&susfs_is_hide_sus_mnts_for_non_su_procs_enabled));
	for (i = 0; i < prefix_count; i++)
		seq_printf(m, " %s", prefixes[i]);
	seq_putc(m, '\n');
	read_unlock(&prefix_lock);
	return 0;
}

static int prefixes_open(struct inode *inode, struct file *file)
{
	return single_open(file, prefixes_show, NULL);
}

static ssize_t prefixes_write(struct file *file, const char __user *buf,
			      size_t count, loff_t *off)
{
	char command[SUSFS_PREFIX_LEN + 8], *path;
	unsigned int i;
	int err = 0;
	bool add;

	if (current_uid().val)
		return -EPERM;
	if (!count || count >= sizeof(command))
		return -EINVAL;
	if (copy_from_user(command, buf, count))
		return -EFAULT;
	command[count] = 0;
	add = !strncmp(command, "add ", 4);
	if (!add && strncmp(command, "del ", 4))
		return -EINVAL;
	path = strim(command + 4);
	if (*path != '/' || strlen(path) >= SUSFS_PREFIX_LEN)
		return -EINVAL;
	write_lock(&prefix_lock);
	for (i = 0; i < prefix_count; i++)
		if (!strcmp(prefixes[i], path))
			break;
	if (add && i == prefix_count) {
		if (prefix_count == SUSFS_PREFIX_MAX)
			err = -ENOSPC;
		else
			strscpy(prefixes[prefix_count++], path, SUSFS_PREFIX_LEN);
	} else if (!add && i < prefix_count) {
		if (i + 1 < prefix_count)
			memmove(prefixes[i], prefixes[i + 1],
				(prefix_count - i - 1) * SUSFS_PREFIX_LEN);
		prefix_count--;
	}
	write_unlock(&prefix_lock);
	return err ? err : count;
}

static const struct file_operations prefixes_ops = {
	.owner		= THIS_MODULE,
	.open		= prefixes_open,
	.read		= seq_read,
	.write		= prefixes_write,
	.llseek		= seq_lseek,
	.release	= single_release,
};

static int __init susfs_mount_init(void)
{
	return proc_create("susfs_hide_mounts", 0600, NULL, &prefixes_ops) ? 0 : -ENOMEM;
}
late_initcall(susfs_mount_init);
