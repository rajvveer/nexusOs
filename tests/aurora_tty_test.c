/* Portable regression suite: cc -std=c11 -O2 -Wall -Wextra -Werror tests/aurora_tty_test.c */
#undef NDEBUG
#include <assert.h>
#include "../arch/x86_64/aurora_tty_screen.h"

static struct vt_screen v;
static void send_bytes(const char *s){
    while(*s)vt_feed(&v,(unsigned char)*s++);
}
static void check_row(int y,const char *s){
    struct vt_cell *row=vt_row(&v,y);
    for(int x=0;x<v.cols;x++)assert(row[x].ch==(*s?*s++:' '));
    assert(!*s);
}
static void cursor_and_erase(void){
    vt_reset(&v,5,3);
    send_bytes("abcde");
    assert(v.wrap&&v.pos.y==0&&v.pos.x==4);
    send_bytes("fghi\rX\033[K");check_row(0,"abcde");check_row(1,"X");
    send_bytes("\033[1;2H\033[2P");check_row(0,"ade");
    send_bytes("\033[2@");check_row(0,"a  de");
    send_bytes("BC\033[1K");check_row(0,"    e");
    send_bytes("\033[2J\033[H\033[?7labcdef");check_row(0,"abcdf");
    send_bytes("\033[?7h\033[2;2H\0337\033[3;5H\0338!\033[6n");
    check_row(1," !");
    assert(v.pending==6&&!memcmp(v.input,"\033[2;3R",6));
    send_bytes("\033[2J\033[Hfoo\bA\r\nbar");check_row(0,"foA");check_row(1,"bar");
}
static void colors_and_controls(void){
    vt_reset(&v,20,5);
    send_bytes("\033[1;4;31;44mR\033[0;38;5;142;48;2;255;255;255mQ\033[0mn");
    struct vt_cell *row=vt_row(&v,0);
    assert(row[0].fg==1&&row[0].bg==4&&row[0].style==(VT_BOLD|VT_UNDER));
    assert(row[1].fg==142&&row[1].bg==231&&!row[1].style);
    assert(row[2].fg==7&&!row[2].bg&&!row[2].style);
    send_bytes("\033]0;hidden\a\033]52;c;hidden\033\\\033Pignored\033\\Z");
    check_row(0,"RQnZ");
    send_bytes("\033[?1049h\033[?25lalt");check_row(0,"alt");assert(v.hidden);
    send_bytes("\033[?1049l\033[?25h.");check_row(0,"RQnZ.");assert(!v.hidden);
    send_bytes("\033[?1h");
    v.pending=0;assert(vt_key(&v,0x80));
    send_bytes("\033[?1l");
    assert(vt_key(&v,0x82)&&vt_key(&v,0x83)&&vt_key(&v,127)&&vt_key(&v,'\n')&&vt_key(&v,'\b')&&vt_key(&v,3));
    const char keys[]="\033OA\033[D\033[C\033[3~\r\177\003";
    assert(v.pending==sizeof(keys)-1&&!memcmp(keys,v.input,v.pending));
    v.pending=sizeof(v.input)-2;assert(!vt_key(&v,0x81)&&v.pending==sizeof(v.input)-2);
}
static void scroll_and_resize(void){
    vt_reset(&v,8,4);
    send_bytes("a\r\nb\r\nc\r\nd\r\n");
    assert(v.history==1);check_row(-1,"a");check_row(0,"b");check_row(2,"d");
    v.offset=1;
    send_bytes("e\r\n");assert(v.history==2&&v.offset==2);check_row(-2,"a");
    send_bytes("\033[2;3r\033[3;1H\n");
    check_row(0,"c");check_row(1,"e");check_row(2,"");
    assert(v.history==2);
    send_bytes("\033[r\033[4;1Hx");
    vt_resize(&v,2,2);check_row(1,"x");
    vt_resize(&v,8,4);check_row(1,"x");check_row(2,"");
    for(int i=0;i<2000;i++){send_bytes("\r\n");vt_feed(&v,'A'+i%26);}
    assert(v.history==VT_HISTORY&&v.offset==VT_HISTORY);
    assert(vt_row(&v,3)[0].ch=='A'+1999%26);
    assert(vt_row(&v,-VT_HISTORY)[0].ch=='A'+(1999-3-VT_HISTORY)%26);
    send_bytes("\033[3J");assert(!v.history&&!v.offset);
}
static void protocol_bounds(void){
    vt_reset(&v,0,0);
    send_bytes("\033[99999999999999999999999999C\033[;;;;;;;;;;;;;;;;;;;H!\033[999999999P");
    assert(v.cols==1&&v.rows==1);
    uint32_t seed=17;
    for(int i=0;i<100000;i++){
        seed=1664525*seed+1013904223;
        if(!(i%503))vt_resize(&v,seed%400,(seed>>16)%160);
        if(!(i%197))send_bytes("\033[?1049h");
        if(!(i%211))send_bytes("\033[?1049l");
        vt_feed(&v,seed>>24);
        assert(v.pos.x>=0&&v.pos.x<v.cols&&v.pos.y>=0&&v.pos.y<v.rows);
        assert(v.top>=0&&v.top<=v.bottom&&v.bottom<v.rows);
        assert(v.offset>=0&&v.offset<=v.history&&v.history<=VT_HISTORY);
        assert(v.pending<=sizeof(v.input));
    }
}
int main(void){
    cursor_and_erase();colors_and_controls();scroll_and_resize();protocol_bounds();
    puts("Aurora TTY tests passed: ANSI, keys, scrollback, alternate screen, resize and bounds");
    return 0;
}
