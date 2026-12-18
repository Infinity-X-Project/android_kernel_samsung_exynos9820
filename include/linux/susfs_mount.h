/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_SUSFS_MOUNT_H
#define _LINUX_SUSFS_MOUNT_H
#include <linux/types.h>
struct mount;
struct vfsmount;
struct dentry;
#ifdef CONFIG_KSU_SUSFS_SUS_MOUNT
void susfs_mount_read_lock(void);
void susfs_mount_read_unlock(void);
char *susfs_mount_location(struct mount *parent, struct dentry *dentry);
void susfs_mount_commit_location(struct mount *mnt, char *location);
bool susfs_mount_is_private(struct mount *mnt);
bool susfs_mount_is_hidden(struct mount *mnt);
bool susfs_mount_redact_current(struct mount *mnt);
bool susfs_mount_hide_current(void);
int susfs_mount_clone_origin(struct mount *mnt, struct mount *old, struct dentry *root);
void susfs_mount_origin_free(struct mount *mnt);
struct mount *susfs_mount_visible_parent(struct mount *mnt);
int susfs_get_non_sus_mnt_id_from_mnt(struct mount *mnt);
struct vfsmount *susfs_get_non_sus_vfsmnt_from_vfsmnt(struct vfsmount *mnt);
#else
static inline bool susfs_mount_is_hidden(struct mount *mnt) { return false; }
static inline bool susfs_mount_redact_current(struct mount *mnt) { return false; }
static inline bool susfs_mount_hide_current(void) { return false; }
static inline int susfs_mount_clone_origin(struct mount *mnt, struct mount *old,
					   struct dentry *root) { return 0; }
static inline void susfs_mount_origin_free(struct mount *mnt) { }
static inline struct mount *susfs_mount_visible_parent(struct mount *mnt) { return mnt; }
static inline char *susfs_mount_location(struct mount *parent, struct dentry *dentry) { return NULL; }
static inline void susfs_mount_commit_location(struct mount *mnt, char *location) { }
#endif
#endif
