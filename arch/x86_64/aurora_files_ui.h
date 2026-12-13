/* Files interaction. Location entry resolves folders only. Mutating actions still require
 * a single validated component. Workers never modify the visible destination in place. */
#include "aurora_file_ops.h"
#include "aurora_archive.h"
#include "aurora_file_types.h"
enum file_action { F_BROWSE, F_NEW, F_RENAME, F_FIND, F_TEXT, F_REMOVE, F_EXTRACT, F_LOCATION };
static enum file_action file_prompt;
static char file_input[PATH_MAX],file_source[PATH_MAX],file_query[NAME_MAX+1];
static char file_previous_message[sizeof(message)];
static bool file_cut,file_content,file_replace_input;
static pid_t file_job=-1;
static void files_open(void);
static void files_refresh(void);
static void files_parent(void);
static const char *home_dir(void);
static bool file_is_trash(void) {
    const char *p=strrchr(path,'/');
    return p && !strcasecmp(p+1,AF_TRASH);
}
static void file_clear_filter(void) { file_query[0]=0; file_content=false; }
static void file_select(const char *name) {
    for (size_t i=0;i<entry_count;i++) if (!strcmp(entries[i],name)) { selected=i; break; }
}
#include "aurora_files_navigation.h"
static void file_changed(const char *leaf,const char *notice) {
    file_clear_filter();
    files_refresh();
    if (leaf) file_select(leaf);
    snprintf(message,sizeof(message),"%s",notice);
    printf("[64] AURORA FILES %s\n",notice);fflush(stdout);
}
static void file_settings(enum file_action action,const char *value) {
    strcpy(file_previous_message,message);
    file_prompt=action;
    snprintf(file_input,sizeof(file_input),"%s",value);
    file_replace_input=true;
}
static void file_background(const char *src,const char *leaf,bool unpack) {
    /* The worker inherits the current directory selection. Keep it fixed
     * until the result is collected so a completion cannot refresh another view. */
    fflush(NULL);
    pid_t pid=fork();
    if (pid<0) { error("Start file operation"); return; }
    if (!pid) {
        aurora_child_disconnect();
        int result=unpack ? af_extract(src,path,leaf) : af_copy(src,path,leaf);
        int code=errno;
        _exit(!result?0:code>0&&code<126?code:EIO);
    }
    file_job=pid;
    strcpy(message,unpack?"Extracting archive...":"Copying...");
}
static bool file_complete(pid_t pid,int status) {
    if (pid!=file_job) return false;
    file_job=-1;
    int code=WIFEXITED(status)?WEXITSTATUS(status):EIO;
    if (!code) file_changed(NULL,"Completed. Existing items were preserved.");
    else if (code==ENOTSUP) strcpy(message,"Unsupported type or missing archive library.");
    else { errno=code; error("File operation"); }
    return true;
}
static void file_accept(void) {
    enum file_action action=file_prompt;
    file_prompt=F_BROWSE;
    if (action==F_LOCATION) {
        if (!files_navigate(file_input,0)) file_prompt=F_LOCATION;
        return;
    }
    if (action==F_FIND || action==F_TEXT) {
        files_list(path,file_input,action==F_TEXT);return;
    }
    if (action==F_REMOVE) {
        if (selected>=entry_count) return;
        if (af_trash(path,entries[selected],false)) error("Trash");
        else file_changed(NULL,"Moved to this folder's Trash. Open Bin to restore.");
        return;
    }
    char dest[PATH_MAX],src[PATH_MAX];
    if (!af_name(file_input) || !strcasecmp(file_input,AF_TRASH)) {
        strcpy(message,"Enter a single file or folder name."); return;
    }
    if (af_join(dest,path,file_input)) { error("Name"); return; }
    if (action==F_NEW) {
        if (mkdir(dest,0755)) error("New folder");
        else file_changed(file_input,"Folder created.");
    } else if (selected<entry_count) {
        if (af_join(src,path,entries[selected])) { error("Selection"); return; }
        if (action==F_EXTRACT) file_background(src,file_input,true);
        else if (action==F_RENAME) {
            if (af_move(src,dest)) error("Rename");
            else file_changed(file_input,"Renamed.");
        }
    }
}
static void files_key(int id,char key) {
    (void)id;
    if (file_job>0) return;
    unsigned char k=(unsigned char)key;
    if (file_prompt) {
        if (k==27) {file_prompt=F_BROWSE;strcpy(message,file_previous_message);return;}
        if (key=='\n') {file_accept(); return;}
        if (file_prompt==F_REMOVE) return;
        size_t n=strlen(file_input);
        if (key=='\b') {
            if (file_replace_input) n=0;
            else if (n) { do { --n; } while (n && ((unsigned char)file_input[n]&0xc0)==0x80); }
            file_input[n]=0; file_replace_input=false;
        } else if (k>=32 && k<127) {
            if (file_replace_input) n=0;
            if (n<(file_prompt==F_LOCATION?sizeof(file_input)-1:NAME_MAX)) {file_input[n]=key; file_input[n+1]=0;}
            else strcpy(message,"Input is too long.");
            file_replace_input=false;
        }
        return;
    }
    if (k==12 || key=='/' || key=='~') {
        file_settings(F_LOCATION,k==12?path:key=='/'?"/":"~");
        file_replace_input=k==12;
        strcpy(message,"Enter a path or use ~ for Home. Esc cancels.");
        return;
    }
    if (k==0x82 || k==0x83) {files_navigate(NULL,k==0x82?-1:1);return;}
    if (k==0x87) {files_navigate(home_dir(),0);return;}
    if (k==0x80) { if(selected) selected--;return; }
    if (k==0x81) { if(selected+1<entry_count) selected++;return; }
    if (k==0x84) {selected=0;return;}
    if (k==0x85) {if(entry_count)selected=entry_count-1;return;}
    if (k==18 || k==27) {files_list(path,"",false);return;}
    if (key=='\b') {files_parent();return;}
    if (k==6 || k==7) {file_settings(k==6?F_FIND:F_TEXT,file_query);return;}
    if (k==2) {
        if (file_is_trash()) {files_parent();return;}
        char bin[PATH_MAX]; struct stat st;
        if (af_join(bin,path,AF_TRASH) || lstat(bin,&st) || !S_ISDIR(st.st_mode)) {
            strcpy(message,"This folder's Trash is empty.");return;
        }
        files_navigate(bin,0);return;
    }
    if (file_is_trash()) {
        if ((key=='\n'||k==26) && selected<entry_count) {
            char parent[PATH_MAX]; strcpy(parent,path); char *slash=strrchr(parent,'/');
            if (!slash) return;
            slash[slash==parent?1:0]=0;
            if (af_trash(parent,entries[selected],true)) error("Restore");
            else file_changed(NULL,"Restored to parent folder.");
        } else strcpy(message,"Enter restores the selected item. Backspace returns.");
        return;
    }
    if (k==14) {file_settings(F_NEW,"New folder");return;}
    if (k==22) {
        if (!*file_source) {strcpy(message,"Select an item and choose Copy or Cut.");return;}
        const char *leaf=strrchr(file_source,'/')+1;
        if (!file_cut) { file_background(file_source,leaf,false);return; }
        char dest[PATH_MAX];
        if (af_join(dest,path,leaf) || af_move(file_source,dest)) {
            if (errno==EXDEV) strcpy(message,"Use Copy between drives. The original is unchanged.");
            else error("Move");
        } else {file_changed(leaf,"Moved.");*file_source=0;}
        return;
    }
    if (selected>=entry_count) return;
    const char *leaf=entries[selected];
    if (k==9) {
        char full[PATH_MAX];
        if (af_join(full,path,leaf)) error("Info");
        else file_details(message,sizeof(message),full);
        return;
    }
    if (key=='\n') {files_open();return;}
    if (k==3 || k==24) {
        char src[PATH_MAX]; if (af_join(src,path,leaf)) {error("Select");return;}
        strcpy(file_source,src);file_cut=k==24;
        snprintf(message,sizeof(message),"%s %.56s. Choose a folder and Paste.",file_cut?"Move":"Copy",leaf);
    } else if (k==0x86) file_settings(F_RENAME,leaf);
    else if (k==127) file_settings(F_REMOVE,leaf);
    else if (k==5) {
        file_settings(F_EXTRACT,leaf);
        char *dot=strrchr(file_input,'.'); if (dot && dot!=file_input) *dot=0;
    }
}
enum { FILE_TOP=116, FILE_ROW=28 };
struct file_button {const char *label; unsigned char key; int width;};
static const struct file_button file_actions[][7]={
    {{"Up",8,46},{"Refresh",18,74},{"Open",10,64},{"New folder",14,94},{"Find",6,52},{"In text",7,70},{"Bin",2,54}},
    {{"Copy",3,60},{"Cut",24,52},{"Paste",22,62},{"Rename",0x86,76},{"Trash",127,64},{"Extract",5,74},{"Info",9,54}}
};
static void files_click(int id,int x,int y) {
    if (file_job>0) return;
    if (file_prompt) {
        int w;window_content_px(id,NULL,NULL,&w,NULL); w-=PLACES_WIDTH;
        int left=x-PLACES_WIDTH;
        if (y>=12 && y<42 && left>=w-88 && left<w-10) files_key(id,'\n');
        else if (y>=12 && y<42 && left>=w-172 && left<w-94) files_key(id,27);
        return;
    }
    if (x<PLACES_WIDTH) {
        char next[PATH_MAX],note[256];strcpy(next,path);
        int hit=places_click(x,y,next,sizeof(next),note,sizeof(note));
        if (hit&1) files_navigate(next,0);
        if (hit&2) snprintf(message,sizeof(message),"%s",note);
        return;
    }
    x-=PLACES_WIDTH;
    for (int row=0;row<2;row++) {
        int left=12,top=8+row*34;
        for (int j=0;j<7 && file_actions[row][j].label;++j) {
            const struct file_button *b=&file_actions[row][j];
            if (y>=top && y<top+28 && x>=left && x<left+b->width) {files_key(id,(char)b->key);return;}
            left+=b->width+6;
        }
    }
    if (y>=76 && y<104) {
        if (x>=12 && x<68) files_key(id,(char)0x82);
        else if (x>=74 && x<146) files_key(id,(char)0x83);
        else if (x>=152 && x<212) files_key(id,(char)0x87);
        else if (x>=218) files_key(id,12);
        return;
    }
    if (y>=FILE_TOP && y<FILE_TOP+view_rows*FILE_ROW) {
        size_t i=(size_t)((y-FILE_TOP)/FILE_ROW+scroll);
        if (i<entry_count) {
            struct timespec now;clock_gettime(CLOCK_MONOTONIC,&now);
            uint64_t ms=(uint64_t)now.tv_sec*1000+now.tv_nsec/1000000;
            selected=i;bool twice=i==last_clicked && ms-last_click_time<400;
            last_clicked=i;last_click_time=ms;
            if (twice) {last_clicked=SIZE_MAX;files_key(id,'\n');}
        }
    }
}
static const char *files_tail(const char *text,int width,int font) {
    size_t len=strlen(text);
    if(len>128)text+=len-128;
    while((*text&0xc0)==0x80)text++;
    while(*text&&appui_px_text_w(text,font)>width) {
        do {text++;} while((*text&0xc0)==0x80);
    }
    return text;
}
static void files_toolbar(int x,int y,int w) {
    if (file_prompt) {
        const char *labels[]={"","New folder","Rename","Find by name","Find in text","Move to Trash?","Extract into","Go to folder"};
        appui_px_text(x+12,y+16,labels[file_prompt],APPUI_F_BOLD,APPUI_TEXT);
        appui_px_button(x+w-172,y+12,78,30,"Cancel",false);
        appui_px_button(x+w-88,y+12,78,30,file_prompt==F_REMOVE?"Move":file_prompt==F_LOCATION?"Go":"OK",true);
        appui_px_fill(x+12,y+46,w-24,25,APPUI_FIELD);
        appui_px_text(x+18,y+49,files_tail(file_input,w-38,APPUI_F_BODY),APPUI_F_BODY,file_replace_input?APPUI_GREEN:APPUI_TEXT);
    } else {
        for (int row=0;row<2;row++) {
            int left=x+12;
            for(int j=0;j<7 && file_actions[row][j].label;j++){
                const struct file_button *b=&file_actions[row][j];
                const char *label=b->key==10 && file_is_trash()?"Restore":b->label;
                appui_px_button(left,y+8+row*34,b->width,28,label,b->key==10);
                left+=b->width+6;
            }
        }
    }
    char loc[PATH_MAX+300];
    if (*file_query) snprintf(loc,sizeof(loc),"%s  /  %s matches  %s",path,file_content?"Text":"Name",file_query);
    else strcpy(loc,path);
    if(file_prompt)appui_px_text(x+12,y+82,files_tail(loc,w-24,APPUI_F_SMALL),APPUI_F_SMALL,APPUI_SUBTLE);
    else {
        if(visit_at)appui_px_button(x+12,y+76,56,28,"Back",false);
        else appui_px_text_c(x+40,y+82,"Back",APPUI_F_BODY,APPUI_FAINT);
        if(visit_at+1<visit_count)appui_px_button(x+74,y+76,72,28,"Forward",false);
        else appui_px_text_c(x+110,y+82,"Forward",APPUI_F_BODY,APPUI_FAINT);
        appui_px_button(x+152,y+76,60,28,"Home",false);
        if(w>260)appui_px_field(x+218,y+76,w-230,28,files_tail(loc,w-256,APPUI_F_BODY),false);
    }
    appui_px_sep(x,y+108,w);
}
