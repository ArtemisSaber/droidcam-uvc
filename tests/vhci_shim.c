/* Stands in for the kernel's virtual USB controller. The program attaches a camera by writing a socket's
 * number to "attach"; this passes that socket to the test (VHCI_SHIM_SOCK), which then plays the USB host. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

ssize_t write(int fd, const void *buf, size_t n)
{
    static int host = -1;
    char line[64] = ""; int port, sock, dev, speed;
    if (fd > 2 && n < sizeof line) memcpy(line, buf, n);
    if (sscanf(line, "%d %d %d %d", &port, &sock, &dev, &speed) == 4 && dev == 0x10002) {
        if (host < 0) {                                /* the first time is before the seccomp filter */
            struct sockaddr_un a = { .sun_family = AF_UNIX };
            snprintf(a.sun_path, sizeof a.sun_path, "%s", getenv("VHCI_SHIM_SOCK"));
            host = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (connect(host, (struct sockaddr *)&a, sizeof a)) return -1;
        }
        union { struct cmsghdr h; char b[CMSG_SPACE(sizeof(int))]; } c = {0};
        struct iovec v = { line, 1 };
        struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = &c, .msg_controllen = sizeof c };
        c.h.cmsg_level = SOL_SOCKET; c.h.cmsg_type = SCM_RIGHTS; c.h.cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(&c.h), &sock, sizeof sock);
        if (sendmsg(host, &m, 0) != 1) return -1;
    }
    return syscall(SYS_write, fd, buf, n);
}
