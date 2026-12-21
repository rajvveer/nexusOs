/* Hosted editor tests. The disk backend has separate fault-injection coverage
 * in aurora_extra_test.c. This fixture never opens a file or connection. */
#undef NDEBUG
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

static char *text,message[256],path[128]="/tmp/notes.txt";
static size_t cursor,length,capacity;
static int scroll,view_rows,view_cols;
static bool load_failed,dirty,discard,closed,fail_save,fail_reserve;
static size_t line_start(size_t at){while(at&&text[at-1]!='\n')at--;return at;}
static size_t line_end(size_t at){while(at<length&&text[at]!='\n')at++;return at;}
static bool reserve(size_t n){
    if(fail_reserve)return false;
    if(n>capacity){text=realloc(text,n);assert(text);capacity=n;}
    return true;
}
static bool notes_save(void){if(fail_save)return false;dirty=false;return true;}
static void window_destroy(int id){assert(!id);closed=true;}
static bool window_content_px(int id,int *x,int *y,int *w,int *h){
    assert(!id);if(x)*x=1;if(y)*y=29;*w=702;*h=546;return true;
}
enum { UF_UI,APPUI_TEXT,APPUI_ACCENT,APPUI_SUBTLE,APPUI_BG,APPUI_ORANGE,APPUI_F_BODY,APPUI_F_SMALL,APPUI_F_BOLD };
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
static int ui_text_width(const char *s,int f){return (int)strlen(s)*8;}
static int appui_px_text_w(const char *s,int f){return (int)strlen(s)*8;}
static void appui_px_field(int x,int y,int w,int h,const char *s,int c){}
static void appui_px_button(int x,int y,int w,int h,const char *s,bool b){}
static void appui_px_text(int x,int y,const char *s,int f,int c){}
static void appui_px_text_r(int x,int y,const char *s,int f,int c){}
static void appui_px_sep(int x,int y,int w){}
static void appui_px_vsep(int x,int y,int h){}
static void appui_px_fill(int x,int y,int w,int h,int c){assert(w>=0&&h>=0);}
static void ui_text_n(int x,int y,const char *s,int n,int f,int c){assert(n>=0&&(size_t)n<=strlen(s));}
static void ui_cell_glyph(int x,int y,char ch,int fg,int bg){assert(ch);}
#pragma GCC diagnostic pop
#include "../arch/x86_64/aurora_notes.h"

static void key(int k){notes_key(0,(char)k);assert(strlen(text)==length&&cursor<=length);}
static void type(const char *s){while(*s)key(*s++);}
static void reset(const char *s){
    notes_cleanup();
    fail_save=fail_reserve=dirty=load_failed=closed=discard=false;
    cursor=scroll=0;length=strlen(s);assert(reserve(length+1));strcpy(text,s);
}
static void draw(void){notes_draw(0,0,0,0,0);}
int main(void){
    reset("test");
    key(1);aurora_notes_input("\xe0\xa4\xa8");aurora_notes_input("\xf0\x9f\x98\x80");
    assert(cursor==7&&length==7);key(0x82);assert(cursor==3);
    key(6);aurora_notes_input("\xe0\xa4\xa8");assert(note.matched&&note.match==0);
    key('\b');assert(!note.query[0]);key(27);key(26);assert(length==3);
    key(26);assert(!strcmp(text,"test"));
    reset("original");
    type("aurora native notes\n");key(19);
    type("saved twice\n");key(19);
    assert(!strcmp(text,"aurora native notes\nsaved twice\noriginal")&&!dirty);
    key(26);assert(dirty);key(25);assert(!dirty);
    key(26);key('!');key(25);assert(dirty&&!strcmp(text,"aurora native notes\nsaved twice!original"));
    fail_save=true;key(19);assert(dirty);key(26);assert(dirty);
    fail_save=false;key(19);assert(!dirty);
    type("word");key(26);assert(!dirty);key(25);assert(dirty);
    reset("old");type("new");fail_save=true;key(19);key(26);assert(dirty&&!strcmp(text,"old"));
    reset("abc def\nxy\n12345678");
    key(0xa3);assert(cursor==4);key(0x85);key(0x81);assert(cursor==10);
    key(0x81);assert(cursor==18);key(0xa4);assert(!cursor);
    key(0x93);key(0x93);key(3);key(0xa5);key(22);
    assert(!strcmp(text,"abc def\nxy\n12345678ab"));key(26);assert(!dirty);
    key(1);key(24);assert(!length);key(22);assert(!strcmp(text,"abc def\nxy\n12345678"));
    key(1);fail_reserve=true;key('!');assert(!strcmp(text,"abc def\nxy\n12345678"));
    fail_reserve=false;key('!');assert(!strcmp(text,"!"));key(26);assert(length==19);
    reset("Hello\nthere\nhELLo");
    key(6);type("hell");assert(note.matched&&cursor==0);key('\n');assert(cursor==12);
    key('\n');assert(!cursor);key(0x80);assert(cursor==12);key('x');assert(!note.matched);
    key('\b');assert(note.matched);draw();key(27);assert(!note.search&&!dirty);
    reset("a\xc3\xa9\xf0\x9f\x8c\x8d\r\nz");
    key(0x83);key(0x83);assert(cursor==3);key(127);assert(cursor==3&&length==6);
    key(26);draw();assert(length==10);key(0x85);assert(cursor==7);
    key(0x83);assert(cursor==9);key('\b');assert(length==8);key(26);assert(length==10);
    reset("one\ntwo\n");draw();notes_click(0,NOTE_LEFT+8,NOTE_TOP+NOTE_STEP);assert(cursor==5);
    notes_click(0,12,NOTE_TOP);assert(note_lo()==0&&note_hi()==4);
    notes_click(0,550,20);assert(note.search);notes_click(0,640,20);assert(!note.search);
    reset("");for(int i=0;i<300;i++)key('\n');
    draw();assert(scroll>0);notes_scroll(-12);int at=scroll;draw();assert(scroll==at);
    for(int i=0;i<300;i++)key(26);
    assert(length==300-NOTE_EDITS&&dirty);
    key(4);assert(!closed&&note.confirm);key(27);assert(!closed&&!note.confirm);
    key(4);key('\n');assert(discard&&closed);
    reset("locked");load_failed=true;key(1);key('x');key(127);assert(!dirty&&!strcmp(text,"locked"));
    notes_cleanup();free(text);
    puts("PASS Aurora Notes: history, branches, save point, selection, search, navigation, UTF-8, scrolling, discard prompt");
    return 0;
}
