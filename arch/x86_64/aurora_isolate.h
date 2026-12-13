/* A single-process developer runner. Network and SysV IPC namespaces
 * are private. Files, local sockets, environment and process IDs are shared.
 * Use only with trusted commands. No fallback to running outside namespaces. */
#ifndef AURORA_ISOLATE_H
#define AURORA_ISOLATE_H
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

static int isolate_write(const char *file,const char *value) {
    int fd=open(file,O_WRONLY|O_CLOEXEC);
    if (fd<0) return -1;
    size_t len=strlen(value);
    ssize_t n=write(fd,value,len);
    int saved=n<0?errno:EIO;
    int result=close(fd);
    if (n==(ssize_t)len) return result;
    errno=saved;
    return -1;
}

static int isolate_enter(void) {
    uid_t uid=getuid();
    gid_t gid=getgid();
    char user[64],group[64];
    if (uid!=geteuid() || gid!=getegid() || !uid) { errno=EPERM; return -1; }
    snprintf(user,sizeof(user),"%u %u 1\n",uid,uid);
    snprintf(group,sizeof(group),"%u %u 1\n",gid,gid);
    if (unshare(CLONE_NEWUSER|CLONE_NEWNET|CLONE_NEWIPC) ||
        isolate_write("/proc/self/setgroups","deny") ||
        isolate_write("/proc/self/gid_map",group) ||
        isolate_write("/proc/self/uid_map",user) ||
        prctl(PR_SET_NO_NEW_PRIVS,1,0,0,0)) return -1;
    struct __user_cap_header_struct header={_LINUX_CAPABILITY_VERSION_3,0};
    struct __user_cap_data_struct caps[2]={{0}};
    if (syscall(SYS_capset,&header,caps)) return -1;
    if (getuid()!=uid || getgid()!=gid) { errno=EPERM; return -1; }
    return 0;
}

static inline int isolate_run(char **args) {
    if (!args[0]) {
        fputs("Usage: isolate PROGRAM [ARG ...]\nPrivate net and SysV IPC. Files and local sockets remain shared.\n",stderr);
        return 2;
    }
    if (isolate_enter()) { perror("Create private namespaces"); return 125; }
    execvp(args[0],args);
    int code=errno==ENOENT?127:126;
    perror(args[0]);
    return code;
}
#endif
