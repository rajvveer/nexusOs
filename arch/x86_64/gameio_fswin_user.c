/* A native Wayland window that goes fullscreen (games round, io; tests/test_wine_io_input.py): what Aurora's own keys do
 * over a fullscreen program that is not a game - a browser, a video player. A native Wayland program does not close
 * itself on Alt+F4: the compositor does (xdg_toplevel.close).
 *
 *     gameio-fswin [--windowed]
 *
 * Prints "FSWIN ready fullscreen=F size=WxH", "FSWIN keyboard enter|leave", "FSWIN key code=N state=S" for every key it
 * is given (evdev codes) and "FSWIN close" when the compositor closes it; ends with status 0 then, by SIGALRM after
 * 180 s otherwise. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"
#define CHECK(x) do{if(!(x)){printf("FSWIN FAIL line=%d errno=%d\n",__LINE__,errno);fflush(stdout);exit(99);}}while(0)
static struct wl_display* display;static struct wl_compositor* compositor;static struct wl_shm* shm;static struct xdg_wm_base* shell;static struct wl_seat* seat;
static struct wl_surface* surface;static struct xdg_surface* xdg;static struct xdg_toplevel* top;
static int width,height,drawn_w,drawn_h;static bool configured,closed,fullscreen_state;
static void say(const char* format,...){va_list a;va_start(a,format);fputs("FSWIN ",stdout);vprintf(format,a);va_end(a);putchar('\n');fflush(stdout);}
static void ping(void* d,struct xdg_wm_base* b,uint32_t serial){(void)d;xdg_wm_base_pong(b,serial);}
static const struct xdg_wm_base_listener shell_listener={ping};
static void surface_configured(void* d,struct xdg_surface* x,uint32_t serial){(void)d;xdg_surface_ack_configure(x,serial);configured=true;}
static const struct xdg_surface_listener xdg_listener={surface_configured};
static void top_config(void* d,struct xdg_toplevel* t,int32_t w,int32_t h,struct wl_array* states){
    (void)d;(void)t;uint32_t* state;fullscreen_state=false;
    wl_array_for_each(state,states)if(*state==XDG_TOPLEVEL_STATE_FULLSCREEN)fullscreen_state=true;
    if(w>0&&h>0){width=w;height=h;}
}
static void top_close(void* d,struct xdg_toplevel* t){(void)d;(void)t;closed=true;}
static const struct xdg_toplevel_listener top_listener={.configure=top_config,.close=top_close};
static void keyboard_map(void* d,struct wl_keyboard* k,uint32_t format,int fd,uint32_t size){(void)d;(void)k;(void)format;(void)size;close(fd);}
static void keyboard_enter(void* d,struct wl_keyboard* k,uint32_t serial,struct wl_surface* s,struct wl_array* keys){(void)d;(void)k;(void)serial;(void)s;(void)keys;say("keyboard enter");}
static void keyboard_leave(void* d,struct wl_keyboard* k,uint32_t serial,struct wl_surface* s){(void)d;(void)k;(void)serial;(void)s;say("keyboard leave");}
static void keyboard_key(void* d,struct wl_keyboard* k,uint32_t serial,uint32_t time,uint32_t code,uint32_t state){(void)d;(void)k;(void)serial;(void)time;say("key code=%u state=%u",code,state);}
static void keyboard_mods(void* d,struct wl_keyboard* k,uint32_t serial,uint32_t a,uint32_t b,uint32_t c,uint32_t e){(void)d;(void)k;(void)serial;(void)a;(void)b;(void)c;(void)e;}
static void keyboard_repeat(void* d,struct wl_keyboard* k,int32_t rate,int32_t delay){(void)d;(void)k;(void)rate;(void)delay;}
static const struct wl_keyboard_listener keyboard_listener={keyboard_map,keyboard_enter,keyboard_leave,keyboard_key,keyboard_mods,keyboard_repeat};
static void seat_caps(void* d,struct wl_seat* s,uint32_t capabilities){
    (void)d;static struct wl_keyboard* keyboard;
    if((capabilities&WL_SEAT_CAPABILITY_KEYBOARD)&&!keyboard){keyboard=wl_seat_get_keyboard(s);CHECK(keyboard);wl_keyboard_add_listener(keyboard,&keyboard_listener,NULL);}
}
static void seat_name(void* d,struct wl_seat* s,const char* name){(void)d;(void)s;(void)name;}
static const struct wl_seat_listener seat_listener={seat_caps,seat_name};
static void global(void* d,struct wl_registry* registry,uint32_t id,const char* name,uint32_t version){
    (void)d;(void)version;
    if(!strcmp(name,"wl_compositor"))compositor=wl_registry_bind(registry,id,&wl_compositor_interface,4);
    else if(!strcmp(name,"wl_shm"))shm=wl_registry_bind(registry,id,&wl_shm_interface,1);
    else if(!strcmp(name,"xdg_wm_base")){shell=wl_registry_bind(registry,id,&xdg_wm_base_interface,1);xdg_wm_base_add_listener(shell,&shell_listener,NULL);}
    else if(!strcmp(name,"wl_seat")&&!seat){seat=wl_registry_bind(registry,id,&wl_seat_interface,5);wl_seat_add_listener(seat,&seat_listener,NULL);}
}
static void global_remove(void* d,struct wl_registry* r,uint32_t id){(void)d;(void)r;(void)id;}
static const struct wl_registry_listener registry_listener={global,global_remove};
static void draw(void){
    size_t size=(size_t)width*height*4;int fd=memfd_create("fswin",MFD_CLOEXEC);CHECK(fd>=0&&!ftruncate(fd,size));
    uint32_t* data=mmap(NULL,size,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);CHECK(data!=MAP_FAILED);
    for(size_t i=0;i<size/4;i++)data[i]=0xff206040;                      /* one colour: the test counts it in screenshots */
    struct wl_shm_pool* pool=wl_shm_create_pool(shm,fd,size);struct wl_buffer* buffer=wl_shm_pool_create_buffer(pool,0,width,height,width*4,WL_SHM_FORMAT_XRGB8888);CHECK(pool&&buffer);
    wl_surface_attach(surface,buffer,0,0);wl_surface_damage_buffer(surface,0,0,width,height);wl_surface_commit(surface);
    wl_buffer_destroy(buffer);wl_shm_pool_destroy(pool);CHECK(wl_display_roundtrip(display)>=0);CHECK(!munmap(data,size)&&!close(fd));
    drawn_w=width;drawn_h=height;
}
int main(int argc,char** argv){
    bool want_fullscreen=!(argc>1&&!strcmp(argv[1],"--windowed"));alarm(180);
    display=wl_display_connect(NULL);CHECK(display);
    struct wl_registry* registry=wl_display_get_registry(display);wl_registry_add_listener(registry,&registry_listener,NULL);
    CHECK(wl_display_roundtrip(display)>=0&&wl_display_roundtrip(display)>=0);CHECK(compositor&&shm&&shell&&seat);
    surface=wl_compositor_create_surface(compositor);xdg=xdg_wm_base_get_xdg_surface(shell,surface);CHECK(surface&&xdg);xdg_surface_add_listener(xdg,&xdg_listener,NULL);
    top=xdg_surface_get_toplevel(xdg);CHECK(top);xdg_toplevel_add_listener(top,&top_listener,NULL);
    xdg_toplevel_set_title(top,"Native Fullscreen Test");xdg_toplevel_set_app_id(top,"gameio-fswin");
    if(want_fullscreen)xdg_toplevel_set_fullscreen(top,NULL);
    wl_surface_commit(surface);
    while(!configured)CHECK(wl_display_dispatch(display)>=0);
    if(width<=0||height<=0){width=800;height=600;}
    draw();CHECK(wl_display_roundtrip(display)>=0);
    if(width!=drawn_w||height!=drawn_h)draw();
    say("ready fullscreen=%d size=%dx%d",fullscreen_state,width,height);
    while(!closed){CHECK(wl_display_dispatch(display)>=0);if(width!=drawn_w||height!=drawn_h)draw();}
    say("close");
    return 0;
}
