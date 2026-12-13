/* Nexus Home runs as an ordinary Wayland app. No privileged service or telemetry. */
#ifndef AURORA_HOME_H
#define AURORA_HOME_H
#include <sys/statvfs.h>
static bool child_open(const char *,const char *,const char *);
static const struct home_action {
    const char *label,*program,*detail;
    int icon;
} home_actions[]={
    {"Files","files","Browse folders",ICON_FINDER},
    {"Notes","notes","Edit a note",ICON_NOTES},
    {"Photos","photos","View pictures",ICON_PHOTOS},
    {"Terminal","shell","Open a shell",ICON_TERMINAL},
    {"Activity Monitor","monitor","See processes",ICON_MONITOR},
    {"Network","network","Connections",ICON_WEB},
    {"Settings","settings","Personalize",ICON_SETTINGS},
    {"Desktop Help","help","Learn shortcuts",ICON_HELP}
};
static struct {
    int focus,values[3];
    struct mon_cpu previous;
    uint64_t next,unlock;
    uint64_t mem_total,disk_available;
    unsigned tip;
    char status[96];
} hub;

static void home_sample(void){
    struct mon_cpu cpu;
    char buf[4096];
    hub.next=mon_now()+3000;
    hub.values[0]=hub.values[1]=hub.values[2]=-1;
    if(mon_read("/proc/stat",buf,sizeof(buf))&&mon_parse_cpu(buf,&cpu)){
        if(hub.previous.total && cpu.total>hub.previous.total && cpu.busy>=hub.previous.busy)
            hub.values[0]=mon_percent(cpu.busy-hub.previous.busy,cpu.total-hub.previous.total);
        hub.previous=cpu;
    }
    uint64_t used,total;
    if(mon_read("/proc/meminfo",buf,sizeof(buf))&&mon_parse_memory(buf,&used,&total)){
        hub.values[1]=mon_percent(used,total);hub.mem_total=total;
    }
    struct statvfs fs;
    if(!statvfs(home_dir(),&fs)&&fs.f_blocks&&fs.f_bavail<=fs.f_blocks){
        hub.values[2]=mon_percent(fs.f_blocks-fs.f_bavail,fs.f_blocks);
        hub.disk_available=fs.f_bavail*(uint64_t)(fs.f_frsize?fs.f_frsize:fs.f_bsize);
    }
}
static bool home_tick(void){
    int status;
    while(waitpid(-1,&status,WNOHANG)>0)
        if(!WIFEXITED(status)||WEXITSTATUS(status))strcpy(hub.status,"An app exited with an error.");
    if(mon_now()<hub.next)return false;
    home_sample();
    return true;
}
static void home_launch(int index){
    uint64_t now=mon_now();
    if(now<hub.unlock)return;
    hub.unlock=now+450;
    hub.focus=index;
    const struct home_action *action=home_actions+index;
    hub.status[0]=0;
    if(!child_open("/bin/aurora-app",action->program,NULL))
        snprintf(hub.status,sizeof(hub.status),"Could not open %.48s",action->label);
}
static void home_key(int id,char key){
    (void)id;
    unsigned char k=(unsigned char)key;
    if(k>='1'&&k<='8'){home_launch(k-'1');return;}
    if(k=='\n'||k==' '){home_launch(hub.focus);return;}
    if(k==0x80||k==0x81)hub.focus^=4;
    if(k==0x82)hub.focus=(hub.focus+7)%8;
    if(k==0x83||k=='\t')hub.focus=(hub.focus+1)%8;
    if(k==0x84)hub.focus=0;
    if(k==0x85)hub.focus=7;
    if(k=='?'){hub.tip++;hub.status[0]=0;}
}
static int home_top(int h){return h>700?(h-650)/2:20;}
static void home_click(int id,int x,int y){
    int w,h;
    if(!window_content_px(id,NULL,NULL,&w,&h))return;
    int left=w>1016?(w-960)/2:24,span=(w-2*left+12)/4;
    y-=home_top(h);
    if(w<448||h<300)return;
    if(y>=202&&y<390&&x>=left&&x<left+4*span){
        int col=(x-left)/span,row=(y-202)/100;
        if((x-left)%span<span-12&&(y-202)%100<88)home_launch(row*4+col);
    }else if(y>=438&&y<514&&x>=left&&x<w-left)home_launch(4);
    else if(y>=526&&y<565){hub.tip++;hub.status[0]=0;}
}
/* Four ridge lines in normalized coordinates, rendered a column at a time. */
static void home_landscape(int x,int y,int w){
    static const int ridge[4][17]={
        {125,118,123,110,103,108,90,99,59,83,57,76,38,65,50,78,66},
        {133,121,120,126,119,123,110,101,94,68,90,82,71,89,64,76,79},
        {145,138,131,132,140,128,123,114,103,111,90,97,119,112,90,102,90},
        {141,145,137,132,138,130,137,136,130,118,125,118,110,89,100,84,81}
    };
    static const unsigned color[]={0x967bc4,0x705fb2,0x49428a,0x302c60};
    ui_rrect_vgrad(x,y,w,152,18,0x222956,0x8c689f,255);
    int sun=x+w*71/100;
    for(int r=52;r>22;r-=5)ui_circle(sun,y+52,r,0xffb19e,14);
    ui_circle(sun,y+52,23,0xffd7a3,255);
    for(int i=1;i<=43;i++){
        int dx=18+(i*173+11*i*i)%(w-36),dy=11+(i*151+3*i*i)%51;
        if(dx<w*62/100||dx>w*80/100)ui_circle(x+dx,y+dy,i%8?1:2,0xffecde,i%8?92:175);
    }
    for(int i=0;i<w;i++){
        int pos=i*16,idx=pos/w,f=pos%w;
        int margin=i<w-i-1?i:w-i-1;
        int bottom=152;
        if(margin<18){
            int d=18-margin,b=0;while((b+1)*(b+1)+d*d<=324)b++;
            bottom=134+b;
        }
        for(int j=0;j<4;j++){
            int top=(ridge[j][idx]*(w-f)+ridge[j][idx+1]*f)/w;
            if(top<bottom)ui_blend_rect(x+i,y+top,1,bottom-top,color[j],255);
        }
        int fade=195-(i*285/w);
        if(fade>0)ui_blend_rect(x+i,y+(152-bottom),1,2*bottom-152,0x191c42,fade);
    }
}
static void home_draw(int id,int a,int b,int c,int d){
    (void)a;(void)b;(void)c;(void)d;
    int x,y,w,h;
    if(!window_content_px(id,&x,&y,&w,&h))return;
    appui_px_fill(x,y,w,h,0x191a21);
    int left=w>1016?(w-960)/2:24;
    x+=left;w-=left*2;y+=home_top(h);
    if(w<400||h<300)return;
    home_landscape(x,y,w);
    time_t now=time(NULL);struct tm tm;
    char date[80]="NexusOS",clock[20]="",label[80];
    if(localtime_r(&now,&tm)){
        strftime(date,sizeof(date),"%A, %d %B",&tm);
        strftime(clock,sizeof(clock),"%H:%M",&tm);
    }
    ui_text(x+26,y+15,date,UF_UIB,0xe0dcff);
    ui_text(x+20,y+31,clock,UF_HUGE,0xffffff);
    appui_px_text(x,y+171,"Quick access",APPUI_F_BOLD,APPUI_TEXT);
    appui_px_text_r(x+w,y+173,"Press 1 to 8 to launch",APPUI_F_SMALL,0xb9bbca);
    int span=(w+12)/4;
    for(int i=0;i<8;i++){
        int l=x+(i%4)*span,t=y+202+(i/4)*100,tw=span-12;
        const struct home_action *action=home_actions+i;
        ui_rrect(l,t,tw,88,14,i==hub.focus?0x32334a:0x272932,255);
        if(i==hub.focus)ui_rrect_stroke(l,t,tw,88,14,0xb3a4fc,255);
        ui_icon(action->icon,l+13,t+25,36);
        const char *title=action->label;
        if(i==4&&appui_px_text_w(title,APPUI_F_BOLD)>tw-66)title="Activity";
        appui_px_text(l+58,t+22,title,APPUI_F_BOLD,APPUI_TEXT);
        appui_px_text(l+58,t+47,action->detail,APPUI_F_SMALL,0xb9bbca);
        char digit[2]={(char)('1'+i),0};
        appui_px_text_r(l+tw-9,t+5,digit,APPUI_F_SMALL,0xa5a5bb);
    }
    appui_px_text(x,y+407,"System activity",APPUI_F_BOLD,APPUI_TEXT);
    appui_px_text_r(x+w,y+409,"Updated every 3 seconds",APPUI_F_SMALL,0xb9bbca);
    int card=(w+12)/3;
    const char *labels[]={"CPU","Memory","Storage"};
    for(int i=0;i<3;i++){
        int l=x+card*i,t=y+438,cw=card-12,v=hub.values[i];
        ui_rrect(l,t,cw,76,14,0x272932,255);
        snprintf(label,sizeof(label),"%s",labels[i]);
        if(i==1&&v>=0)snprintf(label,sizeof(label),"Memory  /  %.1f GiB",hub.mem_total/1048576.);
        if(i==2&&v>=0)snprintf(label,sizeof(label),"Disk  /  %.1f GiB free",hub.disk_available/1073741824.);
        appui_px_text(l+14,t+14,label,APPUI_F_BODY,0xd1d2df);
        if(v<0)strcpy(label,i?"N/A":"...");
        else snprintf(label,sizeof(label),"%d%%",(v+5)/10);
        appui_px_text_r(l+cw-14,t+14,label,APPUI_F_BOLD,APPUI_TEXT);
        ui_rrect(l+14,t+46,cw-28,7,3,0x444652,255);
        if(v>0){
            int fill=(cw-28)*v/1000;
            ui_rrect(l+14,t+46,fill<3?3:fill,7,3,v>920?0xffac77:i==0?0x8bbaff:i==1?0xb69aff:0x60d9c1,255);
        }
    }
    const char *tips[]={"Ctrl+Space finds apps by task. Try 'pair bluetooth' or 'ram kitni hai'.",
        "F3 shows all workspaces. Super+1 to Super+4 switches desktops.",
        "In Files, Ctrl+L opens a folder by path. Ctrl+B shows this folder's Trash.",
        "Press Ctrl+Alt+T for Terminal. Type shell for an interactive session."};
    appui_px_text(x,y+538,*hub.status?hub.status:tips[hub.tip%4],APPUI_F_SMALL,0xb9bbca);
    appui_px_text_r(x+w,y+538,"Next tip   ?",APPUI_F_SMALL,0xc3b0ff);
}
static int home_open(void){
    home_sample();
    int id=window_create("Nexus Home",0,0,112,39,home_draw,home_key);
    if(id>=0)window_set_on_click(id,home_click);
    return id;
}
#endif
