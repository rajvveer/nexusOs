/* One explicitly selected, versioned folder pair per desktop user.
 * All relative paths here live in $HOME/.nexus-cloud in a CLI process.
 * The run lock follows the detached worker, never a reusable PID file. */
#ifndef AURORA_CLOUD_SYNC_H
#define AURORA_CLOUD_SYNC_H
#include <signal.h>
#include <sys/file.h>
#include <sys/random.h>
#include <time.h>

#ifdef TEST_CLOUD_SYNC
#define CLOUD_MIN_INTERVAL 1
#else
#define CLOUD_MIN_INTERVAL 60
#endif

struct cloud_job {
    char local[PATH_MAX],remote[PATH_MAX];
    unsigned interval;
};

static int cloud_save(const char *name,const char *data) {
    char tmp[]="pending-XXXXXX";
    int fd=mkstemp(tmp);
    if (fd<0) return -1;
    size_t len=strlen(data);
    int ok=write(fd,data,len)==(ssize_t)len && !fsync(fd);
    if (close(fd)) ok=0;
    if (ok && !rename(tmp,name)) return 0;
    unlink(tmp);
    return -1;
}

static int cloud_file(const char *name,int flags) {
    int fd=open(name,flags|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK,0600);
    struct stat st;
    if (fd>=0 && (fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_uid!=getuid() || (st.st_mode&022))) {
        close(fd);
        return -1;
    }
    return fd;
}

static int cloud_job_valid(const struct cloud_job *job) {
    const char *home=getenv("HOME");
    size_t n=strlen(home);
    char actual[PATH_MAX],history[PATH_MAX];
    struct stat st;
    if (job->interval<CLOUD_MIN_INTERVAL || job->interval>86400 ||
        strncmp(job->local,home,n) || job->local[n]!='/' || !job->local[n+1] ||
        strstr(job->local,"/.") || strpbrk(job->local,":\r\n\\") ||
        !realpath(job->local,actual) || strcmp(actual,job->local) ||
        stat(actual,&st) || !S_ISDIR(st.st_mode) ||
        !cloud_remote(job->remote) || !strchr(job->remote,':')[1] ||
        job->remote[strlen(job->remote)-1]=='/' || strstr(job->remote,"/.") ||
        strchr(job->remote,':')[1]=='.' || strstr(job->local,".nexus-versions") ||
        strstr(job->remote,".nexus-versions")) return 0;
    if (snprintf(history,sizeof(history),"%s.nexus-versions",actual)>=(int)sizeof(history)) return 0;
    return lstat(history,&st) ? errno==ENOENT : S_ISDIR(st.st_mode);
}

static int cloud_job_read(struct cloud_job *job) {
    int fd=cloud_file("job",O_RDONLY);
    if (fd<0) return -1;
    FILE *file=fdopen(fd,"r");
    if (!file) {close(fd);return -1;}
    int ok=fscanf(file,"v1 %u",&job->interval)==1 && fgetc(file)=='\n' &&
           fgets(job->local,sizeof(job->local),file) && strchr(job->local,'\n') &&
           fgets(job->remote,sizeof(job->remote),file) && strchr(job->remote,'\n') &&
           fgetc(file)==EOF && !ferror(file);
    fclose(file);
    if (!ok) return -1;
    job->local[strcspn(job->local,"\n")]=0;
    job->remote[strcspn(job->remote,"\n")]=0;
    return cloud_job_valid(job) ? 0 : -1;
}

static int cloud_enabled(void) {return access("active",F_OK)==0;}

/* Hold the worker lock while the sender finishes or is reaped. Stop has
 * no reason to signal a PID read from disk, even after a failed boot. */
static int cloud_pass(const struct cloud_job *job,int upload) {
    const char *src=upload ? job->local : job->remote;
    const char *dest=upload ? job->remote : job->local;
    char archive[PATH_MAX+96];
    unsigned long long nonce;
    if (!cloud_enabled() || !cloud_job_valid(job) ||
        getrandom(&nonce,sizeof(nonce),0)!=(ssize_t)sizeof(nonce)) return 1;
    snprintf(archive,sizeof(archive),"%s.nexus-versions/%lld-%016llx",dest,(long long)time(NULL),nonce);
    pid_t child=fork();
    if (child<0) return 1;
    if (!child) {
        execl("/usr/bin/rclone","rclone","copy","--update","--backup-dir",archive,
              "--exclude=rclone.conf*","--exclude=.*","--exclude=.*/","--exclude=*.partial",
              "--no-update-dir-modtime","--copy-links=false","--links=false",
              "--transfers=2","--checkers=2","--ask-password=false","--retries=1",
              "--low-level-retries=2","--contimeout=15s","--timeout=60s",
              "--max-duration=15m","--",src,dest,(char *)NULL);
        _exit(127);
    }
    int status,stopping=0;
    for (unsigned ticks=0;;ticks++) {
        pid_t r=waitpid(child,&status,WNOHANG);
        if (r==child) return WIFEXITED(status) && !stopping ? WEXITSTATUS(status) : 1;
        if (r<0 && errno!=EINTR) return 1;
        if (stopping || ticks>=4800 || !cloud_enabled()) {
            if (!stopping) kill(child,SIGTERM);
            if (++stopping==11) kill(child,SIGKILL);
        }
        usleep(200000);
    }
}

