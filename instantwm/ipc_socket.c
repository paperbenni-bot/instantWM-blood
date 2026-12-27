#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

/* Blood's IoKind loses ECONNREFUSED. Only that error permits stale
 * socket cleanup. A full listen queue must never block startup. */
int32_t wm_ipc_prepare(const uint8_t *path, size_t len) {
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (!len || len >= sizeof(addr.sun_path) || memchr(path, 0, len)) return 0;
    memcpy(addr.sun_path, path, len);
    struct stat before, after;
    if (lstat(addr.sun_path, &before) < 0) return errno == ENOENT;
    if (!S_ISSOCK(before.st_mode) || before.st_uid != geteuid()) return 0;

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return 0;
    int stale = connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0
                && errno == ECONNREFUSED;
    close(fd);
    if (!stale || lstat(addr.sun_path, &after) < 0 ||
        before.st_dev != after.st_dev || before.st_ino != after.st_ino) return 0;
    return unlink(addr.sun_path) == 0;
}
