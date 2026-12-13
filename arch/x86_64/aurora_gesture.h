/* Type-B contact recognizer. Delay taps until release, classify using
 * displacement from the initial frame and lock the decision until lift. */
#ifndef AURORA_GESTURE_H
#define AURORA_GESTURE_H
#include "multitouch.h"
enum gesture_action { G_NONE, G_MOVE, G_TAP, G_SECONDARY, G_SCROLL, G_ZOOM, G_WORKSPACE, G_OVERVIEW, G_SWITCH, G_DESKTOP };
struct gesture_result { enum gesture_action action; int x,y; };
struct gesture_state {
    struct { int id,x,y,start_x,start_y; bool fresh; } slots[NX_MT_SLOTS];
    int slot,previous,x,y,span,mode;
    bool pending,changed,direct,blocked,tap,lifting,replaced;
    uint32_t start;
};
static void gesture_axis(struct gesture_state *g, unsigned code,int value) {
    if (code==NX_MT_SLOT) { g->slot=(unsigned)value<NX_MT_SLOTS?value:-1;return; }
    if (g->slot<0) return;
    if (code==NX_MT_ID) {
        int id=(unsigned)value<=65535?value+1:0;
        if (g->slots[g->slot].id!=id) {
            g->changed=g->slots[g->slot].fresh=true;
            if (g->slots[g->slot].id) g->lifting=true;
            if (id && g->lifting) g->replaced=true;
        }
        g->slots[g->slot].id=id;
    } else if (code==NX_MT_X || code==NX_MT_Y) {
        int v=value<0?0:value>32767?32767:value;
        if (code==NX_MT_X) g->slots[g->slot].x=v;
        else g->slots[g->slot].y=v;
    } else return;
    g->pending=true;
}
static int gesture_abs(int a) { return a<0?-a:a; }
static struct gesture_result gesture_frame(struct gesture_state *g,uint32_t now,bool inhibit) {
    struct gesture_result none={0};
    if (!g->pending) return none;
    int x=0,y=0,count=0,span=0;
    /* Check each contact separately so opposing motion cannot look like a tap. */
    for (int i=0;i<NX_MT_SLOTS;i++) if (g->slots[i].id) {
        if (!g->slots[i].fresh && gesture_abs(g->slots[i].x-g->slots[i].start_x)+
            gesture_abs(g->slots[i].y-g->slots[i].start_y)>350) g->tap=false;
        g->slots[i].fresh=false;
        if (count==1) {
            int a=gesture_abs(x-g->slots[i].x),b=gesture_abs(y-g->slots[i].y);
            span=a>b?a+b/2:b+a/2;
        }
        x+=g->slots[i].x;y+=g->slots[i].y;count++;
    }
    bool changed=g->changed;
    g->pending=g->changed=false;
    if (inhibit || g->replaced || count>4) g->blocked=true;
    if (!count) {
        enum gesture_action action=G_NONE;
        if (g->tap && !g->blocked && now-g->start<260) {
            if (g->previous==1) action=G_TAP;
            if (g->previous==2 && !g->direct) action=G_SECONDARY;
        }
        *g=(struct gesture_state){0};
        return (struct gesture_result){action,0,0};
    }
    /* Fingers seldom lift together. Only a stationary two-finger tap may
     * finish after a partial lift. Never reinterpret the remaining finger. */
    if (g->blocked || g->lifting) return none;
    x/=count;y/=count;
    if (changed || !g->previous) {
        if (g->mode) { g->blocked=true; return none; }
        if (!g->previous) { g->start=now; g->tap=true; }
        if (count>2 || now-g->start>120) g->tap=false;
        for (int i=0;i<NX_MT_SLOTS;i++) {
            g->slots[i].start_x=g->slots[i].x;
            g->slots[i].start_y=g->slots[i].y;
        }
        g->x=x;g->y=y;g->span=span;g->previous=count;
        return none;
    }
    int dx=x-g->x,dy=y-g->y,distance=span-g->span;
    int ax=gesture_abs(dx),ay=gesture_abs(dy),ad=gesture_abs(distance);
    if (count==1) {
        if (g->tap || g->direct) return none;
        dx/=16;dy/=16;g->x+=dx*16;g->y+=dy*16;
        return (struct gesture_result){G_MOVE,dx,dy};
    }
    if (count>=3) {
        bool horizontal=ax>3600 && ax>ay*2;
        if (!horizontal && !(ay>3600 && ay>ax*2)) return none;
        /* One wandering contact must not switch the whole desktop. */
        int direction=(horizontal?dx:dy)<0?1:-1;
        for (int i=0;i<NX_MT_SLOTS;i++) if (g->slots[i].id) {
            int travel=horizontal?g->slots[i].x-g->slots[i].start_x:g->slots[i].y-g->slots[i].start_y;
            if (-direction*travel<1500) return none;
        }
        g->blocked=true;
        if (horizontal) return (struct gesture_result){count==3?G_WORKSPACE:G_SWITCH,direction,0};
        return (struct gesture_result){count==3?G_OVERVIEW:G_DESKTOP,0,direction};
    }
    if (!g->mode) {
        if (ad>=1500 && ad>2*(ax+ay)) g->mode=G_ZOOM;
        else if ((ax>=720 || ay>=720) && ax+ay>ad) g->mode=G_SCROLL;
    }
    if (g->mode==G_ZOOM && ad>=1500) {
        g->span=span;
        return (struct gesture_result){G_ZOOM,distance>0?1:-1,0};
    }
    if (g->mode==G_SCROLL) {
        dx/=720;dy/=720;
        if (!dx&&!dy) return none;
        if (ax>ay) { g->x+=dx*720;g->y=y;dy=0; }
        else { g->y+=dy*720;g->x=x;dx=0; }
        return (struct gesture_result){G_SCROLL,-dx,-dy};
    }
    return none;
}
#endif
