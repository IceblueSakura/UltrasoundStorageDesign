#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int (*next_close)(int) = NULL;
static pthread_mutex_t seen_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
    dev_t dev;
    ino_t ino;
} seen[64];
static size_t seen_count = 0;

static int suffix_errno(const char *path, size_t len) {
    struct {
        const char *suffix;
        int code;
    } rules[3] = {
        {".fail_eio.uss", EIO},
        {".fail_enospc.uss", ENOSPC},
        {".fail_eintr.uss", EINTR},
    };
    for (size_t i = 0; i < 3; ++i) {
        size_t slen = strlen(rules[i].suffix);
        if (len >= slen && memcmp(path + len - slen, rules[i].suffix, slen) == 0) {
            return rules[i].code;
        }
    }
    return 0;
}

static int mark_first_close(dev_t dev, ino_t ino) {
    pthread_mutex_lock(&seen_mu);
    for (size_t i = 0; i < seen_count; ++i) {
        if (seen[i].dev == dev && seen[i].ino == ino) {
            pthread_mutex_unlock(&seen_mu);
            return 0;
        }
    }
    if (seen_count < 64) {
        seen[seen_count].dev = dev;
        seen[seen_count].ino = ino;
        ++seen_count;
    }
    pthread_mutex_unlock(&seen_mu);
    return 1;
}

int close(int fd) {
    if (!next_close) {
        next_close = (int (*)(int))dlsym(RTLD_NEXT, "close");
    }

    int inject = 0;
    const char *enabled = getenv("USS_TEST_CLOSE_FAIL_BY_SUFFIX");
    if (enabled && enabled[0] == '1' && fd >= 0) {
        int fl = fcntl(fd, F_GETFL);
        if (fl >= 0 && (fl & O_ACCMODE) != O_RDONLY) {
            char link_path[64];
            char target[4096];
            snprintf(link_path, sizeof link_path, "/proc/self/fd/%d", fd);
            ssize_t n = readlink(link_path, target, sizeof target - 1);
            if (n > 0) {
                target[n] = '\0';
                int code = suffix_errno(target, (size_t)n);
                struct stat st;
                if (code != 0 && fstat(fd, &st) == 0 && mark_first_close(st.st_dev, st.st_ino)) {
                    inject = code;
                }
            }
        }
    }

    int rc = next_close(fd);
    if (inject != 0) {
        errno = inject;
        return -1;
    }
    return rc;
}
