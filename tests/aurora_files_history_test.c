/* Guest-only fixture. Run as /sbin/init on a disposable image. */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include "../arch/x86_64/aurora_extra.c"
void aurora_child_disconnect(void) { abort(); }
bool window_content_px(int id,int *x,int *y,int *w,int *h) {
    (void)id;(void)x;(void)y;(void)h;if(w)*w=752;return true;
}
int places_click(int x,int y,char *folder,size_t size,char *note,size_t cap) {
    (void)x;(void)y;(void)note;(void)cap;snprintf(folder,size,"%s",home_dir());return 1;
}
static void press(unsigned code){files_key(0,(char)code);}
static void enter(const char *s){while(*s)press((unsigned char)*s++);press('\n');}

int main(void) {
    char temp[]="/tmp/history-XXXXXX"; assert(mkdtemp(temp));
    assert(!setenv("HOME",temp,1)&&!chdir(temp));
    assert(!mkdir("zebra",0700)&&!mkdir("B side",0700));
    int fd=open("alpha",O_CREAT|O_EXCL|O_WRONLY,0600);
    assert(fd>=0&&write(fd,"hello",5)==5&&!close(fd));
    strcpy(path,temp);files_refresh();
    assert(entry_count==3&&folder_count==2&&!strcasecmp(entries[0],"B side")&&!strcasecmp(entries[1],"zebra"));
    press(0x81);press('\n');assert(!entry_count&&visit_at==1);
    files_click(0,PLACES_WIDTH+20,80);assert(!strcmp(path,temp)&&selected==1&&visit_at==0);
    files_click(0,PLACES_WIDTH+90,80);assert(!entry_count&&visit_at==1);
    press('\b');assert(!strcmp(path,temp)&&selected==1);
    press(0x82);assert(!entry_count);press(0x83);assert(selected==1);
    press(7);enter("hello");assert(entry_count==1&&!strcasecmp(entries[0],"alpha"));
    press(12);enter("alpha");assert(file_prompt==F_LOCATION&&!strcmp(path,temp)&&file_content&&entry_count==1);
    press(27);assert(file_content&&entry_count==1&&strstr(message,"matches"));
    press(27);assert(entry_count==3);
    /* A match beyond the content scan limit is deliberately omitted. */
    char block[8192];memset(block,'x',sizeof(block));
    fd=open("alpha",O_WRONLY|O_APPEND);assert(fd>=0);
    for(int i=0;i<32;i++)assert(write(fd,block,sizeof(block))==(ssize_t)sizeof(block));
    assert(write(fd,"outside",7)==7&&!close(fd));
    press(7);enter("outside");assert(!entry_count&&strstr(message,"256 KiB"));
    press(27);assert(entry_count==3);
    files_click(0,PLACES_WIDTH+240,80);assert(file_prompt==F_LOCATION);enter("~/B side");
    assert(!file_prompt&&!entry_count);press(0x82);assert(entry_count==3);
    press(12);enter("zebra");assert(!entry_count&&visit_at+1==visit_count);
    press(0x83);assert(!entry_count);press(0x87);assert(entry_count==3);
    assert(!rmdir("zebra"));unsigned index=visit_at;
    press(0x82);assert(!strcmp(path,temp)&&visit_at==index);
    press(18);assert(entry_count==2);
    for(unsigned i=0;i<FILE_HISTORY;i++){press(12);enter("B side");files_click(0,8,32);}
    assert(visit_count==FILE_HISTORY&&visit_at==FILE_HISTORY-1);
    file_job=100;press(0x82);assert(visit_at==FILE_HISTORY-1);file_job=-1;
    press(0x82);assert(!entry_count);press(0x83);assert(entry_count==2);
    free_entries();assert(!unlink("alpha")&&!rmdir("B side")&&!chdir("/")&&!rmdir(temp));
    puts("AURORA FILE HISTORY PASSED");return 0;
}
