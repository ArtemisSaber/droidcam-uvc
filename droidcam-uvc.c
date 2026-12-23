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
#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* Without root: ask for the password, only to open the port. The root part is this script and nothing
 * else, so no file the user could change runs as root. It lends the port to the user until our end of
 * its stdin closes, which happens even if we crash. Afterwards only this process has it. */
#define NO_PORT 42
static const char lend_port[] =                        /* %1$u: the user. No $, which systemd would expand */
    "[ -e " VHCI "attach ] || modprobe vhci_hcd || exit 42\n"
    "cd " VHCI " || exit 42\n"
    "trap 'chown 0 attach detach' EXIT\n"
    "trap 'exit 1' HUP INT TERM\n"
    "chown %1$u attach detach || exit 42\n"
    "echo ready\n"
    "read -r done || true\n";

static void open_with_password(void)
{
    int in[2], out[2], st; char script[1024], ok[6] = "";
    snprintf(script, sizeof script, lend_port, getuid());
    if (pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC)) die("pipe");
    pid_t pid = fork();
    if (pid < 0) die("fork");
    if (pid == 0) {
        dup2(in[0], 0); dup2(out[1], 1);
        prctl(PR_SET_PDEATHSIG, SIGTERM);              /* takes the password prompt away if we are stopped */
        /* systemd's prompt names the unit; pkexec's would show the script instead. */
        execlp("systemd-run", "systemd-run", "--quiet", "--collect", "--pipe", "--wait", "--unit=Phone-Webcam",
               "--description=Phone Webcam: open a virtual USB port", "/bin/sh", "-c", script, (char *)NULL);
        if (errno == ENOENT) execlp("pkexec", "pkexec", "/bin/sh", "-c", script, (char *)NULL);
        _exit(errno == ENOENT ? 125 : 124);
    }
    close(in[0]); close(out[1]);
    size_t n = 0; ssize_t r;
    while (n < sizeof ok - 1 && ((r = read(out[0], ok + n, sizeof ok - 1 - n)) > 0 || (r < 0 && errno == EINTR))) if (r > 0) n += r;
    const bool ready = !strcmp(ok, "ready");
    if (ready) usb_open();
    close(in[1]); close(out[0]);                       /* the script takes the port back and ends */
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) { }
    const int code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    if (ready && !code) return;
    logmsg(ready ? "The virtual USB port could not be locked again."
           : code == 125 ? "This system has neither systemd-run nor pkexec to ask for the password."
           : code != NO_PORT ? "The password prompt was cancelled, or the password was not accepted."
           : "The virtual USB port could not be opened. If the system was just updated, restart the PC; otherwise the kernel may lack the vhci_hcd module.");
    exit(1);
}

int main(int argc, char **argv)
{
    const char *conf = "/etc/droidcam-uvc.conf", *user_dir = NULL; int port = 4747;
    for (int c; (c = getopt(argc, argv, "c:p:u:h")) != -1;) switch (c) {
        case 'c': conf = optarg; break;
        case 'p': port = atoi(optarg); break;
        case 'u': user_dir = optarg; break;
        default: fprintf(stderr, "usage: %s [-c CONFIG_FILE] [-p PORT] [-u DIR]\n"
                 "  -u  run as a normal user, asking for the password; control socket in DIR\n", argv[0]); return c != 'h';
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGUSR1, SIG_IGN); signal(SIGUSR2, SIG_IGN);   /* a sleep before usb_run is ready for it */
    struct ids usb_id = {0}, phone_id = {0};
    if (!user_dir) { usb_id = lookup_user("droidcam-uvc"); phone_id = lookup_user("droidcam-uvc-net"); }
    else if (!getuid()) { logmsg("-u is for normal users"); return 1; }

    struct stat st; const char *dir = user_dir ? user_dir : getenv("RUNTIME_DIRECTORY");
    int control = dir ? control_socket(dir, user_dir || stat(conf, &st) ? 0 : st.st_uid) : -1;
    int jobs[2], frames[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, jobs)
        || socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, frames)) die("socketpair");

    /* Fork before the USB port is opened, so the phone side never has a descriptor for it. */
    pid_t parent = getpid(), pid = fork();
    if (pid < 0) die("fork");
    if (pid == 0) {
        close(jobs[0]); close(frames[0]);
        if (user_dir) lock_down(); else drop_to(phone_id);
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != parent) _exit(0);
        phone_run(jobs[1], frames[1], control, conf, port);
    }
    close(jobs[1]); close(frames[1]); if (control >= 0) close(control);
    if (user_dir) open_with_password(); else usb_open();
    usb_prepare(jobs[0]);
    if (user_dir) lock_down(); else drop_to(usb_id);
    usb_run(jobs[0], frames[0]);
}
