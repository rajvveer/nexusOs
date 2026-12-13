/* Aurora Photos. Display-only transforms, no changes to source files. */
#ifndef AURORA_PHOTOS_H
#define AURORA_PHOTOS_H
#include <stdint.h>
#include <dlfcn.h>
#include "aurora_file_types.h"
#include "aurora_extra.h"
#include "aurora_graphics.h"
#include "../../kernel/window.h"
#include "../../kernel/appui.h"
#include "../../kernel/framebuffer.h"

#define PHOTO_COUNT 4096
#define PHOTO_BYTES (64u<<20)
static struct {
    char dir[PATH_MAX],*names[PHOTO_COUNT];
    int count,index,width,height,rotation;
    uint32_t *pixels;
    const char *format,*error;
    int view_w,view_h,zoom,pan_x,pan_y,last_x,last_y;
    bool fit,drag;
} photo;

static bool photos_size(int w,int h) {
    return w>0 && h>0 && w<=16384 && h<=16384 && (uint64_t)w*h<=24000000;
}

/* GdkPixbuf has built-in PNG and JPEG modules in the pinned Aurora runtime.
 * Stop oversized decodes at size-prepared, before allocating the output. */
static struct {
    void *lib;
    void *(*loader)(const char *,void **);
    unsigned long (*connect)(void *,const char *,void (*)(void *,int,int,void *),void *,void *,int);
    void (*resize)(void *,int,int);
    int (*feed)(void *,const uint8_t *,size_t,void **);
    int (*finish)(void *,void **);
    void *(*get)(void *);
    void *(*orient)(void *);
    int (*width)(void *),(*height)(void *),(*stride)(void *),(*channels)(void *);
    uint8_t *(*pixels)(void *);
    void (*unref)(void *);
} photo_api;

static bool photos_api(void) {
    if (photo_api.lib) return true;
    void *lib=dlopen("libgdk_pixbuf-2.0.so.0",RTLD_NOW|RTLD_LOCAL);
    if (!lib) return false;
#define PHOTO_SYM(field,name) if (!(photo_api.field=dlsym(lib,name))) { dlclose(lib); return false; }
    PHOTO_SYM(loader,"gdk_pixbuf_loader_new_with_type")
    PHOTO_SYM(connect,"g_signal_connect_data")
    PHOTO_SYM(resize,"gdk_pixbuf_loader_set_size")
    PHOTO_SYM(feed,"gdk_pixbuf_loader_write")
    PHOTO_SYM(finish,"gdk_pixbuf_loader_close")
    PHOTO_SYM(get,"gdk_pixbuf_loader_get_pixbuf")
    PHOTO_SYM(orient,"gdk_pixbuf_apply_embedded_orientation")
    PHOTO_SYM(width,"gdk_pixbuf_get_width")
    PHOTO_SYM(height,"gdk_pixbuf_get_height")
    PHOTO_SYM(stride,"gdk_pixbuf_get_rowstride")
    PHOTO_SYM(channels,"gdk_pixbuf_get_n_channels")
    PHOTO_SYM(pixels,"gdk_pixbuf_get_pixels")
    PHOTO_SYM(unref,"g_object_unref")
#undef PHOTO_SYM
    photo_api.lib=lib;
    return true;
}
static void photos_prepared(void *loader,int w,int h,void *oversize) {
    if (!photos_size(w,h)) {
        *(bool *)oversize=true;
        photo_api.resize(loader,1,1);
    }
}
static bool photos_allocate(int w,int h) {
    if (!photos_size(w,h)) { photo.error="Image dimensions exceed the limit"; return false; }
    photo.pixels=malloc((size_t)w*h*4);
    if (!photo.pixels) { photo.error="Not enough memory to display this image"; return false; }
    photo.width=w; photo.height=h;
    return true;
}
static void photos_decode(const uint8_t *data,size_t length) {
    if (!photos_api()) { photo.error="The PNG and JPEG runtime is unavailable"; return; }
    void *loader=photo_api.loader(photo.format[0]=='P'?"png":"jpeg",NULL);
    if (!loader) return;
    bool oversized=false;
    photo_api.connect(loader,"size-prepared",photos_prepared,&oversized,NULL,0);
    bool ok=true;
    for (size_t i=0;i<length && ok && !oversized;i+=32768) {
        size_t n=length-i;
        ok=photo_api.feed(loader,data+i,n>32768?32768:n,NULL);
    }
    if (!photo_api.finish(loader,NULL)) ok=false;
    if (oversized) photo.error="Image dimensions exceed the limit";
    void *raw=ok && !oversized ? photo_api.get(loader):NULL;
    void *buf=raw?photo_api.orient(raw):NULL;
    photo_api.unref(loader);
    if (!buf) return;
    int w=photo_api.width(buf),h=photo_api.height(buf),stride=photo_api.stride(buf),nc=photo_api.channels(buf);
    const uint8_t *base=photo_api.pixels(buf);
    if (base && (nc==3 || nc==4) && photos_size(w,h) && stride>=w*nc && photos_allocate(w,h)) {
        for (int y=0;y<h;y++) {
            const uint8_t *p=base+(size_t)y*stride;
            for (int x=0;x<w;x++,p+=nc) {
                unsigned alpha=nc==4?p[3]:255;
                photo.pixels[y*w+x]=(alpha<<24)|(p[0]<<16)|(p[1]<<8)|p[2];
            }
        }
    }
    photo_api.unref(buf);
}

