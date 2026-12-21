/* Fixed 8x16 terminal cells, independent of Wayland and the PTY transport.
 * A complete primary screen scroll advances the ring by one row. Alternate
 * screens and application scroll regions never enter the user's scrollback. */
#ifndef NEXUS_AURORA_TTY_SCREEN_H
#define NEXUS_AURORA_TTY_SCREEN_H
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

enum { VT_COLS=320, VT_ROWS=135, VT_HISTORY=512, VT_RING=VT_HISTORY+VT_ROWS };
enum { VT_BOLD=1, VT_UNDER=2, VT_INVERSE=4 };
enum { VT_TEXT, VT_ESC, VT_CSI, VT_STRING, VT_STRING_ESC, VT_CHARSET, VT_IGNORE };
struct vt_cell { uint8_t ch,fg,bg,style; };
struct vt_pos { int x,y; };
struct vt_screen {
    struct vt_cell pen;
    struct vt_pos pos,saved,primary;
    int cols,rows,top,bottom,head,history,offset;
    bool alternate,hidden,application,nowrap,wrap,insert;
    int state,args[16],last;
    bool dec;
    char input[4096];
    size_t pending;
    struct vt_cell line[VT_RING+VT_ROWS][VT_COLS];
};
static int vt_limit(int value,int high){return value<0?0:value>high?high:value;}
static struct vt_cell *vt_row(struct vt_screen *v,int y){
    return v->line[v->alternate?VT_RING+y:(v->head+VT_RING+y)%VT_RING];
}
static void vt_erase(struct vt_screen *v,int y,int begin,int end){
    struct vt_cell *line=vt_row(v,y),blank={' ',v->pen.fg,v->pen.bg,0};
    for(int i=begin;i<end;i++)line[i]=blank;
}
static void vt_move(struct vt_screen *v,int x,int y){
    v->pos=(struct vt_pos){vt_limit(x,v->cols-1),vt_limit(y,v->rows-1)};
    v->wrap=false;
}
static void vt_scroll(struct vt_screen *v,int top,int bottom,int delta){
    int n=vt_limit(delta>0?delta:-delta,bottom-top+1);
    if(delta>0){
        if(!v->alternate&&!top&&bottom==v->rows-1){
            v->head=(v->head+n)%VT_RING;
            v->history=vt_limit(v->history+n,VT_HISTORY);
            if(v->offset)v->offset=vt_limit(v->offset+n,v->history);
        }else for(int y=top;y<=bottom-n;y++)memcpy(vt_row(v,y),vt_row(v,y+n),sizeof(v->line[0]));
        for(int y=bottom-n+1;y<=bottom;y++)vt_erase(v,y,0,VT_COLS);
    }else{
        for(int y=bottom;y>=top+n;y--)memcpy(vt_row(v,y),vt_row(v,y-n),sizeof(v->line[0]));
        for(int y=top;y<top+n;y++)vt_erase(v,y,0,VT_COLS);
    }
}
static void vt_resize(struct vt_screen *v,int cols,int rows){
    cols=cols<1?1:vt_limit(cols,VT_COLS);
    rows=rows<1?1:vt_limit(rows,VT_ROWS);
    if(v->cols==cols&&v->rows==rows)return;
    if(v->pos.y>=rows){
        vt_scroll(v,0,v->rows-1,v->pos.y-rows+1);
        v->pos.y=rows-1;
    }
    for(int y=v->rows;y<rows;y++)vt_erase(v,y,0,VT_COLS);
    v->cols=cols;v->rows=rows;v->top=0;v->bottom=rows-1;
    vt_move(v,v->pos.x,v->pos.y);
}
static void vt_reset(struct vt_screen *v,int cols,int rows){
    /* Only the visible rows need clearing. The ring starts empty. */
    memset(v,0,offsetof(struct vt_screen,line));
    v->pen=(struct vt_cell){' ',7,0,0};
    vt_resize(v,cols,rows);
}
static void vt_index(struct vt_screen *v,int direction){
    if(v->pos.y==(direction>0?v->bottom:v->top))vt_scroll(v,v->top,v->bottom,direction);
    else vt_move(v,v->pos.x,v->pos.y+direction);
    v->wrap=false;
}
static bool vt_send(struct vt_screen *v,const char *data){
    size_t n=strlen(data);
    if(n>sizeof(v->input)-v->pending)return false;
    memcpy(v->input+v->pending,data,n);v->pending+=n;return true;
}
static bool vt_key(struct vt_screen *v,unsigned char key){
    v->offset=0;
    if(key>=0x80&&key<=0x85){
        char sequence[]={27,v->application?'O':'[',"ABDCHF"[key-0x80],0};
        return vt_send(v,sequence);
    }
    if(key==127)return vt_send(v,"\033[3~");
    char bytes[]={(char)(key=='\b'?127:key=='\n'?'\r':key),0};
    return vt_send(v,bytes);
}
static void vt_sgr(struct vt_screen *v){
    for(int i=0;i<=v->last;i++){
        int p=v->args[i];
        if(!p)v->pen=(struct vt_cell){' ',7,0,0};
        else if(p==1)v->pen.style|=VT_BOLD;
        else if(p==4)v->pen.style|=VT_UNDER;
        else if(p==7)v->pen.style|=VT_INVERSE;
        else if(p==22)v->pen.style&=~VT_BOLD;
        else if(p==24)v->pen.style&=~VT_UNDER;
        else if(p==27)v->pen.style&=~VT_INVERSE;
        else if(p>=30&&p<=37)v->pen.fg=p-30;
        else if(p>=40&&p<=47)v->pen.bg=p-40;
        else if(p>=90&&p<=97)v->pen.fg=p-90+8;
        else if(p>=100&&p<=107)v->pen.bg=p-100+8;
        else if(p==39)v->pen.fg=7;
        else if(p==49)v->pen.bg=0;
        else if((p==38||p==48)&&i+2<=v->last){
            int color;
            if(v->args[i+1]==5){color=vt_limit(v->args[i+2],255);i+=2;}
            else if(v->args[i+1]==2&&i+4<=v->last){
                color=0;
                for(int j=2;j<=4;j++)color=6*color+(vt_limit(v->args[i+j],255)+25)/51;
                color+=16;i+=4;
            }else break;
            if(p==38)v->pen.fg=color;else v->pen.bg=color;
        }
    }
}
static void vt_mode(struct vt_screen *v,bool on){
    for(int i=0;i<=v->last;i++){
        int p=v->args[i];
        if(!v->dec){if(p==4)v->insert=on;continue;}
        if(p==1)v->application=on;
        if(p==7){v->nowrap=!on;v->wrap=false;}
        if(p==25)v->hidden=!on;
        if((p==47||p==1047||p==1049)&&v->alternate!=on){
            v->top=0;v->bottom=v->rows-1;v->offset=0;v->alternate=on;
            if(on){
                v->primary=v->pos;vt_move(v,0,0);
                for(int y=0;y<v->rows;y++)vt_erase(v,y,0,VT_COLS);
            }else vt_move(v,v->primary.x,v->primary.y);
        }
    }
}
static void vt_shift(struct vt_screen *v,int count,bool insert){
    int y=v->pos.y,x=v->pos.x,n=vt_limit(count,v->cols-x);
    struct vt_cell *at=vt_row(v,y)+x;
    memmove(at+(insert?n:0),at+(insert?0:n),(v->cols-x-n)*sizeof(*at));
    if(insert)vt_erase(v,y,x,x+n);else vt_erase(v,y,v->cols-n,v->cols);
}
static void vt_csi(struct vt_screen *v,unsigned char op){
    int x=v->pos.x,y=v->pos.y,p=v->args[0],q=v->args[1],n=p?p:1;
    if(op=='h'||op=='l'){vt_mode(v,op=='h');return;}
    if(v->dec)return;
    switch(op){
    case 'm':vt_sgr(v);return;
    case 'A':vt_move(v,x,y-n);break;
    case 'B':case 'e':vt_move(v,x,y+n);break;
    case 'C':case 'a':vt_move(v,x+n,y);break;
    case 'D':vt_move(v,x-n,y);break;
    case 'E':vt_move(v,0,y+n);break;
    case 'F':vt_move(v,0,y-n);break;
    case 'H':case 'f':vt_move(v,q-1,p-1);break;
    case 'G':vt_move(v,p-1,y);break;
    case 'd':vt_move(v,x,p-1);break;
    case 'K':
        if(p<=2)vt_erase(v,y,p?0:x,p==1?x+1:v->cols);
        break;
    case 'J':
        if(p==3){v->history=v->offset=0;break;}
        if(p<=2)for(int i=p?0:y;i<=(p==1?y:v->rows-1);i++)
            vt_erase(v,i,i==y&&!p?x:0,i==y&&p==1?x+1:v->cols);
        break;
    case 'X':vt_erase(v,y,x,vt_limit(x+n,v->cols));break;
    case 'P':case '@':vt_shift(v,n,op=='@');break;
    case 'S':case 'T':vt_scroll(v,v->top,v->bottom,op=='S'?n:-n);break;
    case 'M':case 'L':
        if(y>=v->top&&y<=v->bottom)vt_scroll(v,y,v->bottom,op=='M'?n:-n);
        break;
    case 'r':
        if(!q)q=v->rows;
        if(n<q&&q<=v->rows){v->top=n-1;v->bottom=q-1;vt_move(v,0,0);}
        break;
    case 's':v->saved=v->pos;return;
    case 'u':vt_move(v,v->saved.x,v->saved.y);break;
    case 'n':
        if(p==5)vt_send(v,"\033[0n");
        if(p==6){char reply[32];snprintf(reply,sizeof(reply),"\033[%d;%dR",y+1,x+1);vt_send(v,reply);}
        return;
    default:return;
    }
    v->wrap=false;
}
/* Parsing survives short reads. OSC/DCS payloads are discarded, including
 * clipboard and title requests. Numeric fields saturate before arithmetic. */
