/* Notes editor. History stores the replaced and inserted bytes, not files.
 * A new edit is committed only after both allocations have succeeded. */
#ifndef NEXUS_AURORA_NOTES_H
#define NEXUS_AURORA_NOTES_H
enum { NOTE_EDITS=256, NOTE_HISTORY_BYTES=8*1024*1024, NOTE_LEFT=57, NOTE_TOP=70, NOTE_STEP=19 };
struct note_change {
    size_t at,removed,added,before,after;
    char *bytes;
};
static struct {
    struct note_change edits[NOTE_EDITS];
    size_t count,position,saved,memory,anchor,goal,offset;
    char *clip;
    bool engaged,selecting,vertical,joining,search,replace_query,matched,manual_scroll,confirm;
    char query[96];
    size_t origin,match;
} note;
static void note_free_edit(size_t i){
    note.memory-=note.edits[i].removed+note.edits[i].added;
    free(note.edits[i].bytes);
}
static void notes_cleanup(void){
    for(size_t i=0;i<note.count;i++)note_free_edit(i);
    free(note.clip);memset(&note,0,sizeof(note));
}
static void notes_saved(void){
    note.saved=note.position;note.joining=false;note.confirm=false;
}
static size_t note_next(size_t at){
    if(at>=length)return length;
    if(text[at]=='\r'&&at+1<length&&text[at+1]=='\n')return at+2;
    at++;
    while(at<length&&((unsigned char)text[at]&0xc0)==0x80)at++;
    return at;
}
static size_t note_prev(size_t at){
    if(!at)return 0;
    if(at>1&&text[at-1]=='\n'&&text[at-2]=='\r')return at-2;
    at--;
    while(at&&((unsigned char)text[at]&0xc0)==0x80)at--;
    return at;
}
static size_t note_end(size_t at){
    size_t i=line_end(at);
    return i>at&&i<length&&text[i-1]=='\r'?i-1:i;
}
static size_t note_column(size_t start,size_t end){
    size_t col=0;
    for(size_t i=start;i<end;i=note_next(i))col+=text[i]=='\t'?4-col%4:1;
    return col;
}
static size_t note_at_column(size_t start,size_t target){
    size_t i=start,col=0,limit=note_end(start);
    while(i<limit&&col<target){
        col+=text[i]=='\t'?4-col%4:1;
        i=note_next(i);
    }
    return i;
}
static size_t note_lo(void){return note.selecting&&note.anchor<cursor?note.anchor:cursor;}
static size_t note_hi(void){return note.selecting&&note.anchor>cursor?note.anchor:cursor;}
static void note_apply(const struct note_change *e,bool undo){
    size_t drop=undo?e->added:e->removed,take=undo?e->removed:e->added;
    memmove(text+e->at+take,text+e->at+drop,length-e->at-drop+1);
    if(take)memcpy(text+e->at,e->bytes+(undo?0:e->removed),take);
    length=length-drop+take;cursor=undo?e->before:e->after;
    dirty=note.position!=note.saved;
    note.selecting=note.vertical=note.manual_scroll=note.confirm=false;
    strcpy(message,dirty?"Unsaved changes. Ctrl+S to save.":"No unsaved changes.");
}
static void note_edit(size_t lo,size_t hi,const char *replacement,size_t n,bool typing){
    size_t removed=hi-lo;
    if(!removed&&!n)return;
    if(removed>NOTE_HISTORY_BYTES||n>NOTE_HISTORY_BYTES-removed){
        strcpy(message,"Edit exceeds the 8 MiB undo limit. Change a smaller section.");return;
    }
    size_t size=length-removed;
    if(size>SIZE_MAX-n-1||!reserve(size+n+1)){strcpy(message,"Insufficient memory. Text unchanged.");return;}
    /* Merge a run of typed characters. Saving or moving the caret ends it. */
    if(typing&&!removed&&note.joining&&note.position==note.count&&note.count){
        struct note_change *last=&note.edits[note.count-1];
        if(!last->removed&&last->added<128&&last->after==lo&&note.memory+n<=NOTE_HISTORY_BYTES){
            char *more=realloc(last->bytes,last->added+n);
            if(more){
                memcpy(more+last->added,replacement,n);
                last->bytes=more;last->added+=n;last->after+=n;note.memory+=n;
                struct note_change part={lo,0,n,lo,lo+n,more+last->added-n};
                note_apply(&part,false);return;
            }
        }
    }
    char *data=malloc(removed+n);
    if(!data){strcpy(message,"Cannot record undo. Text unchanged.");return;}
    if(removed)memcpy(data,text+lo,removed);
    if(n)memcpy(data+removed,replacement,n);
    if(note.saved>note.position)note.saved=SIZE_MAX;
    while(note.count>note.position)note_free_edit(--note.count);
    while(note.count==NOTE_EDITS||note.memory+removed+n>NOTE_HISTORY_BYTES){
        note_free_edit(0);
        note.position--;note.count--;
        memmove(note.edits,note.edits+1,note.count*sizeof(*note.edits));
        if(note.saved!=SIZE_MAX)note.saved=note.saved?note.saved-1:SIZE_MAX;
    }
    note.edits[note.count++]=(struct note_change){lo,removed,n,cursor,lo+n,data};
    note.memory+=removed+n;note.joining=typing&&!removed;
    note_apply(&note.edits[note.position++],false);
}
static void note_history(bool redo){
    note.joining=false;
    if(redo?note.position>=note.count:!note.position){
        strcpy(message,redo?"Nothing to redo.":"Nothing to undo.");return;
    }
    /* Capacity never shrinks, so undo and redo cannot fail partway. */
    size_t index=redo?note.position++:--note.position;
    note_apply(&note.edits[index],!redo);
}
static bool note_space(size_t i){
    return text[i]==' '||text[i]=='\t'||text[i]=='\r'||text[i]=='\n';
}
static void note_move(unsigned char k){
    bool extend=k&0x10,ctrl=k&0x20;
    k&=0xcf;
    size_t next=cursor;
    if(extend&&!note.selecting){note.anchor=cursor;note.selecting=true;}
    if(k!=0x80&&k!=0x81)note.vertical=false;
    if(k==0x82||k==0x83){
        if(!extend&&note_lo()!=note_hi())next=k==0x82?note_lo():note_hi();
        else if(!ctrl)next=k==0x82?note_prev(next):note_next(next);
        else if(k==0x82){
            while(next&&note_space(note_prev(next)))next=note_prev(next);
            while(next&&!note_space(note_prev(next)))next=note_prev(next);
        }else{
            while(next<length&&!note_space(next))next=note_next(next);
            while(next<length&&note_space(next))next=note_next(next);
        }
    }else if(k==0x84)next=ctrl?0:line_start(cursor);
    else if(k==0x85)next=ctrl?length:note_end(cursor);
    else{
        size_t start=line_start(cursor),end=line_end(cursor);
        if(!note.vertical)note.goal=note_column(start,cursor);
        note.vertical=true;
        if(k==0x80&&start)next=note_at_column(line_start(start-1),note.goal);
        if(k==0x81&&end<length)next=note_at_column(end+1,note.goal);
    }
    cursor=next;if(!extend)note.selecting=false;
}
static unsigned char note_fold(unsigned char c){return c>='A'&&c<='Z'?c+32:c;}
static bool note_matches(size_t at,size_t n){
    for(size_t i=0;i<n;i++)if(note_fold(text[at+i])!=note_fold(note.query[i]))return false;
    return true;
}
static void note_find(int direction){
    size_t n=strlen(note.query);
    size_t start=direction&&note.matched?note.match:note.origin;
    note.matched=false;note.manual_scroll=false;
    if(!n){cursor=note.origin;strcpy(message,"Type to find. Enter for next, Up for previous, Esc to close.");return;}
    if(n<=length){
        size_t slots=length-n+1;
        size_t pos=start>=slots?(direction<0?slots-1:0):start;
        if(direction>0&&start<slots)pos=pos+1==slots?0:pos+1;
        if(direction<0&&start<slots)pos=pos?pos-1:slots-1;
        for(size_t i=0;i<slots;i++){
            if(note_matches(pos,n)){
                note.matched=true;note.match=cursor=pos;
                strcpy(message,"Enter for next, Up for previous, Esc to close.");return;
            }
            if(direction<0)pos=pos?pos-1:slots-1;
            else pos=pos+1==slots?0:pos+1;
        }
    }
    strcpy(message,"No matches. Esc closes Find.");
}
static void note_find_key(unsigned char k){
    if(k==27){note.search=note.matched=false;strcpy(message,"Find closed.");return;}
    if(k=='\n'||k==0x81||k==7||k==0x80){note_find(k==0x80?-1:1);return;}
    if(k!='\b'&&!(k>=32&&k<127))return;
    if(note.replace_query){*note.query=0;note.replace_query=false;}
    size_t n=strlen(note.query);
    if(k=='\b'){
        if(n){
            do {n--;} while(n&&((unsigned char)note.query[n]&0xc0)==0x80);
            note.query[n]=0;
        }
    }
    else if(n+1<sizeof(note.query)){note.query[n]=(char)k;note.query[n+1]=0;}
    else{strcpy(message,"Find text is full.");return;}
    note_find(0);
}
/* XKB supplies a complete UTF-8 character. Reserve the high key bytes for navigation. */
void aurora_notes_input(const char *utf8){
    if(load_failed||!*utf8)return;
    note.engaged=true;note.confirm=note.manual_scroll=false;
    size_t n=strlen(utf8);
    if(note.search){
        if(note.replace_query){*note.query=0;note.replace_query=false;}
        size_t used=strlen(note.query);
        if(n>=sizeof(note.query)-used){strcpy(message,"Find text is full.");return;}
        memcpy(note.query+used,utf8,n+1);
        note_find(0);
    }else note_edit(note_lo(),note_hi(),utf8,n,true);
}
static void notes_key(int id,char key){
    unsigned char k=(unsigned char)key;
    note.engaged=true;
    note.manual_scroll=false;
    if(k==4){
        if(dirty&&!note.confirm){
            note.confirm=true;
            strcpy(message,"Unsaved edits. Enter discards and closes. Esc cancels.");return;
        }
        if(dirty)return;
        discard=true;window_destroy(id);return;
    }
    if(note.confirm){
        note.confirm=false;
        if(k=='\n'){discard=true;window_destroy(id);return;}
        if(k==27){strcpy(message,"Discard cancelled. Ctrl+S to save.");return;}
    }
    if(load_failed)return;
    if(k==19){
        note.joining=false;
        if(notes_save())notes_saved();
        else if(dirty)note.saved=SIZE_MAX; /* rename may have succeeded before a directory sync error */
        return;
    }
    if(k==6){
        note.search=true;note.selecting=note.joining=note.vertical=false;
        note.replace_query=true;note.origin=cursor;note_find(0);return;
    }
    if(note.search){note_find_key(k);return;}
    if(k<32||k>=127)note.joining=false;
    if((k&0xcf)>=0x80&&(k&0xcf)<=0x85){note_move(k);return;}
    if(k==1){note.anchor=0;note.selecting=true;cursor=length;note.vertical=false;return;}
    if(k==27){note.selecting=false;return;}
    if(k==26||k==25){note_history(k==25);return;}
    size_t lo=note_lo(),hi=note_hi();
    if(k==3||k==24){
        if(lo==hi){strcpy(message,"Select text with Shift and the arrow keys.");return;}
        char *copy=malloc(hi-lo+1);
        if(!copy){strcpy(message,"Could not copy selection.");return;}
        memcpy(copy,text+lo,hi-lo);copy[hi-lo]=0;
        free(note.clip);note.clip=copy;
        if(k==24)note_edit(lo,hi,NULL,0,false);
        else strcpy(message,"Copied in this note. Ctrl+V to paste.");
        return;
    }
    if(k==22){
        if(note.clip)note_edit(lo,hi,note.clip,strlen(note.clip),false);
        else strcpy(message,"Nothing copied in this note.");
        return;
    }
    if(k=='\b'||k==127){
        if(lo==hi){if(k=='\b')lo=note_prev(lo);else hi=note_next(hi);}
        note_edit(lo,hi,NULL,0,false);return;
    }
    if(k=='\n'||k=='\t'||(k>=32&&k<127))note_edit(lo,hi,&key,1,k>32);
}
static size_t note_line_number(size_t at){
    size_t row=0;
    for(size_t i=0;i<at;i++)if(text[i]=='\n')row++;
    return row;
}
static size_t note_start_at(size_t row){
    size_t i=0;
    while(row&&i<length)if(text[i++]=='\n')row--;
    return i;
}
static void notes_scroll(int direction){
    if(load_failed)return;
    size_t rows=note_line_number(length)+1;
    size_t last=rows>(size_t)view_rows?rows-view_rows:0;
    if(last>INT_MAX)last=INT_MAX;
    long next=(long)scroll+direction;
    scroll=next<0?0:(size_t)next>last?(int)last:(int)next;
    note.manual_scroll=true;
}
static bool note_wide(size_t start,size_t end){
    for(size_t i=start;i<end;i++)if((unsigned char)text[i]>=128)return true;
    return false;
}
static int note_width(size_t start,size_t end){
    char keep=text[end];text[end]=0;
    int width=ui_text_width(text+start,UF_UI);
    text[end]=keep;return width;
}
static size_t note_visible_start(size_t start,size_t end,int width,bool wide){
    size_t first=note_at_column(start,note.offset);
    /* Shaped UTF-8 runs use proportional fonts. Keep the caret inside the
     * window even when the font's advance is wider than a Latin cell. */
    if(wide&&cursor>=first&&cursor<=end){
        while(first<cursor&&note_width(first,cursor)>=width)first=note_next(first);
    }
    return first;
}
static void notes_click(int id,int x,int y){
    int w,h;
    if(load_failed||!window_content_px(id,NULL,NULL,&w,&h))return;
    if(note.confirm)strcpy(message,"Discard cancelled. Ctrl+S to save.");
    note.confirm=note.joining=note.vertical=false;
    if(y>=8&&y<40){
        if(note.search){
            if(x>=w-88&&x<w-12)notes_key(id,27);
            else if(x>=w-172&&x<w-96)notes_key(id,'\n');
            else if(x>=w-256&&x<w-180)notes_key(id,(char)0x80);
        }else{
            if(x>=w-88&&x<w-12)notes_key(id,19);
            else if(x>=w-172&&x<w-96)notes_key(id,6);
            else if(x>=w-256&&x<w-180)notes_key(id,25);
            else if(x>=w-340&&x<w-264)notes_key(id,26);
        }
        return;
    }
    if(y<NOTE_TOP||y>=NOTE_TOP+view_rows*NOTE_STEP)return;
    note.engaged=true;
    size_t start=note_start_at((size_t)scroll+(y-NOTE_TOP)/NOTE_STEP);
    size_t end=note_end(start);
    int dx=x-NOTE_LEFT;
    if(dx<0){
        note.anchor=start;note.selecting=true;
        cursor=end<length?note_next(end):end;
    }else{
        if(note_wide(start,end)){
            size_t first=note_visible_start(start,end,w-NOTE_LEFT-12,true);
            size_t pos=first;
            while(pos<end){
                size_t next=note_next(pos);
                if(note_width(first,pos)+note_width(first,next)>2*dx)break;
                pos=next;
            }
            cursor=pos;
        }else cursor=note_at_column(start,note.offset+(dx+4)/8);
        note.selecting=false;
    }
    note.search=note.matched=note.manual_scroll=false;
}
static void note_toolbar(int x,int y,int w){
    if(note.search){
        int field=w-340;
        appui_px_text(x+14,y+15,"Find",APPUI_F_BOLD,APPUI_TEXT);
        const char *visible=note.query;
        while(*visible&&appui_px_text_w(visible,APPUI_F_BODY)>field-26)visible++;
        appui_px_field(x+66,y+8,field,32,visible,(int)strlen(visible));
        appui_px_button(x+w-256,y+8,76,32,"Prev",false);
        appui_px_button(x+w-172,y+8,76,32,"Next",false);
        appui_px_button(x+w-88,y+8,76,32,"Done",true);
    }else{
        appui_px_text(x+16,y+14,"Notes",APPUI_F_BOLD,APPUI_TEXT);
        appui_px_text(x+85,y+16,load_failed?"Read only":dirty?"Unsaved changes":"",APPUI_F_SMALL,APPUI_ORANGE);
        if(!load_failed){
            appui_px_button(x+w-340,y+8,76,32,"Undo",false);
            appui_px_button(x+w-256,y+8,76,32,"Redo",false);
            appui_px_button(x+w-172,y+8,76,32,"Find",false);
            appui_px_button(x+w-88,y+8,76,32,"Save",true);
        }
    }
    const char *label=path;
    if(strlen(label)>100)label+=strlen(label)-100;
    while(*label&&appui_px_text_w(label,APPUI_F_SMALL)>w-36)label++;
    while(((unsigned char)*label&0xc0)==0x80)label++;
    appui_px_text(x+16,y+44,label,APPUI_F_SMALL,APPUI_SUBTLE);
    appui_px_sep(x,y+64,w);
}
static void note_row(int x,int y,int width,size_t row,size_t start,size_t end){
    char number[24];snprintf(number,sizeof(number),"%zu",row+1);
    if(row<999999)appui_px_text_r(x+44,y+1,number,APPUI_F_SMALL,APPUI_SUBTLE);
    x+=NOTE_LEFT;
    bool wide=note_wide(start,end);
    size_t first=note_visible_start(start,end,width,wide);
    size_t low=note_lo(),high=note_hi();
    if(note.search&&note.matched){low=note.match;high=low+strlen(note.query);}
    uint32_t color=note.search?0x835b20:0x214f83;
    int caret=-1;
    if(wide){
        /* Keep shaping intact for complex scripts and bidirectional text. */
        size_t last=first;
        while(last<end&&last-first<(size_t)width)last=note_next(last);
        while(last>first&&note_width(first,last)>width)last=note_prev(last);
        if(low<high&&low<last&&high>first){
            int a=note_width(first,low<first?first:low);
            int b=note_width(first,high>last?last:high);
            if(b>a)appui_px_fill(x+a,y,b-a,17,color);
        }
        ui_text_n(x,y,text+first,(int)(last-first),UF_UI,APPUI_TEXT);
        if(cursor>=first&&cursor<=last)caret=note_width(first,cursor);
    }else{
        size_t col=note_column(start,first);
        for(size_t i=first;i<=end&&col<note.offset+(size_t)view_cols;i++){
            int px=(int)(col-note.offset)*8;
            if(i==cursor)caret=px;
            if(i==end)break;
            int cells=text[i]=='\t'?4-(int)(col%4):1;
            uint32_t bg=i>=low&&i<high?color:APPUI_BG;
            if(text[i]=='\t'){
                if(bg!=APPUI_BG)appui_px_fill(x+px,y,cells*8,16,bg);
            }else ui_cell_glyph(x+px,y,(unsigned char)text[i],APPUI_TEXT,bg);
            col+=cells;
        }
    }
    /* Opening a saved file shows the document unobscured until the first edit or navigation. */
    if(caret>=0&&!load_failed&&!note.search&&(note.engaged||!length))appui_px_fill(x+caret,y,2,16,0x72b7ff);
}
static void notes_draw(int id,int a,int b,int c,int d){
    (void)a;(void)b;(void)c;(void)d;
    int x,y,w,h;
    if(!window_content_px(id,&x,&y,&w,&h))return;
    appui_px_fill(x,y,w,h,APPUI_BG);note_toolbar(x,y,w);
    view_rows=(h-NOTE_TOP-50)/NOTE_STEP;if(view_rows<1)view_rows=1;
    int width=w-NOTE_LEFT-12;
    view_cols=width/8;if(view_cols<1)view_cols=1;
    size_t row=note_line_number(cursor),col=note_column(line_start(cursor),cursor);
    if(!note.manual_scroll){
        if(row<(size_t)scroll)scroll=(int)row;
        if(row>=(size_t)scroll+view_rows)scroll=(int)(row-view_rows+1);
    }
    note.offset=col>=(size_t)view_cols?col-view_cols+1:0;
    appui_px_vsep(x+50,y+65,h-112);
    size_t start=note_start_at((size_t)scroll);
    for(int r=0;r<view_rows;r++){
        size_t end=note_end(start);
        note_row(x,y+NOTE_TOP+r*NOTE_STEP,width,(size_t)scroll+r,start,end);
        if(end==length)break;
        start=note_next(end);
    }
    appui_px_sep(x,y+h-46,w);
    char status[112];
    if(note_hi()!=note_lo())snprintf(status,sizeof(status),"%zu bytes selected",note_hi()-note_lo());
    else snprintf(status,sizeof(status),"Ln %zu   Col %zu   %zu bytes",row+1,col+1,length);
    appui_px_text(x+14,y+h-41,message,APPUI_F_SMALL,load_failed||note.confirm?APPUI_ORANGE:APPUI_TEXT);
    const char *hint="Ctrl+S Save    Ctrl+F Find    Ctrl+Z Undo    Ctrl+Y Redo";
    if(appui_px_text_w(hint,APPUI_F_SMALL)+appui_px_text_w(status,APPUI_F_SMALL)>w-54)hint="Ctrl+S Save    Ctrl+F Find";
    appui_px_text(x+14,y+h-22,hint,APPUI_F_SMALL,APPUI_SUBTLE);
    appui_px_text_r(x+w-14,y+h-22,status,APPUI_F_SMALL,APPUI_SUBTLE);
}
#endif
