/* Feed parallel and counted HID packets through usbhid.c, the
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
static const uint8_t descriptor[]={5,13,9,5,0xa1,1,0x85,7,FINGER,FINGER,FINGER,FINGER,FINGER,
    5,13,9,0x54,0x25,5,0x75,8,0x95,1,0x81,2,0xc0};
static const uint8_t hybrid[]={5,13,9,5,0xa1,1,0x85,7,FINGER,
    5,13,9,0x54,0x25,5,0x75,8,0x95,1,0x81,2,0xc0};
static const uint8_t confidence[]={5,13,9,5,0xa1,1,0x85,7,
    9,0x22,0xa1,2, 9,0x42,9,0x47,0x15,0,0x25,1,0x75,1,0x95,2,0x81,2,
    0x75,6,0x95,1,0x81,1, 9,0x51,0x75,8,0x25,30,0x81,2,
    5,1,9,0x30,9,0x31,0x26,255,127,0x75,16,0x95,2,0x81,2,0xc0,
    5,13,9,0x54,0x25,5,0x75,8,0x95,1,0x81,2,0xc0};
static struct hid_state hid;
static struct usb_endpoint endpoint={.owner=&hid};
static struct input_reader reader;
static struct gesture_state g;
static unsigned now;
static bool inhibited,reverse_order,split;
static struct gesture_result sample(int count,int x,int y,int spread){
    uint8_t data[32]={7};
    for(int i=0;i<count;i++){
        int j=reverse_order?count-1-i:i;
        int px=x+5000*j+(j?spread:-spread);
        uint8_t *p=data+1+6*i;
        p[0]=1;p[1]=j+5;p[2]=px;p[3]=px>>8;p[4]=y;p[5]=y>>8;
    }
    data[31]=count;
    if (split) {
        for (int i=0;i<(count?count:1);i++) {
            uint8_t packet[8]={7};
            memcpy(packet+1,data+1+6*i,6);
            packet[7]=i?0:count;
            hid_packet(&endpoint,packet,sizeof(packet));
            if (i+1<count) assert(!input_ready(1,&reader));
        }
    } else hid_packet(&endpoint,data,sizeof(data));
    int n=read_events(1,&reader);
    assert(n>0);
    for(int i=0;i<n-1;i++){
        assert(events[i].type==3);
        if (events[i].code<2) g.direct=true;
        else gesture_axis(&g,events[i].code,events[i].value);
    }
    exact(n-1,0,0,0);
    now+=10;
    return gesture_frame(&g,now,inhibited);
}
static void release(void){assert(sample(0,0,0,0).action==G_NONE);}
static void advanced(void){
    struct gesture_result r;
    sample(1,7000,7000,0);sample(2,7000,7000,0);sample(1,7000,7000,0);
    assert(sample(0,0,0,0).action==G_SECONDARY);
    sample(2,7000,7000,0);sample(2,7000,7000,500);release(); /* motion without zoom */
    sample(2,7000,7000,0);sample(1,7600,7000,0);release(); /* movement during lift */
    sample(2,7000,7000,0);now+=300;release();
    hid.direct=true;
    sample(2,7000,7000,0);assert(g.direct);release(); /* no stale right click on a screen */
    hid.direct=false;
    sample(1,7000,7000,0);now+=150;sample(2,7000,7000,0);release();
    sample(4,7000,7000,0);r=sample(4,3000,7000,0);assert(r.action==G_SWITCH && r.x==1);
    assert(sample(4,12000,7000,0).action==G_NONE);release();
    sample(4,7000,7000,0);r=sample(4,11000,7000,0);assert(r.action==G_SWITCH && r.x==-1);release();
    sample(4,7000,7000,0);r=sample(4,7000,3000,0);assert(r.action==G_DESKTOP && r.y==1);release();
    sample(4,7000,7000,0);r=sample(4,7000,11000,0);assert(r.action==G_DESKTOP && r.y==-1);release();
    sample(4,7000,7000,0);assert(sample(4,11000,11000,0).action==G_NONE);release();
    sample(5,7000,7000,0);assert(sample(4,3000,7000,0).action==G_NONE);release();
    sample(2,7000,7000,0);assert(sample(2,7000,7900,0).action==G_SCROLL);
    sample(4,7000,7000,0);assert(sample(4,7000,3000,0).action==G_NONE);release();
}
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
    advanced();
    sample(1,7000,7000,0);
    uint8_t truncated[]={7,1,5};
    hid_packet(&endpoint,truncated,sizeof(truncated));
    assert(read_events(1,&reader)>=2&&!mt_owner);exact(0,0,3,0);
    memset(&hid,0,sizeof(hid));
    hid.device=(void*)1;
    g=(struct gesture_state){0};
    assert(parse(&hid,hybrid,sizeof(hybrid))&&classify(&hid)&&hid.multitouch);
    split=true;advanced();
    sample(1,7000,7000,0);
    uint8_t partial[]={7,1,5,0,30,0,30,4};
    states[0]=&hid;
    hid_packet(&endpoint,partial,sizeof(partial));
    assert(!input_ready(1,&reader) && hid.scan_expected==4 && usbhid_next_event()==hid.scan_deadline);
    usbhid_poll(hid.scan_deadline);
    assert(read_events(1,&reader)>=2 && !mt_owner && !hid.scan_expected);exact(0,0,3,0);
    assert(usbhid_next_event()==~0ULL);
    uint8_t empty[8]={7};hid_packet(&endpoint,empty,sizeof(empty));
    assert(!hid.mt_blocked);
    partial[7]=2;hid_packet(&endpoint,partial,sizeof(partial));
    partial[7]=0;hid_packet(&endpoint,partial,sizeof(partial)); /* duplicate ID */
    assert(hid.mt_blocked && !mt_owner && !input_ready(1,&reader));
    memset(&hid,0,sizeof(hid));
    hid.device=(void*)1;
    assert(parse(&hid,confidence,sizeof(confidence))&&classify(&hid)&&hid.multitouch);
    uint8_t trusted[]={7,3,5,0,30,0,30,1};
    hid_packet(&endpoint,trusted,sizeof(trusted));
    assert(mt_owner==&hid && read_events(1,&reader)==5);
    trusted[1]=1; /* Tip Switch still set, Confidence cleared. */
    hid_packet(&endpoint,trusted,sizeof(trusted));
    assert(!mt_owner && hid.mt_blocked && read_events(1,&reader)>=2);
    exact(0,0,3,0);
    memset(&hid,0,sizeof(hid));
    assert(parse(&hid,boot_mouse,sizeof(boot_mouse))&&classify(&hid)&&!hid.multitouch);
    puts("PASS: parallel and counted HID -> type B evdev -> taps, move, scroll, pinch, workspace, overview, switch, desktop, cancellation");
    return 0;
}
