/* The only file-capability executable. Accept a netns FD solely from Terminal9's
 * installed root broker, enter it, drop capabilities, then exec as the same UID. */
#define _GNU_SOURCE
#include <ctype.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc < 3 || strlen(argv[1]) != 13 || strncmp(argv[1], "pane-", 5) ||
        argv[2][0] != '/' || getuid() != geteuid()) return 1;
    for (char *p = argv[1]+5; *p; p++)
        if (!(isalnum((unsigned char)*p) || *p == '_')) return 1;
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "/run/terminal9-network/%s/join", argv[1]);
    int s = socket(AF_UNIX, SOCK_SEQPACKET|SOCK_CLOEXEC, 0);
    struct ucred peer;
    socklen_t n = sizeof peer;
    if (s < 0 || connect(s, (void *)&a, sizeof a) ||
        getsockopt(s, SOL_SOCKET, SO_PEERCRED, &peer, &n) || peer.uid != 0) return 1;
    char byte;
    struct iovec iov = {&byte, 1};
    union { struct cmsghdr align; char buf[CMSG_SPACE(sizeof(int))]; } buf;
    struct msghdr msg = {.msg_iov=&iov, .msg_iovlen=1, .msg_control=buf.buf,
                         .msg_controllen=sizeof buf.buf};
    if (recvmsg(s, &msg, MSG_CMSG_CLOEXEC) != 1 || byte != 'N' ||
        msg.msg_flags & MSG_CTRUNC) return 1;
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    if (!c || c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS ||
        c->cmsg_len != CMSG_LEN(sizeof(int))) return 1;
    int ns;
    memcpy(&ns, CMSG_DATA(c), sizeof ns);
    if (setns(ns, CLONE_NEWNET)) { perror("Terminal9: network isolation failed"); return 1; }
    close(ns); close(s);
    struct __user_cap_header_struct h = {_LINUX_CAPABILITY_VERSION_3, 0};
    struct __user_cap_data_struct caps[2] = {{0}};
    if (syscall(SYS_capset, &h, caps)) return 1;
    /* A shell must never inherit a host-network socket or the pane lease. */
    if (close_range(3, ~0U, 0)) return 1;
    execv(argv[2], argv+2);
    perror("Terminal9: exec shell");
    return 1;
}
