/* Users and seccomp allow-lists for the two halves. See common.h. */
#define _GNU_SOURCE
#include "common.h"
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <seccomp.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <unistd.h>

struct ids lookup_user(const char *name)
{
    struct passwd *p = getpwnam(name);
    if (!p || !p->pw_uid) { logmsg("system user \"%s\" is missing: run install.sh again", name); exit(1); }
    return (struct ids){ p->pw_uid, p->pw_gid };
}

void lock_down(void)
{
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) || prctl(PR_SET_DUMPABLE, 0, 0, 0, 0)) die("prctl");
}

void drop_to(struct ids id)
{
    if (setgroups(0, NULL) || setresgid(id.gid, id.gid, id.gid) || setresuid(id.uid, id.uid, id.uid)) die("drop privileges");
    if (setuid(0) == 0) { logmsg("privileges were not dropped"); exit(1); }
    lock_down();
}

/* Everything not listed fails with ENOSYS. That refuses it just as firmly as killing the process,
 * and lets a newer libc that tries a newer call fall back to the old one. */
#ifdef SANDBOX_AUDIT             /* test builds: allow, but report to the kernel log */
#define REFUSE SCMP_ACT_LOG
#else
#define REFUSE SCMP_ACT_ERRNO(ENOSYS)
#endif

static void allow(scmp_filter_ctx c, const int *calls, int n)
{
    for (int i = 0; i < n; i++) if (seccomp_rule_add(c, SCMP_ACT_ALLOW, calls[i], 0) < 0) die("seccomp rule");
}
#define ALLOW(c, ...) do { const int l_[] = { __VA_ARGS__ }; allow(c, l_, sizeof l_ / sizeof *l_); } while (0)
#define N(x) SCMP_SYS(x)

static scmp_filter_ctx base(void)
{
    scmp_filter_ctx c = seccomp_init(REFUSE);
    if (!c) die("seccomp_init");
    ALLOW(c, N(read), N(write), N(recvfrom), N(sendto), N(sendmsg), N(poll), N(close), N(futex), N(brk), N(munmap),
          N(mremap), N(madvise), N(getrandom), N(clock_gettime), N(rt_sigreturn), N(restart_syscall), N(exit), N(exit_group));
    /* memory, but never executable */
    if (seccomp_rule_add(c, SCMP_ACT_ALLOW, N(mmap), 1, SCMP_A2(SCMP_CMP_MASKED_EQ, PROT_EXEC, 0)) < 0
        || seccomp_rule_add(c, SCMP_ACT_ALLOW, N(mprotect), 1, SCMP_A2(SCMP_CMP_MASKED_EQ, PROT_EXEC, 0)) < 0) die("seccomp rule");
    return c;
}

static void load(scmp_filter_ctx c)
{
    int r = seccomp_attr_set(c, SCMP_FLTATR_CTL_TSYNC, 1);       /* all threads */
    if (!r) r = seccomp_load(c);
    if (r < 0) { errno = -r; die("seccomp"); }
    seccomp_release(c);
}

void sandbox_usb(void)
{
    scmp_filter_ctx c = base();
    /* for plugging the camera in again with other sizes; the sysfs files are already open */
    ALLOW(c, N(lseek), N(setsockopt));
    if (seccomp_rule_add(c, SCMP_ACT_ALLOW, N(socketpair), 1, SCMP_A0(SCMP_CMP_EQ, AF_UNIX)) < 0) die("seccomp rule");
    load(c);
}

void sandbox_phone(void)
{
    scmp_filter_ctx c = base();
    ALLOW(c, N(connect), N(getsockopt), N(setsockopt), N(getsockname), N(getpeername), N(shutdown), N(recvmsg), N(accept4),
          N(fcntl), N(fstat), N(newfstatat), N(lseek), N(pselect6), N(ppoll), N(clock_nanosleep), N(nanosleep));
    /* files read-only; sockets only for the phone (IP) and usbmuxd (unix) */
    if (seccomp_rule_add(c, SCMP_ACT_ALLOW, N(openat), 1,
                         SCMP_A2(SCMP_CMP_MASKED_EQ, O_ACCMODE | O_CREAT | O_TRUNC | __O_TMPFILE, O_RDONLY)) < 0) die("seccomp rule");
    const int fam[] = { AF_UNIX, AF_INET, AF_INET6 };
    for (int i = 0; i < 3; i++)
        if (seccomp_rule_add(c, SCMP_ACT_ALLOW, N(socket), 2, SCMP_A0(SCMP_CMP_EQ, fam[i]),
                             SCMP_A1(SCMP_CMP_MASKED_EQ, 0xf, SOCK_STREAM)) < 0) die("seccomp rule");
    load(c);
}
