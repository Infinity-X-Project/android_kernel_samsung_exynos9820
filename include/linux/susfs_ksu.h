/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_SUSFS_KSU_H
#define _LINUX_SUSFS_KSU_H

#include <linux/types.h>

struct cred;
struct filename;

#ifdef CONFIG_KSU
void ksu_handle_sys_read(unsigned int fd);
int ksu_handle_execveat(int *fd, struct filename **filename, void *argv,
		       void *envp, int *flags);
int ksu_handle_input_handle_event(unsigned int *type, unsigned int *code,
				 int *value);
#endif

#ifdef CONFIG_KSU_SUSFS
#define SUSFS_KSU_INSTALL_MAGIC1 0xDEADBEEF
extern struct cred *ksu_cred;
bool susfs_is_current_ksu_domain(void);
int ksu_handle_sys_reboot(int magic1, int magic2, unsigned int cmd,
			  void __user **arg);

#endif
#endif
