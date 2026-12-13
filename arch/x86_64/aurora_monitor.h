/* Activity Monitor. The NexusOS procfs in procext.c provides system and
 * process counters in the same clock ticks and reports RSS in 4 KiB pages. */
#ifndef NEXUS_AURORA_MONITOR_H
#define NEXUS_AURORA_MONITOR_H
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct mon_cpu { uint64_t total,busy; };
struct mon_process {
    uint64_t start,ticks,kib;
    int pid,threads,cpu;
    char name[32],state;
};
static bool mon_parse_cpu(const char *data,struct mon_cpu *cpu){
    unsigned long long user,nice,system,idle,wait=0,irq=0,soft=0,steal=0;
    if(strncmp(data,"cpu ",4))return false;
    if(sscanf(data,"cpu %llu %llu %llu %llu %llu %llu %llu %llu",
              &user,&nice,&system,&idle,&wait,&irq,&soft,&steal)<4)return false;
    cpu->busy=user+nice+system+irq+soft+steal;
    cpu->total=cpu->busy+idle+wait;
    return cpu->total>=cpu->busy;
}
static bool mon_parse_memory(const char *data,uint64_t *used,uint64_t *total){
    const char *t=strstr(data,"MemTotal:"),*a=strstr(data,"MemAvailable:");
    unsigned long long size,free_kib;
    if(!t||!a||sscanf(t,"MemTotal: %llu",&size)!=1||
       sscanf(a,"MemAvailable: %llu",&free_kib)!=1||!size||free_kib>size)return false;
    *used=size-free_kib;*total=size;
    return true;
}
static bool mon_parse_process(const char *data,struct mon_process *out){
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
static int mon_percent(uint64_t value,uint64_t total){
    if(!total)return -1;
    if(value>=total)return 1000;
    return (int)(1000.0*(double)value/(double)total+0.5);
}
static int mon_usage(const struct mon_process *row,const struct mon_process *last,uint64_t elapsed){
    if(!last||last->pid!=row->pid||last->start!=row->start||row->ticks<last->ticks)return -1;
    return mon_percent(row->ticks-last->ticks,elapsed);
}
#ifndef AURORA_MONITOR_MODEL_ONLY
#include <dirent.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include "../../kernel/window.h"
#include "../../kernel/appui.h"

enum mon_sort { MON_NAME, MON_PID, MON_THREADS, MON_MEMORY, MON_CPU };
enum { MON_POINTS=60, MON_TABLE=176, MON_ROW=29, MON_INTERVAL=2000 };
static struct {
    struct mon_process *rows,**view;
    int count,matches,first,visible;
    enum mon_sort order;
    bool active,reverse,paused,editing,have_cpu;
    char filter[20],warning[96];
    struct mon_cpu cpu;
    uint64_t next,used,total;
    int recent[2][MON_POINTS],points;
} mon;
static int mon_pid_order(const void *a,const void *b){
    const struct mon_process *x=a,*y=b;
    return (x->pid>y->pid)-(x->pid<y->pid);
}
static int mon_view_order(const void *a,const void *b){
    const struct mon_process *x=*(struct mon_process *const *)a,*y=*(struct mon_process *const *)b;
    int result=0;
    switch(mon.order){
    case MON_NAME:result=strcasecmp(x->name,y->name);break;
    case MON_PID:result=mon_pid_order(x,y);break;
    case MON_THREADS:result=y->threads-x->threads;break;
    case MON_MEMORY:result=(x->kib<y->kib)-(x->kib>y->kib);break;
    case MON_CPU:result=y->cpu-x->cpu;break;
    }
    if(result)return mon.reverse?-result:result;
    if(x->kib!=y->kib)return x->kib<y->kib?1:-1;
    return mon_pid_order(x,y);
}
static void monitor_scroll(int direction){
    if(!mon.active)return;
    int last=mon.matches-mon.visible;
    long next=(long)mon.first+direction;
    mon.first=last<=0||next<0?0:next>last?last:(int)next;
}
static void mon_filter(void){
    mon.matches=0;
    for(int i=0;i<mon.count;i++){
        struct mon_process *row=mon.rows+i;
        if(*mon.filter&&!strcasestr(row->name,mon.filter)){
            char pid[16];snprintf(pid,sizeof(pid),"%d",row->pid);
            if(!strstr(pid,mon.filter))continue;
        }
        mon.view[mon.matches++]=row;
    }
    if(mon.matches>1)qsort(mon.view,(size_t)mon.matches,sizeof(*mon.view),mon_view_order);
    monitor_scroll(0);
}
static bool mon_read(const char *file,char *buf,size_t capacity){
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
static uint64_t mon_now(void){
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC,&ts);
    return (uint64_t)ts.tv_sec*1000+ts.tv_nsec/1000000;
}
static void mon_sample(void){
    char data[2048];
    struct mon_cpu cpu={0};
    bool valid=mon_read("/proc/stat",data,sizeof(data))&&mon_parse_cpu(data,&cpu);
    uint64_t elapsed=valid&&mon.have_cpu&&cpu.total>mon.cpu.total?cpu.total-mon.cpu.total:0;
    int busy=cpu.busy<mon.cpu.busy?-1:mon_percent(cpu.busy-mon.cpu.busy,elapsed);
    uint64_t used=0,total=0;
    if(mon_read("/proc/meminfo",data,sizeof(data)))mon_parse_memory(data,&used,&total);
    DIR *dir=opendir("/proc");
    struct mon_process *rows=NULL;
    int count=0,capacity=0,skipped=0;
    bool failed=!dir;
    while(dir){
        errno=0;
        struct dirent *entry=readdir(dir);
        if(!entry){failed=errno!=0;break;}
        const char *name=entry->d_name;
        if(!*name||name[strspn(name,"0123456789")]||strlen(name)>10)continue;
        char file[48];snprintf(file,sizeof(file),"/proc/%s/stat",name);
        struct mon_process row={0};
        if(!mon_read(file,data,sizeof(data))||!mon_parse_process(data,&row)){skipped++;continue;}
        if(count==capacity){
            if(capacity>INT_MAX/2){failed=true;break;}
            capacity=capacity?capacity*2:64;
            struct mon_process *more=realloc(rows,(size_t)capacity*sizeof(*rows));
            if(!more){failed=true;break;}
            rows=more;
        }
        const struct mon_process *last=mon.count?bsearch(&row,mon.rows,(size_t)mon.count,sizeof(row),mon_pid_order):NULL;
        row.cpu=mon_usage(&row,last,elapsed);
        rows[count++]=row;
    }
    if(dir)closedir(dir);
    mon.next=mon_now()+MON_INTERVAL;
    struct mon_process **view=count?malloc((size_t)count*sizeof(*view)):NULL;
    if(failed||(count&&!view)){
        free(rows);free(view);
        strcpy(mon.warning,"Refresh failed. Last sample retained.");
        return;
    }
    *mon.warning=0;
    if(skipped)snprintf(mon.warning,sizeof(mon.warning),"%d unavailable",skipped);
    if(count>1)qsort(rows,(size_t)count,sizeof(*rows),mon_pid_order);
    free(mon.rows);free(mon.view);
    mon.rows=rows;mon.view=view;mon.count=count;
    mon.used=used;mon.total=total;mon.cpu=cpu;mon.have_cpu=valid;
    if(mon.points<MON_POINTS)mon.points++;
    for(int i=0;i<2;i++){
        int *data_points=mon.recent[i];
        memmove(data_points,data_points+1,(MON_POINTS-1)*sizeof(*data_points));
        data_points[MON_POINTS-1]=i?mon_percent(used,total):busy;
    }
    mon_filter();
}
static bool monitor_tick(void){
    if(!mon.active||mon.paused||mon_now()<mon.next)return false;
    mon_sample();return true;
}
static void mon_toggle(void){
    mon.paused=!mon.paused;
    if(!mon.paused)mon_sample();
}
static void mon_key(int id,char key){
    (void)id;
    unsigned char k=(unsigned char)key;
    if(k==0x80||k==0x81){monitor_scroll(k==0x80?-1:1);return;}
    if(k==0x84||k==0x85){monitor_scroll(k==0x84?-mon.count:mon.count);return;}
    if(k==18){mon_sample();return;}
    if(k==27){mon.editing=false;*mon.filter=0;}
    else if(k=='\n'){mon.editing=false;return;}
    else if(!mon.editing&&k==' '){mon_toggle();return;}
    else if(!mon.editing&&k=='/'){mon.editing=true;return;}
    else {
        size_t n=strlen(mon.filter);
        if(k=='\b'){if(n)mon.filter[n-1]=0;}
        else if(k>=32&&k<127&&n+1<sizeof(mon.filter)){mon.filter[n]=key;mon.filter[n+1]=0;}
        else return;
        mon.editing=true;
    }
    mon.first=0;mon_filter();
}
static void mon_click(int id,int x,int y){
    int w;
    if(!window_content_px(id,NULL,NULL,&w,NULL))return;
    mon.editing=false;
    if(y>=12&&y<44){
        if(x>=w-114&&x<w-16)mon_sample();
        else if(x>=w-220&&x<w-122)mon_toggle();
        else if(x>=w-476&&x<w-232)mon.editing=true;
    }else if(y>=MON_TABLE-32&&y<MON_TABLE){
        if(x>=w-475&&x<w-345)return; /* state column */
        enum mon_sort column=x>=w-127?MON_CPU:x>=w-252?MON_MEMORY:x>=w-345?MON_THREADS:x>=w-580?MON_PID:MON_NAME;
        mon.reverse=column==mon.order?!mon.reverse:false;
        mon.order=column;mon.first=0;mon_filter();
    }
}
static void mon_graph(int x,int y,int w,int index){
    const int *points=mon.recent[index];
    int value=mon.points?points[MON_POINTS-1]:-1;
    uint32_t color=index?0x6cd9b0:0x65acff;
    appui_px_card(x,y,w,78,12,APPUI_PANEL);
    appui_px_text(x+14,y+9,index?"Memory in use":"CPU usage",APPUI_F_BODY,APPUI_SUBTLE);
    char label[64];
    if(value<0)strcpy(label,!index&&mon.have_cpu?"Sampling...":"Unavailable");
    else snprintf(label,sizeof(label),"%d.%d%%",value/10,value%10);
    int end=appui_px_text(x+14,y+35,label,APPUI_F_TITLE,color);
    int left=x+w/2+6;
    if(index&&mon.total){
        snprintf(label,sizeof(label),"%llu / %llu MiB",(unsigned long long)(mon.used/1024),(unsigned long long)(mon.total/1024));
        int needed=end+22+appui_px_text_w(label,APPUI_F_SMALL);
        if(needed<=x+w-140){
            if(needed>left)left=needed;
            appui_px_text(end+10,y+41,label,APPUI_F_SMALL,APPUI_TEXT);
        }
    }
    int width=x+w-left-14;
    for(int i=0;i<3;i++)appui_px_sep(left,y+14+25*i,width);
    for(int i=MON_POINTS-mon.points;i<MON_POINTS;i++){
        if(points[i]<0)continue;
        int a=width*i/MON_POINTS,b=width*(i+1)/MON_POINTS;
        int height=(points[i]*50+999)/1000;
        if(!height)height=1;
        appui_px_fill(left+a,y+65-height,b-a-1,height,color);
    }
}
static const char *mon_state(char state){
    switch(state){
    case 'R':return "Running";
    case 'S':return "Sleeping";
    case 'D':return "Waiting";
    case 'T':return "Stopped";
    case 'Z':return "Zombie";
    default:return "Other";
    }
}
static void mon_draw(int id,int a,int b,int c,int d){
    (void)a;(void)b;(void)c;(void)d;
    int x,y,w,h;
    if(!window_content_px(id,&x,&y,&w,&h))return;
    appui_px_fill(x,y,w,h,APPUI_BG);
    int right=x+w;
    appui_px_text(x+18,y+16,"Activity Monitor",APPUI_F_BOLD,APPUI_TEXT);
    const char *query=mon.filter;
    while(*query&&appui_px_text_w(query,APPUI_F_BODY)>216)query++;
    appui_px_field(right-476,y+12,244,32,query,mon.editing?(int)strlen(query): -1);
    if(!*mon.filter&&!mon.editing)appui_px_text(right-464,y+19,"Filter name or PID",APPUI_F_BODY,APPUI_SUBTLE);
    appui_px_button(right-220,y+12,98,32,mon.paused?"Resume":"Pause",mon.paused);
    appui_px_button(right-114,y+12,98,32,"Refresh",false);
    int card=(w-44)/2;
    mon_graph(x+16,y+56,card,0);mon_graph(x+28+card,y+56,card,1);
    const char *names[]={"Process","PID","Threads","Memory","CPU"};
    int columns[]={x+24,right-503,right-268,right-141,right-27};
    int header=y+MON_TABLE-26;
    char buf[128];
    for(int i=0;i<5;i++){
        bool sorted=(int)mon.order==i;
        bool up=(i<=MON_PID)!=mon.reverse;
        snprintf(buf,sizeof(buf),"%s%s",names[i],sorted?(up?"  ^":"  v"):"");
        if(!i)appui_px_text(columns[i],header,buf,APPUI_F_SMALL,sorted?0x65acff:APPUI_SUBTLE);
        else appui_px_text_r(columns[i],header,buf,APPUI_F_SMALL,sorted?0x65acff:APPUI_SUBTLE);
    }
    appui_px_text(right-460,header,"State",APPUI_F_SMALL,APPUI_SUBTLE);
    appui_px_sep(x+16,y+MON_TABLE-3,w-32);
    mon.visible=(h-MON_TABLE-34)/MON_ROW;
    if(mon.visible<1)mon.visible=1;
    monitor_scroll(0);
    for(int r=0;r<mon.visible&&mon.first+r<mon.matches;r++){
        const struct mon_process *row=mon.view[mon.first+r];
        int py=y+MON_TABLE+r*MON_ROW;
        if(r%2)appui_px_card(x+13,py,w-26,MON_ROW,6,APPUI_PANEL);
        py+=5;
        appui_px_text(columns[0],py,row->name[0]?row->name:"(unnamed)",APPUI_F_BODY,APPUI_TEXT);
        snprintf(buf,sizeof(buf),"%d",row->pid);
        appui_px_text_r(columns[1],py,buf,APPUI_F_BODY,APPUI_SUBTLE);
        appui_px_text(right-460,py,mon_state(row->state),APPUI_F_BODY,row->state=='R'?0x6cd9b0:APPUI_SUBTLE);
        snprintf(buf,sizeof(buf),"%d",row->threads);
        appui_px_text_r(columns[2],py,buf,APPUI_F_BODY,APPUI_TEXT);
        if(row->kib>=1024)snprintf(buf,sizeof(buf),"%.1f MiB",(double)row->kib/1024.0);
        else snprintf(buf,sizeof(buf),"%u KiB",(unsigned)row->kib);
        appui_px_text_r(columns[3],py,buf,APPUI_F_BODY,APPUI_TEXT);
        if(row->cpu<0)strcpy(buf,"--");else snprintf(buf,sizeof(buf),"%d.%d%%",row->cpu/10,row->cpu%10);
        appui_px_text_r(columns[4],py,buf,APPUI_F_BODY,row->cpu>0?0x8ec5fd:APPUI_SUBTLE);
    }
    if(!mon.matches)appui_px_text_c(x+w/2,y+MON_TABLE+32,*mon.filter?"No matching processes. Esc clears the filter.":"No processes available.",APPUI_F_BODY,APPUI_SUBTLE);
    if(mon.matches>mon.visible){
        int track=mon.visible*MON_ROW;
        int size=(int)((long)track*mon.visible/mon.matches);if(size<12)size=12;
        int top=(int)((long)(track-size)*mon.first/(mon.matches-mon.visible));
        appui_px_card(right-9,y+MON_TABLE+top,4,size,2,APPUI_FAINT);
    }
    appui_px_sep(x+16,y+h-33,w-32);
    snprintf(buf,sizeof(buf),"%d of %d processes    %s",mon.matches,mon.count,
             *mon.warning?mon.warning:mon.paused?"Paused":"Updates every 2 seconds");
    appui_px_text(x+18,y+h-25,buf,APPUI_F_SMALL,*mon.warning?APPUI_ORANGE:APPUI_SUBTLE);
    appui_px_text_r(right-18,y+h-25,"CPU across all cores    Memory shows resident pages",APPUI_F_SMALL,APPUI_SUBTLE);
}
static void monitor_cleanup(void){
    free(mon.rows);free(mon.view);
    memset(&mon,0,sizeof(mon));
}
static int monitor_open(void){
    int id=window_create("Activity Monitor",0,0,112,38,mon_draw,mon_key);
    if(id<0)return id;
    mon.active=true;mon.order=MON_CPU;mon.visible=1;
    window_set_on_click(id,mon_click);
    mon_sample();
    printf("[64] AURORA MONITOR processes=%d memory_kib=%llu\n",mon.count,(unsigned long long)mon.total);fflush(stdout);
    return id;
}
#endif
#endif
