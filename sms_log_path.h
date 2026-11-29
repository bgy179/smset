#ifndef SMS_LOG_PATH_H
#define SMS_LOG_PATH_H

#include <stddef.h>
#include <stdio.h>
#include <string.h>

static int sms_resolve_log_path(char *out, size_t out_size,
                                const char *exe_dir, const char *path) {
    int written;
    if (path[0] == '\\' || path[0] == '/' || strchr(path, ':') != NULL) {
        written = snprintf(out, out_size, "%s", path);
    } else {
        written = snprintf(out, out_size, "%s\\%s", exe_dir, path);
    }
    return written >= 0 && (size_t)written < out_size ? 0 : -1;
}

#endif
