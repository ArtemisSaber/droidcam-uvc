/* droidcam-uvc: presents a phone running DroidCam as a USB webcam.
 *
 * Emulates a UVC camera over the kernel's own USB/IP virtual host controller,
 * so uvcvideo creates a normal /dev/videoN. Every kernel module involved is
 * in-tree and distribution-signed, so it works with Secure Boot and
 * lockdown=integrity, where v4l2loopback cannot load.
 *
 * Root is needed only to plug in the virtual device. The work is then split
 * between two unprivileged processes; common.h explains how and why.
 */
#define _GNU_SOURCE
#include "common.h"
#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

void logmsg(const char *fmt, ...)
{
    char line[512]; va_list ap; va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 1, fmt, ap); va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof line - 2) n = sizeof line - 2;
    line[n++] = '\n';
    if (write(STDERR_FILENO, line, n) < 0) { /* nowhere left to complain */ }
}
void die(const char *what) { logmsg("%s: %s", what, strerror(errno)); exit(1); }

bool recv_all(int fd, void *buf, size_t n)
{
    for (uint8_t *p = buf; n;) {
        ssize_t r = recv(fd, p, n, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        p += r; n -= r;
    }
    return true;
}

int main(int argc, char **argv)
{
    const char *conf = "/etc/droidcam-uvc.conf"; int port = 4747;
    for (int c; (c = getopt(argc, argv, "c:p:h")) != -1;) switch (c) {
        case 'c': conf = optarg; break;
        case 'p': port = atoi(optarg); break;
        default: fprintf(stderr, "usage: %s [-c CONFIG_FILE] [-p PORT]\n", argv[0]); return c != 'h';
    }
    signal(SIGPIPE, SIG_IGN);
    struct ids usb_id = lookup_user("droidcam-uvc"), phone_id = lookup_user("droidcam-uvc-net");

    struct stat st; const char *dir = getenv("RUNTIME_DIRECTORY");
    int control = dir ? control_socket(dir, stat(conf, &st) ? 0 : st.st_uid) : -1;
    int jobs[2], frames[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, jobs)
        || socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, frames)) die("socketpair");

    /* Fork before the USB port is opened, so the phone side never has a descriptor for it. */
    pid_t parent = getpid(), pid = fork();
    if (pid < 0) die("fork");
    if (pid == 0) {
        close(jobs[0]); close(frames[0]);
        drop_to(phone_id);
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != parent) _exit(0);
        phone_run(jobs[1], frames[1], control, conf, port);
    }
    close(jobs[1]); close(frames[1]); if (control >= 0) close(control);
    usb_prepare(jobs[0]);
    drop_to(usb_id);
    usb_run(jobs[0], frames[0]);
}
