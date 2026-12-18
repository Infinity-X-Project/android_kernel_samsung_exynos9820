#include <linux/version.h>

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 9, 0)
#include <linux/dcache.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/path.h>
#include <linux/uaccess.h>

#include "klog.h" // IWYU pragma: keep
#include "legacy_compat.h"

/* Mount through do_mount() with the target path rendered as a kernel string. */
#undef path_mount
int ksu_legacy_path_mount(const char *dev_name, struct path *path, const char *type_page, unsigned long flags,
                          void *data_page)
{
    mm_segment_t old_fs;
    long ret;
    char buf[384];
    char *realpath = d_path(path, buf, sizeof(buf));

    if (IS_ERR(realpath)) {
        pr_err("path_mount: d_path failed: %ld\n", PTR_ERR(realpath));
        return PTR_ERR(realpath);
    }

    old_fs = get_fs();
    set_fs(KERNEL_DS);
    ret = do_mount(dev_name, (const char __user *)realpath, type_page, flags, data_page);
    set_fs(old_fs);
    return ret;
}
#endif
