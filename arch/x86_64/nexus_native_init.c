/* Runs only in the disposable --native Docker verification guest. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { dprintf(2,"NATIVE CHECK FAILED line %d: %s errno=%d\n",__LINE__,#expr,errno); _exit(1); } } while (0)
#define GROUP "/sys/fs/cgroup/devices"

static void expect_success(pid_t child) {
    int status;
    CHECK(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
}

static void proc_tree(void) {
    int tree=syscall(SYS_open_tree,AT_FDCWD,"/proc",OPEN_TREE_CLONE|OPEN_TREE_CLOEXEC);
    CHECK(tree>=0);
    int link=openat(tree,"thread-self",O_PATH|O_NOFOLLOW|O_CLOEXEC);
    CHECK(link>=0);
    char target[128]={0};
    ssize_t n=readlinkat(link,"",target,sizeof(target)-1);
    CHECK(n>0 && strstr(target,"/task/"));
    int task=openat(tree,target,O_PATH|O_DIRECTORY);
    CHECK(task>=0);
    close(task); close(link); close(tree);
    dprintf(1,"PROC_TREE_PASS\n");
}

static void mounts(void) {
    int ready[2], finish[2];
    CHECK(!mkdir("/mnt",0755));
    CHECK(!pipe(ready) && !pipe(finish));
    pid_t child=fork();
    CHECK(child>=0);
    char c;
    if (!child) {
        close(ready[0]); close(finish[1]);
        CHECK(!unshare(CLONE_NEWNS));
        CHECK(!mount("/etc","/mnt",NULL,MS_BIND,NULL));
        CHECK(!access("/mnt/passwd",R_OK));
        pid_t next=fork();
        CHECK(next>=0);
        if (!next) { CHECK(!access("/mnt/passwd",R_OK)); _exit(0); }
        expect_success(next);
        CHECK(write(ready[1],"x",1)==1);
        CHECK(read(finish[0],&c,1)==1);
        CHECK(!umount("/mnt"));
        CHECK(access("/mnt/passwd",F_OK)<0 && errno==ENOENT);
        _exit(0);
    }
    close(ready[1]); close(finish[0]);
    CHECK(read(ready[0],&c,1)==1);
    CHECK(access("/mnt/passwd",F_OK)<0 && errno==ENOENT);
    CHECK(umount("/mnt")<0 && errno==EINVAL);
    CHECK(write(finish[1],"x",1)==1);
    close(ready[0]); close(finish[1]);
    expect_success(child);
    dprintf(1,"PRIVATE_MOUNTS_PASS\n");
}

static void devices(void) {
    CHECK(!mkdir(GROUP "/test",0755));
    int old=open(GROUP "/test/devices.deny",O_WRONLY);
    CHECK(old>=0 && !rmdir(GROUP "/test") && !mkdir(GROUP "/test",0755));
    CHECK(write(old,"a",1)<0);
    close(old);
    pid_t child=fork();
    CHECK(child>=0);
    if (!child) {
        int move=open(GROUP "/cgroup.procs",O_WRONLY);
        CHECK(move>=0 && !setuid(1000));
        CHECK(write(move,"0",1)<0);
        CHECK(open(GROUP "/test/devices.allow",O_WRONLY)<0);
        CHECK(unshare(CLONE_NEWNS)<0 && errno==EPERM);
        _exit(0);
    }
    expect_success(child);
    CHECK(!rmdir(GROUP "/test"));
    dprintf(1,"CGROUP_PRIVILEGES_PASS\n");
}

static void adoption(void) {
    pid_t helper=fork();
    CHECK(helper>=0);
    if (!helper) {
        int enabled=0, status=0;
        CHECK(!prctl(PR_SET_CHILD_SUBREAPER,1L));
        CHECK(!prctl(PR_GET_CHILD_SUBREAPER,&enabled) && enabled==1);
        pid_t middle=fork();
        CHECK(middle>=0);
        if (!middle) {
            CHECK(!prctl(PR_GET_CHILD_SUBREAPER,&enabled) && !enabled);
            pid_t last=fork();
            CHECK(last>=0);
            _exit(last ? 0 : 42);
        }
        expect_success(middle);
        CHECK(waitpid(-1,&status,0)>0 && WIFEXITED(status) && WEXITSTATUS(status)==42);
        CHECK(!prctl(PR_SET_CHILD_SUBREAPER,0L));
        _exit(0);
    }
    expect_success(helper);
    dprintf(1,"SUBREAPER_PASS\n");
}

static void pipes(void) {
    struct stat metadata;
    int ends[2];
    CHECK(!pipe(ends) && !fchown(ends[1],1000,1000));
    CHECK(!fstat(ends[0],&metadata) && metadata.st_uid==1000 && metadata.st_gid==1000);
    pid_t child=fork();
    CHECK(child>=0);
    if (!child) {
        CHECK(!setuid(1000));
        CHECK(fchown(ends[0],0,0)<0 && errno==EPERM);
        _exit(0);
    }
    expect_success(child);
    close(ends[0]); close(ends[1]);
    CHECK(!mkfifo("/tmp/stream",0600));
    int path=open("/tmp/stream",O_PATH|O_CLOEXEC);
    CHECK(path>=0 && !fstat(path,&metadata) && S_ISFIFO(metadata.st_mode));
    char c;
    CHECK(read(path,&c,1)<0 && errno==EBADF);
    close(path);
    int io=open("/tmp/stream",O_RDWR|O_NONBLOCK);
    CHECK(io>=0 && !fchown(io,1000,1000));
    CHECK(!stat("/tmp/stream",&metadata) && metadata.st_uid==1000 && metadata.st_gid==1000);
    CHECK(!rename("/tmp/stream","/tmp/other") && !mkfifo("/tmp/stream",0600));
    CHECK(fchown(io,1001,1001)<0);
    CHECK(!stat("/tmp/stream",&metadata) && !metadata.st_uid);
    close(io);
    CHECK(!unlink("/tmp/stream") && !unlink("/tmp/other"));
    dprintf(1,"FIFO_PATH_PASS\n");
}

int main(void) {
    proc_tree();
    pipes();
    adoption();
    devices();
    mounts();
    execl("/bin/sh","sh","/tmp/check",(char*)0);
    return 2;
}