static uint32_t photos_le(const uint8_t *p) {
    return p[0]|(p[1]<<8)|(p[2]<<16)|((uint32_t)p[3]<<24);
}
/* Windows BI_RGB. The fourth byte in a 32-bit BI_RGB pixel is reserved. */
static void photos_bmp(const uint8_t *data,size_t length) {
    if (length<54 || photos_le(data+14)<40 || data[26]!=1 || data[27] || data[29] || photos_le(data+30)) return;
    int w=(int32_t)photos_le(data+18),h=(int32_t)photos_le(data+22);
    if (h==INT32_MIN || !photos_size(w,abs(h)) || (data[28]!=24 && data[28]!=32)) return;
    int nc=data[28]/8;
    size_t start=photos_le(data+10),stride=(w*nc+3)&~3;
    if (start<14ull+photos_le(data+14) || start+stride*abs(h)>length || !photos_allocate(w,abs(h))) return;
    for (int y=0;y<abs(h);y++) {
        const uint8_t *p=data+start+stride*(h<0?y:h-1-y);
        for (int x=0;x<w;x++,p+=nc) photo.pixels[y*w+x]=0xff000000u|(p[2]<<16)|(p[1]<<8)|p[0];
    }
}

static void photos_reset(void) {
    photo.pan_x=photo.pan_y=0; photo.fit=true; photo.drag=false;
}
static void photos_load(int index) {
    if (index<0 || index>=photo.count) return;
    photos_reset();
    free(photo.pixels); photo.pixels=NULL; photo.rotation=0; photo.index=index;
    photo.error="Could not open this image";
    char full[PATH_MAX];
    if (af_join(full,photo.dir,photo.names[index])) return;
    int fd=open(full,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    if (fd<0) return;
    struct stat s;
    if (fstat(fd,&s) || !S_ISREG(s.st_mode) || s.st_size<=0 || s.st_size>PHOTO_BYTES) {
        close(fd); photo.error="Expected an image file up to 64 MiB"; return;
    }
    size_t n=(size_t)s.st_size,offset=0;
    uint8_t *data=malloc(n);
    if (!data) { close(fd); photo.error="Not enough memory"; return; }
    while (offset<n) {
        ssize_t got=read(fd,data+offset,n-offset);
        if (got<0 && errno==EINTR) continue;
        if (got<=0) break;
        offset+=(size_t)got;
    }
    close(fd);
    photo.format=photo_format(data,offset);
    photo.error="Image is damaged or unsupported";
    if (offset==n && photo.format) {
        if (*photo.format=='B') photos_bmp(data,n);
        else photos_decode(data,n);
    }
    free(data);
    if (photo.pixels) {
        photo.error=NULL;
        printf("[64] AURORA PHOTOS %s %dx%d\n",photo.format,photo.width,photo.height); fflush(stdout);
    }
}
static void photos_cleanup(void) {
    for (int i=0;i<photo.count;i++) free(photo.names[i]);
    free(photo.pixels);
    memset(&photo,0,sizeof(photo));
}
static int photos_compare(const void *a,const void *b) {
    const char *x=*(char *const *)a,*y=*(char *const *)b;
    int result=strcasecmp(x,y);
    return result?result:strcmp(x,y);
}
static void photos_scan(const char *request) {
    photos_cleanup();
    char resolved[PATH_MAX],pictures[PATH_MAX];
    struct stat st;
    if (!request) {
        const char *home=getenv("HOME");
        if (!home || *home!='/') home="/home/nexus";
        request=!af_join(pictures,home,"Pictures") && !lstat(pictures,&st) && S_ISDIR(st.st_mode)?pictures:home;
    }
    if (lstat(request,&st) || (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) || !realpath(request,resolved)) {
        photo.error="Could not open that location"; return;
    }
    strcpy(photo.dir,resolved);
    const char *wanted=NULL;
    if (S_ISREG(st.st_mode)) {
        wanted=strrchr(resolved,'/')+1;
        char *slash=strrchr(photo.dir,'/');
        slash[slash==photo.dir?1:0]=0;
        if (!af_name(wanted) || !(photo.names[0]=strdup(wanted))) { photo.error="Cannot open image"; return; }
        photo.count=1;
    }
    DIR *d=opendir(photo.dir);
    if (d) {
        struct dirent *e;
        while (photo.count<PHOTO_COUNT && (e=readdir(d))) {
            char file[PATH_MAX];
            if (*e->d_name=='.' || (wanted && !strcmp(e->d_name,wanted)) || af_join(file,photo.dir,e->d_name)) continue;
            if (lstat(file,&st) || file_type_of(file,&st)!=FILE_IMAGE) continue;
            if (!(photo.names[photo.count]=strdup(e->d_name))) break;
            photo.count++;
        }
        closedir(d);
    }
    if (!photo.count) { photo.error="No photos in this folder"; return; }
    qsort(photo.names,photo.count,sizeof(char *),photos_compare);
    if (wanted) for (int i=0;i<photo.count;i++) if (!strcmp(wanted,photo.names[i])) photo.index=i;
    photos_load(photo.index);
}

static int photos_min(int a,int b) { return a<b?a:b; }
static int photos_max(int a,int b) { return a>b?a:b; }
static int photos_clamp(int value,int limit) { return photos_max(-limit,photos_min(value,limit)); }
/* Zoom is in thousandths, preserving small fit scales on large images. */
static void photos_layout(int *width,int *height) {
    int w=photo.rotation&1?photo.height:photo.width,h=photo.rotation&1?photo.width:photo.height;
    if (photo.fit) photo.zoom=photos_max(1,photos_min(4000,photos_min(
        (photo.view_w-24)*1000/w,(photo.view_h-24)*1000/h)));
    *width=photos_max(1,(w*photo.zoom+500)/1000);
    *height=photos_max(1,(h*photo.zoom+500)/1000);
    photo.pan_x=photos_clamp(photo.pan_x,photos_max(0,(*width-photo.view_w+1)/2));
    photo.pan_y=photos_clamp(photo.pan_y,photos_max(0,(*height-photo.view_h+1)/2));
}
static void photos_zoom(bool in) {
    if (!photo.pixels) return;
    int w,h;
    photos_layout(&w,&h);
    int old=photo.zoom;
    photo.fit=false;
    photo.zoom=in?photos_min(16000,old+photos_max(1,old/4)):photos_max(1,old*4/5);
    photo.pan_x=(int)((int64_t)photo.pan_x*photo.zoom/old);
    photo.pan_y=(int)((int64_t)photo.pan_y*photo.zoom/old);
}
static void photos_key(int id,char key) {
    if (key==27) { window_destroy(id); return; }
    if (!photo.pixels && (key=='\n' || key=='\r')) {
        /* Replace an empty viewer with Files. A failed launch leaves this window intact. */
        const char *folder=*photo.dir?photo.dir:NULL;
        execl("/bin/aurora-app","/bin/aurora-app","files",folder,(char *)NULL);
        photo.error="Could not open Files";
        return;
    }
    if (!photo.count) return;
    switch ((unsigned char)key) {
    case 0x82: case '\b': photos_load((photo.index+photo.count-1)%photo.count); break;
    case 0x83: case ' ': photos_load((photo.index+1)%photo.count); break;
    case 0x84: photos_load(0); break;
    case 0x85: photos_load(photo.count-1); break;
    case 0x80: case '+': case '=': photos_zoom(true); break;
    case 0x81: case '-': photos_zoom(false); break;
    case '0': case 'f': case 'F': photos_reset(); break;
    case '1': photos_reset(); photo.fit=false; photo.zoom=1000; break;
    case 'r': case 'R': photo.rotation=(photo.rotation+(key=='R'?3:1))%4; photo.pan_x=photo.pan_y=0; break;
    }
}
static inline void photos_scroll(int direction) {
    if (direction==10 || direction==-10) photos_key(0,(char)(direction<0?0x82:0x83));
    else photos_zoom(direction<0);
}
static void photos_drag(int x,int y,int phase) {
    if (!phase) photo.drag=photo.pixels && y>=48 && y<48+photo.view_h;
    else if (photo.drag) {
        photo.pan_x+=x-photo.last_x; photo.pan_y+=y-photo.last_y;
    }
    photo.last_x=x; photo.last_y=y;
    if (phase==2) photo.drag=false;
}

static uint32_t photos_pixel(int x,int y) {
    int w=photo.width,h=photo.height;
    switch (photo.rotation) {
    case 1: return photo.pixels[(h-1-x)*w+y];
    case 2: return photo.pixels[(h-1-y)*w+w-1-x];
    case 3: return photo.pixels[x*w+w-1-y];
    default:return photo.pixels[y*w+x];
    }
}
static uint32_t photos_mix(uint32_t a,uint32_t b,unsigned f) {
    unsigned mask=0x00ff00ff,g=256-f;
    return ((((a&mask)*g+(b&mask)*f)>>8)&mask) |
           ((((a>>8&mask)*g+(b>>8&mask)*f))&~mask);
}
/* Draw clipped physical pixels, including at fractional UI scale. */
static void photos_render(int x,int y) {
    int w,h,cw,ch,scale=aurora_canvas_scale();
    uint32_t *buffer=fb_get_backbuffer();
    if (!buffer || !photo.pixels || photo.view_h<=0) return;
    aurora_canvas_physical(&cw,&ch);
    photos_layout(&w,&h);
    int left=(x+(photo.view_w-w)/2+photo.pan_x)*scale/120;
    int top=(y+(photo.view_h-h)/2+photo.pan_y)*scale/120;
    int sw=photo.rotation&1?photo.height:photo.width,sh=photo.rotation&1?photo.width:photo.height;
    w=w*scale/120; h=h*scale/120;
    int l=photos_max(0,photos_max(left,x*scale/120)),t=photos_max(0,photos_max(top,y*scale/120));
    int r=photos_min(cw,photos_min(left+w,(x+photo.view_w)*scale/120));
    int b=photos_min(ch,photos_min(top+h,(y+photo.view_h)*scale/120));
    int64_t dx=((int64_t)sw<<20)/w,dy=((int64_t)sh<<20)/h;
    for (int j=t;j<b;j++) {
        int v=photos_max(0,(int)(((j-top)*dy+dy/2)>>12)-128);
        int row=v>>8,row2=photos_min(row+1,sh-1);
        for (int i=l;i<r;i++) {
            int u=photos_max(0,(int)(((i-left)*dx+dx/2)>>12)-128);
            int col=u>>8,col2=photos_min(col+1,sw-1);
            uint32_t color=photos_pixel(col,row);
            if (!photo.drag && ((u|v)&255)) {
                color=photos_mix(photos_mix(color,photos_pixel(col2,row),u&255),
                                 photos_mix(photos_pixel(col,row2),photos_pixel(col2,row2),u&255),v&255);
            }
            if (color>>24!=255) {
                uint32_t bg=((i-left)/12+(j-top)/12)%2?0x41454c:0x34383f;
                color=photos_mix(bg,color,color>>24);
            }
            buffer[(size_t)j*cw+i]=color&0xffffff;
        }
    }
}

static const struct { int x,w; char key; const char *label; } photo_buttons[]={
    {12,38,(char)0x82,"<"},{56,38,(char)0x83,">"},
    {-310,38,'-',"-"},{-266,38,'+' ,"+"},{-216,52,'f',"Fit"},{-158,62,'1',"100%"},{-90,78,'r',"Rotate"}
};
static int photos_button_x(int i) {
    int x=photo_buttons[i].x;
    if (x<0 && photo.view_w<420) return -1;
    return x<0?photo.view_w+x:x;
}
static void photos_click(int id,int x,int y) {
    int center=photo.view_h/2+42;
    if (!photo.pixels && photo.view_w>340 && photo.view_h>112 &&
        abs(x-photo.view_w/2)<68 && y>=center+34 && y<center+66) {
        photos_key(id,'\n'); return;
    }
    if (y<9 || y>=39) return;
    for (unsigned i=0;i<sizeof(photo_buttons)/sizeof(*photo_buttons);i++) {
        int pos=photos_button_x(i);
        if (pos>=0 && x>=pos && x<pos+photo_buttons[i].w && (i<2?photo.count>1:photo.pixels!=NULL)) {
            photos_key(id,photo_buttons[i].key); return;
        }
    }
}
static void photos_draw(int id,int a,int b,int c,int d) {
    (void)a;(void)b;(void)c;(void)d;
    int x,y,w,h;
    if (!window_content_px(id,&x,&y,&w,&h)) return;
    appui_px_fill(x,y,w,h,0x111317);
    photo.view_w=w; photo.view_h=photos_max(0,h-84);
    if (h<86) return;
    appui_px_fill(x,y,w,48,0x23262c);
    appui_px_fill(x,y+h-36,w,36,0x1e2126);
    for (unsigned i=0;i<sizeof(photo_buttons)/sizeof(*photo_buttons);i++) {
        int pos=photos_button_x(i);
        if (pos<0) continue;
        bool active=photo.pixels && ((i==4 && photo.fit) || (i==5 && !photo.fit && photo.zoom==1000));
        bool enabled=i<2?photo.count>1:photo.pixels!=NULL;
        int bw=photo_buttons[i].w;
        appui_px_card(x+pos,y+9,bw,30,8,active?0x2468ce:enabled?0x393d46:0x2a2e34);
        appui_px_text_c(x+pos+bw/2,y+15,photo_buttons[i].label,APPUI_F_BOLD,enabled?0xf0f4fa:0x848b97);
    }
    char label[NAME_MAX+64];
    if (photo.count && (w>=528 || (w>=208 && w<420))) {
        snprintf(label,sizeof(label),"%d of %d",photo.index+1,photo.count);
        appui_px_text(x+110,y+16,label,APPUI_F_BODY,0xb9c4d6);
    }
    if (photo.pixels) {
        photos_render(x,y+48);
        snprintf(label,sizeof(label),"%s    %d x %d    %d%%",photo.format,photo.width,photo.height,(photo.zoom+5)/10);
        if (w>240) appui_px_text_r(x+w-16,y+h-26,label,APPUI_F_SMALL,0xb5c3d8);
    } else if (w>340 && h>196) {
        appui_px_text_c(x+w/2,y+h/2-18,photo.error?photo.error:"No image",APPUI_F_BOLD,0xf2f4fa);
        appui_px_text_c(x+w/2,y+h/2+10,"Open a PNG, JPEG or BMP image from Files",APPUI_F_SMALL,0xaab8cf);
        appui_px_button(x+w/2-68,y+h/2+34,136,32,"Browse Files",true);
    }
    if (photo.count && w>320) {
        snprintf(label,sizeof(label),"%s",photo.names[photo.index]);
        size_t n=strlen(label);
        while (n && appui_px_text_w(label,APPUI_F_BODY)>w-240) {
            do { n--; } while (n && ((unsigned char)label[n]&0xc0)==0x80);
            strcpy(label+n,"...");
        }
        appui_px_text(x+14,y+h-27,label,APPUI_F_BODY,0xe6eaf1);
    } else if (!photo.count && w>360)
        appui_px_text(x+14,y+h-26,"Photos    /    PNG, JPEG and BMP",APPUI_F_SMALL,0xb5c3d8);
}
static inline int photos_open(const char *requested) {
    photos_scan(requested);
    int id=window_create("Photos",0,0,112,39,photos_draw,photos_key);
    if (id>=0) { window_set_on_click(id,photos_click); aurora_app_set_drag(photos_drag); }
    return id;
}
#endif
