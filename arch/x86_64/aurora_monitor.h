/* Reading /proc for Activity Monitor and Nexus Home. The NexusOS procfs in procext.c provides system and
 * process counters in the same clock ticks and reports RSS in 4 KiB pages. */
#ifndef NEXUS_AURORA_MONITOR_H
#define NEXUS_AURORA_MONITOR_H
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct mon_cpu { uint64_t total,busy; };
struct mon_process {
    uint64_t start,ticks,kib;
    int pid,threads,cpu;
    char name[32],state;
};
static inline bool mon_parse_cpu(const char *data,struct mon_cpu *cpu){
    unsigned long long user,nice,system,idle,wait=0,irq=0,soft=0,steal=0;
    if(strncmp(data,"cpu ",4))return false;
    if(sscanf(data,"cpu %llu %llu %llu %llu %llu %llu %llu %llu",
              &user,&nice,&system,&idle,&wait,&irq,&soft,&steal)<4)return false;
    cpu->busy=user+nice+system+irq+soft+steal;
    cpu->total=cpu->busy+idle+wait;
    return cpu->total>=cpu->busy;
}
static inline bool mon_parse_memory(const char *data,uint64_t *used,uint64_t *total){
    const char *t=strstr(data,"MemTotal:"),*a=strstr(data,"MemAvailable:");
    unsigned long long size,free_kib;
    if(!t||!a||sscanf(t,"MemTotal: %llu",&size)!=1||
       sscanf(a,"MemAvailable: %llu",&free_kib)!=1||!size||free_kib>size)return false;
    *used=size-free_kib;*total=size;
    return true;
}
static inline bool mon_parse_process(const char *data,struct mon_process *out){
    /* comm may contain spaces and closing parentheses, even a newline. */
    char *end;
    long pid=strtol(data,&end,10);
    const char *right=strrchr(data,')');
    if(pid<=0||pid>INT_MAX||strncmp(end," (",2)||!right||right<end+2||
       right[1]!=' '||!right[2]||right[3]!=' ')return false;
    const char *name=end+2;
    size_t n=(size_t)(right-name);
    if(n>=sizeof(out->name))n=sizeof(out->name)-1;
    for(size_t i=0;i<n;i++)out->name[i]=(unsigned char)name[i]>=32&&(unsigned char)name[i]<127?name[i]:'?';
    out->name[n]=0;out->pid=(int)pid;out->state=right[2];out->cpu=-1;
    const char *at=right+4;
    for(int field=4;field<=24;field++){
        errno=0;
        unsigned long long value=strtoull(at,&end,10);
        if(errno||end==at||(*end&&*end!=' '&&*end!='\n'))return false;
        if(field==14)out->ticks=value;
        if(field==15){if(UINT64_MAX-out->ticks<value)return false;out->ticks+=value;}
        if(field==20){if(value>INT_MAX)return false;out->threads=(int)value;}
        if(field==22)out->start=value;
        if(field==24){if(value>UINT64_MAX/4)return false;out->kib=value*4;}
        at=end;
    }
    return true;
}
/* All percentages are tenths of a percent of total machine capacity.
 * A new PID, recycled PID or counter reset needs a fresh baseline. */
static inline int mon_percent(uint64_t value,uint64_t total){
    if(!total)return -1;
    if(value>=total)return 1000;
    return (int)(1000.0*(double)value/(double)total+0.5);
}
static inline int mon_usage(const struct mon_process *row,const struct mon_process *last,uint64_t elapsed){
    if(!last||last->pid!=row->pid||last->start!=row->start||row->ticks<last->ticks)return -1;
    return mon_percent(row->ticks-last->ticks,elapsed);
}
static inline bool mon_read(const char *file,char *buf,size_t capacity){
    int fd=open(file,O_RDONLY|O_CLOEXEC);
    if(fd<0)return false;
    /* NexusOS regenerates /proc on each read. All required fields are at
     * the front of each record. Avoid a second address-space walk for EOF. */
    ssize_t n;
    do n=read(fd,buf,capacity-1);while(n<0&&errno==EINTR);
    close(fd);
    if(n<=0)return false;
    buf[n]=0;return true;
}
#endif
