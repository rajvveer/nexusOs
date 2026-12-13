/* Photo decoding, navigation and clipped physical rendering in native userspace. */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include "../arch/x86_64/aurora_photos.h"

void window_destroy(int id) { (void)id; }

int main(void) {
    char full[]="/pictures/01.png";
    struct stat st;
    assert(!lstat(full,&st) && file_type_of(full,&st)==FILE_IMAGE);
    photos_scan(full);
    if (photo.error) fprintf(stderr,"PNG failed: %s (%s)\n",photo.error,dlerror());
    assert(photo.count==3 && photo.index==0 && photo.pixels);
    assert(photo.width==800 && photo.height==400 && photos_pixel(0,0)==0xffff0000);
    assert(photos_pixel(799,0)==0xff00ff00 && photos_pixel(799,399)==0xff0000ff);
    assert((photos_pixel(0,399)>>24)==0);
    static uint32_t buffer[900*600];
    aurora_canvas_scaled(buffer,900,600,180);
    photo.view_w=424; photo.view_h=224;
    photos_render(10,20);
    assert(photo.zoom==500 && buffer[100*900+80]==0xff0000 && buffer[100*900+500]==0xff00);
    assert(buffer[100*900+10]==0 && buffer[400*900+90]==0);
    uint32_t checker=buffer[300*900+100];
    assert(checker==0x34383f || checker==0x41454c);
    photos_key(0,'r'); assert((photos_pixel(0,0)>>24)==0 && photos_pixel(399,0)==0xffff0000);
    photos_key(0,'R'); assert(!photo.rotation);
    photos_click(0,photo.view_w-148,18); photos_scroll(-3); assert(photo.zoom==1250);
    photos_drag(120,100,0); photos_drag(-1500,1200,1); photos_drag(-1500,1200,2);
    photos_render(10,20);
    assert(photo.pan_x==-288 && photo.pan_y==138);
    photos_key(0,'0'); assert(photo.fit && !photo.pan_x && !photo.pan_y);
    photos_click(0,60,18);
    if (photo.error) fprintf(stderr,"JPEG failed: %s\n",photo.error);
    assert(photo.index==1 && photo.pixels && photo.width==32 && photo.height==48);
    assert((photos_pixel(12,4)&0xff0000)>0xe00000);
    photos_key(0,' '); assert(photo.index==2 && photo.pixels && photos_pixel(1,1)==0xff103050);
    photos_key(0,' '); assert(photo.index==0);
    photos_key(0,(char)0x82); assert(photo.index==2);
    photos_key(0,(char)0x84); assert(photo.index==0);
    photos_scan("/bad/truncated.png"); assert(!photo.pixels && photo.error);
    photos_scan("/bad/oversize.bmp"); assert(!photo.pixels && photo.error);
    photos_scan("/bad/oversize.png"); assert(!photo.pixels && photo.error);
    photos_scan("/empty"); assert(!photo.count && !photo.pixels && photo.error);
    photos_cleanup();
    puts("[64] AURORA PHOTOS TEST PASSED");
    return 0;
}