static void vt_feed(struct vt_screen *v,unsigned char c){
    if(v->state==VT_STRING||v->state==VT_STRING_ESC){
        if(c==7||(v->state==VT_STRING_ESC&&c=='\\'))v->state=VT_TEXT;
        else v->state=c==27?VT_STRING_ESC:VT_STRING;
        return;
    }
    if(c==27){v->state=VT_ESC;return;}
    if(c==24||c==26){v->state=VT_TEXT;return;}
    if(v->state==VT_ESC){
        v->state=VT_TEXT;
        switch(c){
        case '[':v->state=VT_CSI;memset(v->args,0,sizeof(v->args));v->last=0;v->dec=false;break;
        case ']':case 'P':case '_':case '^':v->state=VT_STRING;break;
        case '(':case ')':case '%':v->state=VT_CHARSET;break;
        case '7':v->saved=v->pos;break;
        case '8':vt_move(v,v->saved.x,v->saved.y);break;
        case 'E':v->pos.x=0;vt_index(v,1);break;
        case 'D':vt_index(v,1);break;
        case 'M':vt_index(v,-1);break;
        case 'c':vt_reset(v,v->cols,v->rows);break;
        }
        return;
    }
    if(v->state==VT_CHARSET){v->state=VT_TEXT;return;}
    if(v->state==VT_CSI||v->state==VT_IGNORE){
        if(c>=0x40&&c<0x7f){
            if(v->state==VT_CSI)vt_csi(v,c);
            v->state=VT_TEXT;
        }else if(v->state==VT_CSI){
            int *arg=&v->args[v->last];
            if(c>='0'&&c<='9')*arg=vt_limit(*arg*10+c-'0',9999);
            else if(c==';'&&v->last+1<(int)(sizeof(v->args)/sizeof(v->args[0])))v->last++;
            else if(c=='?')v->dec=true;
            else v->state=VT_IGNORE;
        }
        return;
    }
    switch(c){
    case '\r':vt_move(v,0,v->pos.y);return;
    case '\n':case '\v':case '\f':vt_index(v,1);return;
    case '\b':vt_move(v,v->pos.x-1,v->pos.y);return;
    case '\t':vt_move(v,(v->pos.x/8+1)*8,v->pos.y);return;
    }
    if(c<32||(c>=127&&c<192))return;
    if(v->wrap){v->pos.x=0;vt_index(v,1);}
    if(v->insert)vt_shift(v,1,true);
    v->pen.ch=c<127?c:'?';  /* one replacement per UTF-8 sequence on the ASCII cell font */
    vt_row(v,v->pos.y)[v->pos.x]=v->pen;
    if(v->pos.x==v->cols-1)v->wrap=!v->nowrap;else v->pos.x++;
}
#endif
