/* Commit navigation only after the full target listing succeeds. A disappearing
 * drive must not leave the address and the selected file in different folders. */
enum { FILE_HISTORY=32, FILE_SEARCH_ENTRIES=8192 };
struct file_visit { char folder[PATH_MAX],leaf[NAME_MAX+1]; int first; };
static struct file_visit visits[FILE_HISTORY];
static unsigned visit_at,visit_count;
static size_t folder_count;
struct file_row { char *name; bool folder; };

static void free_entries(void) {
    for(size_t i=0;i<entry_count;i++) free(entries[i]);
    free(entries);entries=NULL;entry_count=folder_count=0;
}
static int compare_entries(const void *a,const void *b) {
    const struct file_row *left=a,*right=b;
    if(left->folder!=right->folder) return left->folder?-1:1;
    int order=strcasecmp(left->name,right->name);
    return order?order:strcmp(left->name,right->name);
}
static bool files_list(const char *folder,const char *query,bool content) {
    if(strlen(query)>=sizeof(file_query)){strcpy(message,"Search is too long.");return false;}
    DIR *dir=opendir(folder);
    if(!dir){error("Open folder");return false;}
    size_t budget=16*1024*1024,checked=0,count=0,allocated=0;
    struct file_row *rows=NULL;
    int failed=0; bool partial=false;
    for(;;) {
        errno=0;
        struct dirent *entry=readdir(dir);
        if(!entry){failed=errno;break;}
        const char *name=entry->d_name;
        if(!strcmp(name,".")||!strcmp(name,"..")||!strcasecmp(name,AF_TRASH)) continue;
        if(*query) {
            if(checked++>=FILE_SEARCH_ENTRIES || (content&&!budget)){partial=true;break;}
            if(content) {
                char file[PATH_MAX];
                if(af_join(file,folder,name)||!af_text_match(file,query,&budget)) continue;
            } else if(!strcasestr(name,query)) continue;
        }
        if(count==allocated) {
            if(allocated>SIZE_MAX/2/sizeof(*rows)){failed=ENOMEM;break;}
            allocated=allocated?allocated*2:64;
            struct file_row *more=realloc(rows,allocated*sizeof(*rows));
            if(!more){failed=ENOMEM;break;}
            rows=more;
        }
        bool is_folder=entry->d_type==DT_DIR;
        if(entry->d_type==DT_UNKNOWN || entry->d_type==DT_LNK) {
            struct stat st;
            is_folder=!fstatat(dirfd(dir),name,&st,0)&&S_ISDIR(st.st_mode);
        }
        rows[count]=(struct file_row){strdup(name),is_folder};
        if(!rows[count].name){failed=ENOMEM;break;}
        count++;
    }
    if(closedir(dir)&&!failed)failed=errno;
    char **next=NULL;
    if(!failed && count && !(next=malloc(count*sizeof(*next)))) failed=ENOMEM;
    if(failed) {
        for(size_t i=0;i<count;i++) free(rows[i].name);
        free(rows);errno=failed;error("Read folder");return false;
    }
    if(count>1)qsort(rows,count,sizeof(*rows),compare_entries);
    free_entries();
    for(size_t i=0;i<count;i++){next[i]=rows[i].name;if(rows[i].folder)folder_count++;}
    free(rows);entries=next;entry_count=count;selected=0;scroll=0;last_clicked=SIZE_MAX;
    if(folder!=path)strcpy(path,folder);
    if(query!=file_query)strcpy(file_query,query);
    file_content=content&&*file_query;
    if(*file_query) {
        const char *limit=content&&!budget?" (16 MiB scan limit)":partial?" (first 8192 items)":content?" (first 256 KiB/file)":"";
        snprintf(message,sizeof(message),"%zu matches%s. Esc clears.",count,limit);
    } else if(file_is_trash())strcpy(message,"Choose an item and press Enter to restore. Backspace returns.");
    else snprintf(message,sizeof(message),"%zu items. Ctrl+L opens a folder. Ctrl+F finds names. Ctrl+G finds text.",count);
    return true;
}
static bool files_navigate(const char *target,int step) {
    if(file_job>0)return false;
    if(step) {
        if((step<0&&!visit_at)||(step>0&&visit_at+1>=visit_count))return false;
        target=visits[step<0?visit_at-1:visit_at+1].folder;
    }
    if(!target||!*target){strcpy(message,"Enter a folder path.");return false;}
    char full[PATH_MAX],resolved[PATH_MAX];
    if(target[0]!='/') {
        bool home=target[0]=='~'&&(!target[1]||target[1]=='/');
        int n=snprintf(full,sizeof(full),"%s%s%s",home?home_dir():path,home?"":"/",home?target+1:target);
        if(n<0||n>=(int)sizeof(full)){errno=ENAMETOOLONG;error("Open folder");return false;}
        target=full;
    }
    if(!realpath(target,resolved)){error("Open folder");return false;}
    struct file_visit prior={.first=scroll};
    strcpy(prior.folder,path);
    if(selected<entry_count)snprintf(prior.leaf,sizeof(prior.leaf),"%s",entries[selected]);
    if(!files_list(resolved,"",false))return false;
    if(!step&&!strcmp(prior.folder,path))return true;
    visits[visit_at]=prior;
    if(step) {
        visit_at=step<0?visit_at-1:visit_at+1;
        file_select(visits[visit_at].leaf);
        if((size_t)visits[visit_at].first<entry_count)scroll=visits[visit_at].first;
    } else {
        if(visit_at+1==FILE_HISTORY) {
            memmove(visits,visits+1,(FILE_HISTORY-1)*sizeof(*visits));visit_at--;
        }
        visit_at++;visit_count=visit_at+1;
    }
    strcpy(visits[visit_at].folder,path);
    printf("[64] AURORA FILES FOLDER path=%s items=%zu\n",path,entry_count);fflush(stdout);
    return true;
}
