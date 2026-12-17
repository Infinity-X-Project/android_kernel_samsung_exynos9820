/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_SUSFS_UTIL_H
#define _LINUX_SUSFS_UTIL_H

#include <linux/cred.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/types.h>

#define SUSFS_APP_UID_MIN 10000
#define SUSFS_APP_UID_MAX 19999

static inline int susfs_validate_string(const char *str, size_t size)
{
	if (!memchr(str, 0, size))
		return -ENAMETOOLONG;
	return str[0] ? 0 : -EINVAL;
}

static inline bool susfs_is_valid_app_name(const char *name)
{
	const char *p;
	size_t len = strlen(name);

	if (!len || len > 255 || !strcmp(name, ".") || !strcmp(name, ".."))
		return false;
	for (p = name; *p; p++)
		if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
		      (*p >= '0' && *p <= '9') || *p == '.' || *p == '_'))
			return false;
	return true;
}

static inline int susfs_resolve_app_uid(const char *packages, const char *name, uid_t *uid)
{
	const char *line = packages, *end, *p, *start;
	size_t name_len = strlen(name), len;
	char number[11];
	u32 value;

	while (*line) {
		end = strchrnul(line, '\n');
		p = line;
		while (p < end && *p != ' ' && *p != '\t')
			p++;
		if (p - line == name_len && !memcmp(line, name, name_len)) {
			while (p < end && (*p == ' ' || *p == '\t'))
				p++;
			start = p;
			while (p < end && *p != ' ' && *p != '\t' && *p != '\r')
				p++;
			len = p - start;
			if (!len || len >= sizeof(number))
				return -EINVAL;
			memcpy(number, start, len);
			number[len] = 0;
			if (kstrtou32(number, 10, &value))
				return -EINVAL;
			*uid = value % 100000;
			if (*uid < SUSFS_APP_UID_MIN || *uid > SUSFS_APP_UID_MAX)
				return -EINVAL;
			return 0;
		}
		line = *end ? end + 1 : end;
	}
	return -ENOENT;
}

#endif /* _LINUX_SUSFS_UTIL_H */