static int cloud_worker(const struct cloud_job *job) {
    if (setsid()<0) return 1;
    int nullfd=open("/dev/null",O_RDWR);
    if (nullfd<0) return 1;
    for (int i=0;i<3;i++) if (dup2(nullfd,i)<0) return 1;
    if (nullfd>2) close(nullfd);
    signal(SIGCHLD,SIG_DFL);
    unsigned rounds=0,errors=0;
    while (cloud_enabled()) {
        int rc=cloud_pass(job,1);
        if (!rc && cloud_enabled()) rc=cloud_pass(job,0);
        if (!cloud_enabled()) break;
        errors=rc ? errors+1 : 0;
        char summary[128];
        snprintf(summary,sizeof(summary),"cycles=%u errors=%u exit=%d time=%lld\n",
                 ++rounds,errors,rc,(long long)time(NULL));
        if (cloud_save("result",summary) || errors>=3) return 1;
        unsigned delay=job->interval;
        if (errors && delay<CLOUD_MIN_INTERVAL*errors) delay=CLOUD_MIN_INTERVAL*errors;
        while (delay-- && cloud_enabled()) sleep(1);
    }
    return 0;
}

static int cloud_sync_command(int argc,char **argv) {
    int stop=argc==1 && !strcmp(argv[0],"stop");
    int status=argc==1 && !strcmp(argv[0],"status");
    int resume=argc==1 && !strcmp(argv[0],"resume");
    int start=argc>=1 && !strcmp(argv[0],"start");
    int login=start && argc>1 && !strcmp(argv[argc-1],"--login");
    if (login) argc--;
    if ((!stop && !status && !resume && !start) || (start && argc!=1 && argc!=3 && argc!=4))
        return cloud_help(2);
    umask(0077);
    const char *home=getenv("HOME");
    struct stat st;
    if (!home || home[0]!='/' || !home[1] || chdir(home)) return 1;
    if (resume && access(".nexus-cloud/login",F_OK)) return 0;
    if (start && mkdir(".nexus-cloud",0700) && errno!=EEXIST) return 1;
    if (lstat(".nexus-cloud",&st)) {
        if (errno!=ENOENT) return 1;
        puts("Cloud sync stopped. No saved job.");
        return 0;
    }
    if (!S_ISDIR(st.st_mode) || st.st_uid!=getuid() || (st.st_mode&022) || chdir(".nexus-cloud")) {
        fputs("Cloud sync requires a private state directory in your home.\n",stderr);
        return 1;
    }
    int control=cloud_file("control",O_RDWR|O_CREAT);
    int lock=cloud_file("worker",O_RDWR|O_CREAT);
    if (control<0 || lock<0 || flock(control,LOCK_EX)) {perror("Cloud sync control");return 1;}
    int running=flock(lock,LOCK_EX|LOCK_NB);
    if (running && errno!=EWOULDBLOCK) {perror("Cloud sync lock");return 1;}
    if (status) {
        printf("Cloud sync %s, login %s.\n",running?"running":"stopped",access("login",F_OK)?"off":"on");
        int fd=cloud_file("result",O_RDONLY);
        if (fd>=0) {
            char buf[128];
            ssize_t n=read(fd,buf,sizeof(buf)-1);
            if (n>0) {
                buf[n]=0;
                unsigned cycles,errors;
                int code;
                long long epoch;
                if (sscanf(buf,"cycles=%u errors=%u exit=%d time=%lld",&cycles,&errors,&code,&epoch)==4)
                    printf("Completed %u cycles, %u consecutive errors. Last exit %d at Unix time %lld.\n",cycles,errors,code,epoch);
                else if (running) puts("Starting first cycle.");
            }
            close(fd);
        }
        return 0;
    }
    if (stop) {
        if ((unlink("login") && errno!=ENOENT) || (unlink("active") && errno!=ENOENT)) return 1;
        for (int i=0;running && i<50;i++) {
            usleep(100000);
            running=flock(lock,LOCK_EX|LOCK_NB);
        }
        if (running) {fputs("Stop requested. Worker is still exiting.\n",stderr);return 1;}
        puts("Cloud sync stopped. Login disabled.");
        return 0;
    }
    if (running) {
        if (!resume) fputs("Cloud sync already running. Stop it before changing folders.\n",stderr);
        return resume ? 0 : 1;
    }
    if (resume && access("login",F_OK)) return 0;
    struct cloud_job job={.interval=300};
    if (argc>=3) {
        if (strlen(argv[1])>=PATH_MAX-1 || strlen(argv[2])>=PATH_MAX-1) return 2;
        strcpy(job.local,argv[1]);
        strcpy(job.remote,argv[2]);
        if (argc==4) {
            char *end;
            unsigned long seconds=strtoul(argv[3],&end,10);
            if (*end || seconds>86400) return 2;
            job.interval=(unsigned)seconds;
        }
        if (!cloud_job_valid(&job)) {
            fputs("Choose an existing absolute directory under HOME, a named remote subfolder and 60-86400 seconds.\n",stderr);
            return 2;
        }
    } else if (cloud_job_read(&job)) {
        fputs("No usable cloud job. Check the selected folder or configure sync start again.\n",stderr);
        return 1;
    }
    if (access("/usr/bin/rclone",X_OK)) {perror("Install the cloud client");return 1;}
    if (!resume && unlink("login") && errno!=ENOENT) return 1;
    if (argc>=3) {
        char data[2*PATH_MAX+32];
        snprintf(data,sizeof(data),"v1 %u\n%s\n%s\n",job.interval,job.local,job.remote);
        if (cloud_save("job",data)) return 1;
    }
    if (cloud_save("active","1\n") || cloud_save("result","Starting first cycle.\n") ||
        (login && cloud_save("login","1\n"))) return 1;
    pid_t child=fork();
    if (child<0) {unlink("active");unlink("login");return 1;}
    if (!child) {
        close(control);
        int rc=cloud_worker(&job);
        unlink("active");
        _exit(rc);
    }
    if (!resume) printf("Cloud sync started every %u seconds. Replaced files go to sibling .nexus-versions folders.\n",job.interval);
    return 0;
}
#endif
