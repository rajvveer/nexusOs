/* Feed a real HID descriptor and parallel packets through usbhid.c, the
 * event1 queue and the gesture code used by desktop.c. No display required. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wreturn-type"  /* fixture has an implicit main return */
#define main run_ps2_fixture
#include "input_test.c"
#undef main
#pragma GCC diagnostic pop
#define report hid_packet
#include "../arch/x86_64/usbhid.c"
#undef report
#include "../arch/x86_64/aurora_gesture.h"

/* No enumeration or hardware I/O is expected in this fixture. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
int usb_control(struct usb_device*d,uint8_t t,uint8_t r,uint16_t v,uint16_t i,void*b,uint16_t l){abort();}
void usb_log_device(const struct usb_device*d,const char*s){abort();}
bool gamepad_sony(uint16_t v,uint16_t p,unsigned*k){abort();}
bool gamepad_descriptor(const uint8_t*d,unsigned l){abort();}
bool gamepad_hid_attach(struct usb_device*d,unsigned i,const uint8_t*b,unsigned n){abort();}
bool gamepad_hid_detach(struct usb_device*d,unsigned i){abort();}
uint64_t xhci_page_alloc(struct xhci*h){abort();}
void xhci_page_free(struct xhci*h,uint64_t p){abort();}
uint64_t xhci_scratch(struct xhci*h){abort();}
bool xhci_endpoint_start(struct usb_endpoint*e){abort();}
#pragma GCC diagnostic pop

#define FINGER 5,13,9,0x22,0xa1,2, 9,0x42,0x15,0,0x25,1,0x75,8,0x95,1,0x81,2, \
    9,0x51,0x25,30,0x81,2, 5,1,9,0x30,9,0x31,0x26,255,127,0x75,16,0x95,2,0x81,2,0xc0
static const uint8_t descriptor[]={5,13,9,5,0xa1,1,0x85,7,FINGER,FINGER,FINGER,
    5,13,9,0x54,0x25,3,0x75,8,0x95,1,0x81,2,0xc0};
static struct hid_state hid;
static struct usb_endpoint endpoint={.owner=&hid};
static struct input_reader reader;
static struct gesture_state g;
static unsigned now;
static bool inhibited,reverse_order;
static struct gesture_result sample(int count,int x,int y,int spread){
    uint8_t data[20]={7};
    for(int i=0;i<count;i++){
        int j=reverse_order?count-1-i:i;
        int px=x+5000*j+(j?spread:-spread);
        uint8_t *p=data+1+6*i;
        p[0]=1;p[1]=j+5;p[2]=px;p[3]=px>>8;p[4]=y;p[5]=y>>8;
    }
    data[19]=count;
    hid_packet(&endpoint,data,sizeof(data));
    int n=read_events(1,&reader);
    assert(n>0);
    for(int i=0;i<n-1;i++){
        assert(events[i].type==3);
        gesture_axis(&g,events[i].code,events[i].value);
    }
    exact(n-1,0,0,0);
    now+=10;
    return gesture_frame(&g,now,inhibited);
}
static void release(void){assert(sample(0,0,0,0).action==G_NONE);}
int main(void){
    usbhid_register_capabilities();input_open(1,&reader);
    hid.device=(void*)1;
    assert(parse(&hid,descriptor,sizeof(descriptor))&&classify(&hid)&&hid.multitouch&&!hid.direct);
    sample(1,7000,7000,0);
    assert(sample(0,0,0,0).action==G_TAP);
    sample(1,7000,7000,0);assert(sample(1,7600,7000,0).action==G_MOVE);release();
    sample(2,7000,7000,0);
    reverse_order=true;
    struct gesture_result r=sample(2,7000,7800,0);assert(r.action==G_SCROLL&&r.y==-1);
    int slots[6]={NX_MT_ID};
    assert(!input_ioctl(1,&reader,0x8018450a,(uint64_t)slots));
    assert(slots[1]==5&&slots[2]==6&&slots[3]==-1);
    sample(1,7000,7500,0);release();
    sample(2,7000,7000,0);r=sample(2,6100,7000,0);assert(r.action==G_SCROLL&&r.x==1);release();
    sample(2,7000,7000,0);r=sample(2,7000,7000,1000);assert(r.action==G_ZOOM&&r.x==1);
    r=sample(2,7000,7000,0);assert(r.action==G_ZOOM&&r.x==-1);release();
    sample(3,7000,7000,0);r=sample(3,3000,7000,0);assert(r.action==G_WORKSPACE&&r.x==1);
    assert(sample(3,1200,7000,0).action==G_NONE);release();
    sample(3,7000,7000,0);r=sample(3,7000,3000,0);assert(r.action==G_OVERVIEW&&r.y==1);release();
    sample(3,7000,7000,0);r=sample(3,11000,7000,0);assert(r.action==G_WORKSPACE&&r.x==-1);release();
    sample(3,7000,7000,0);r=sample(3,7000,11000,0);assert(r.action==G_OVERVIEW&&r.y==-1);release();
    sample(1,7000,7000,0);now+=300;release();
    inhibited=true;sample(3,7000,7000,0);inhibited=false;
    assert(sample(3,7000,3000,0).action==G_NONE);release();
    sample(1,7000,7000,0);
    uint8_t truncated[]={7,1,5};
    hid_packet(&endpoint,truncated,sizeof(truncated));
    assert(read_events(1,&reader)>=2&&!mt_owner);exact(0,0,3,0);
    memset(&hid,0,sizeof(hid));
    assert(parse(&hid,boot_mouse,sizeof(boot_mouse))&&classify(&hid)&&!hid.multitouch);
    puts("PASS: parallel HID -> type B evdev -> tap, move, scroll, pinch, workspace, overview, cancellation");
    return 0;
}
