#ifndef __KSU_H_LEGACY_COMPAT
#define __KSU_H_LEGACY_COMPAT

#include <linux/version.h>
#include <linux/task_work.h>

/*
 * Linux >= 5.7: task_work_add(task, work, enum task_work_notify_mode)
 * Linux <  5.7: task_work_add(task, work, bool notify)
 * Same approach as KernelSU-Next's compat/kernel_compat.h.
 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 7, 0)
#ifndef TWA_RESUME
#define TWA_RESUME true
#endif
#endif

/*
 * path_mount() only exists from Linux 5.9. On older kernels it is provided
 * by infra/legacy_compat.c on top of do_mount(), as KernelSU-Next does.
 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 9, 0)
struct path;
extern int ksu_legacy_path_mount(const char *dev_name, struct path *path, const char *type_page,
                                 unsigned long flags, void *data_page);
#define path_mount ksu_legacy_path_mount
#endif

#endif /* __KSU_H_LEGACY_COMPAT */
