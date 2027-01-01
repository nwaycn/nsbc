/* src/utils/utils.c - Common utility helpers (shared across modules)
 *
 * Directory/file: mkdir_p()       recursive mkdir
 * String/memory:  future extensions go here
 *
 * Depends only on libc + nsbc_common.h.
 * No back-refs to any src/ business subdirectory. */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "utils.h"
#include "nsbc_common.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- mkdir -p: recursively create directory ---- */
int mkdir_p(const char *path)
{
    char tmp[PATH_MAX];
    char *p;
    size_t len;
    struct stat st;

    if (!path || !*path)
        return 0;

    len = strlen(path);
    if (len >= sizeof(tmp))
        return NSBC_ERR;
    memcpy(tmp, path, len + 1);

    /* 去掉末尾多余 '/'（保留根 "/"） */
    while (len > 1 && tmp[len - 1] == '/')
        tmp[--len] = '\0';
    if (strcmp(tmp, "/") == 0 || strcmp(tmp, ".") == 0)
        return 0;

    /* 标准 mkdir -p：逐级创建 path 本身，不再剥最后一段
     * （传文件路径的调用方须自行传 dirname(path)） */
    for (p = tmp + 1; *p; ++p) {
        if (*p != '/')
            continue;
        *p = '\0';
        if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
            return NSBC_ERR;
        *p = '/';
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
        return NSBC_ERR;
    if (stat(tmp, &st) != 0 || !S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        return NSBC_ERR;
    }
    return 0;
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
