/* The command runner in aurora_extra.c owns the window. A PTY is allocated
 * only on request so minimal images without a shell retain the same runner. */
#ifndef NEXUS_AURORA_TTY_H
#define NEXUS_AURORA_TTY_H
#include <sys/ioctl.h>
#include "aurora_tty_screen.h"

static struct vt_screen *tty;
static pid_t tty_pid=-1;
static int tty_master=-1;
static const char *tty_shell;
static bool tty_full;

static void tty_size(int w,int h){
    int cols=(w-24)/8,rows=(h-49)/16;
    int old_cols=tty->cols,old_rows=tty->rows;
    vt_resize(tty,cols,rows);
    if(tty->cols==old_cols&&tty->rows==old_rows)return;
    struct winsize size={.ws_row=tty->rows,.ws_col=tty->cols};
    if(tty_master>=0)ioctl(tty_master,TIOCSWINSZ,&size);
}
static void tty_release(void){
    if(tty_master>=0)close(tty_master);
    tty_master=-1;
    free(tty);tty=NULL;
}
static void tty_cleanup(void){
    /* Master hangup notifies the controlling session. Only signal our own
     * unreaped child if a custom shell ignores the hangup. */
    tty_release();
    if(tty_pid<=0)return;
    for(int i=0;i<20;i++){
        pid_t pid=waitpid(tty_pid,NULL,WNOHANG);
        if(pid==tty_pid||(pid<0&&errno==ECHILD)){tty_pid=-1;return;}
        usleep(10000);
    }
    kill(tty_pid,SIGKILL);
    while(waitpid(tty_pid,NULL,0)<0&&errno==EINTR){}
    tty_pid=-1;
}
static void tty_start(int id){
    if(tty||worker>0||worker_output>=0)return;
    const char *shells[]={"/bin/bash","/usr/bin/bash","/bin/sh","/usr/bin/sh"};
    tty_shell=NULL;
    for(size_t i=0;i<sizeof(shells)/sizeof(shells[0]);i++)
        if(!access(shells[i],X_OK)){tty_shell=shells[i];break;}
    if(!tty_shell){strcpy(message,"No shell installed. Type help for native commands.");return;}
    int w,h;
    if(!window_content_px(id,NULL,NULL,&w,&h))return;
    tty=calloc(1,sizeof(*tty));
    if(!tty){error("Allocate terminal");return;}
    int slave=-1;
    tty_master=posix_openpt(O_RDWR|O_NOCTTY|O_CLOEXEC|O_NONBLOCK);
    if(tty_master<0||grantpt(tty_master)||unlockpt(tty_master))goto failed;
    char *name=ptsname(tty_master);
    if(!name||(slave=open(name,O_RDWR|O_NOCTTY|O_CLOEXEC))<0)goto failed;
    tty->pen=(struct vt_cell){' ',7,0,0};tty_full=false;
    tty_size(w,h);
    fflush(NULL);
    tty_pid=fork();
    if(tty_pid<0)goto failed;
    if(!tty_pid){
        aurora_child_disconnect();close(tty_master);
        sigset_t none;sigemptyset(&none);sigprocmask(SIG_SETMASK,&none,NULL);
        signal(SIGPIPE,SIG_DFL);signal(SIGCHLD,SIG_DFL);signal(SIGHUP,SIG_DFL);signal(SIGINT,SIG_DFL);
        if(setsid()<0||ioctl(slave,TIOCSCTTY,0)<0)_exit(125);
        for(int i=0;i<=2;i++){
            if(slave==i){if(fcntl(i,F_SETFD,0)<0)_exit(125);}
            else if(dup2(slave,i)!=i)_exit(125);
        }
        if(slave>2)close(slave);
        setenv("TERM","xterm-256color",1);
        setenv("SHELL",tty_shell,1);
        const char *base=strrchr(tty_shell,'/')+1;
        if(!strcmp(base,"bash"))setenv("PS1","\\[\\e[1;32m\\]\\u\\[\\e[0m\\] \\w \\$ ",0);
        char *args[]={(char *)base,"-i",NULL};
        execv(tty_shell,args);
        perror("Start shell");_exit(127);
    }
    close(slave);
    printf("[64] AURORA PTY OPEN shell=%s pid=%ld cols=%d rows=%d\n",tty_shell,(long)tty_pid,tty->cols,tty->rows);
    fflush(stdout);return;
failed:{
        int e=errno;
        if(slave>=0)close(slave);
        tty_release();errno=e;error("Interactive shell unavailable");
    }
}
static void tty_click(int id,int x,int y){
    int w,h;
    if(!tty&&worker<0&&worker_output<0&&window_content_px(id,NULL,NULL,&w,&h)&&
        x>=w-136&&x<w-12&&y>=h-37&&y<h-7)tty_start(id);
}
static void tty_flush(void){
    if(!tty->pending||tty_master<0)return;
    ssize_t sent=write(tty_master,tty->input,tty->pending);
    if(sent>0){
        tty->pending-=(size_t)sent;
        memmove(tty->input,tty->input+sent,tty->pending);
        tty_full=false;
    }
}
static void tty_key(unsigned char key){
    if(!vt_key(tty,key))tty_full=true;
    tty_flush();
}
static bool tty_tick(void){
    /* Test for exit before draining. A last write racing this tick's read
     * is then picked up on the next tick, before the master is released. */
    int status=0;
    pid_t pid=waitpid(tty_pid,&status,WNOHANG);
    bool exited=pid==tty_pid||(pid<0&&errno==ECHILD);
    bool changed=false;
    if(!exited)tty_flush();
    /* Bounded work per frame keeps input and the close button responsive. */
    for(int i=0;i<16&&tty_master>=0;i++){
        unsigned char data[4096];
        ssize_t n=read(tty_master,data,sizeof(data));
        if(n>0){for(ssize_t j=0;j<n;j++)vt_feed(tty,data[j]);changed=true;continue;}
        if(n<0&&errno==EINTR)continue;
        if(n<0&&(errno==EAGAIN||errno==EWOULDBLOCK))break;
        close(tty_master);tty_master=-1;break;
    }
    if(!exited)return changed;
    tty_pid=-1;
    int code=WIFEXITED(status)?WEXITSTATUS(status):128+WTERMSIG(status);
    /* Keep the final screen visible when returning to the native runner. */
    for(int y=0;y<tty->rows;y++){
        struct vt_cell *row=vt_row(tty,y);
        char line[VT_COLS+1];int n=tty->cols;
        while(n&&row[n-1].ch<=' ')n--;
        if(!n&&y>=tty->pos.y)continue;
        for(int x=0;x<n;x++)line[x]=row[x].ch?row[x].ch:' ';
        line[n++]='\n';append_output(line,(size_t)n);
    }
    tty_release();
    snprintf(message,sizeof(message),"Shell exited with status %d. Back in the command runner.",code);
    printf("[64] AURORA PTY CLOSED status=%d\n",code);fflush(stdout);
    return true;
}
static uint32_t tty_color(int n){
    static const uint32_t palette[]={
        0x17191f,0xe16b77,0x76ce99,0xe4ba71,0x7ca9fa,0xc597eb,0x6acbcb,0xdce3ee,
        0x687386,0xff8491,0x8de8ae,0xffd38a,0x96beff,0xd9aeff,0x83eeee,0xffffff
    };
    if(n<16)return palette[n];
    if(n>=232)return (8+10*(n-232))*0x010101u;
    static const unsigned levels[]={0,95,135,175,215,255};
    n-=16;return levels[n/36]<<16|levels[n/6%6]<<8|levels[n%6];
}
static void tty_draw(int x,int y,int w,int h){
    tty_size(w,h);
    for(int r=0;r<tty->rows;r++){
        struct vt_cell *row=vt_row(tty,r-tty->offset);
        for(int c=0;c<tty->cols;c++){
            struct vt_cell cell=row[c];
            int px=x+12+8*c,py=y+9+16*r;
            if((cell.style&VT_BOLD)&&cell.fg<8)cell.fg+=8;
            uint32_t fg=tty_color(cell.fg),bg=tty_color(cell.bg);
            if(cell.style&VT_INVERSE){uint32_t tmp=bg;bg=fg;fg=tmp;}
            if(cell.ch>' '||bg!=tty_color(0))ui_cell_glyph(px,py,cell.ch?cell.ch:' ',fg,bg);
            if(cell.style&VT_UNDER)appui_px_fill(px,py+15,8,1,fg);
        }
    }
    if(!tty->offset&&!tty->hidden)appui_px_fill(x+12+tty->pos.x*8,y+9+tty->pos.y*16,2,16,0x8de8ae);
    appui_px_sep(x,y+h-32,w);
    char label[128];
    snprintf(label,sizeof(label),"%s    %d x %d",tty_shell,tty->cols,tty->rows);
    appui_px_text(x+12,y+h-24,label,APPUI_F_SMALL,0x8de8ae);
    if(tty->offset)snprintf(label,sizeof(label),"Scrollback    %d lines above live output",tty->offset);
    else strcpy(label,tty_full?"Input queue full":tty->alternate?"Alternate screen":"Page Up / Down  Scroll    Ctrl+C  Interrupt    exit  Return to runner");
    appui_px_text_r(x+w-12,y+h-24,label,APPUI_F_SMALL,0xb4becc);
}
#endif
