/* Type-B contact recognizer. Delay taps until release, classify using
 * displacement from the initial frame and lock the decision until lift. */
#ifndef AURORA_GESTURE_H
#define AURORA_GESTURE_H
#include "multitouch.h"
enum gesture_action { G_NONE, G_MOVE, G_TAP, G_SCROLL, G_ZOOM, G_WORKSPACE, G_OVERVIEW };
struct gesture_result { enum gesture_action action; int x,y; };
struct gesture_state {
    struct { int id,x,y; } slots[NX_MT_SLOTS];
    int slot,previous,x,y,span,mode;
    bool pending,changed,direct,multi,blocked,tap;
    uint32_t start;
};
static void gesture_axis(struct gesture_state *g, unsigned code,int value) {
    if (code==NX_MT_SLOT) { g->slot=(unsigned)value<NX_MT_SLOTS?value:-1;return; }
    if (g->slot<0) return;
    if (code==NX_MT_ID) {
        int id=(unsigned)value<=65535?value+1:0;
        if (g->slots[g->slot].id!=id) g->changed=true;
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
    for (int i=0;i<NX_MT_SLOTS;i++) if (g->slots[i].id) {
        if (count==1) {
            int a=gesture_abs(x-g->slots[i].x),b=gesture_abs(y-g->slots[i].y);
            span=a>b?a+b/2:b+a/2;
        }
        x+=g->slots[i].x;y+=g->slots[i].y;count++;
    }
    bool changed=g->changed;
    g->pending=g->changed=false;
    if (inhibit) g->blocked=true;
    if (!count) {
        bool tap=g->tap&&!g->multi&&!g->blocked&&now-g->start<260;
        *g=(struct gesture_state){0};
        return (struct gesture_result){tap?G_TAP:G_NONE,0,0};
    }
    if (count>3 || count<g->previous) g->blocked=true;
    if (g->blocked) return none;
    x/=count;y/=count;
    if (changed || !g->previous) {
        g->x=x;g->y=y;g->span=span;g->start=now;
        g->tap=count==1&&!g->previous;
        if (count>1) g->multi=true;
        g->mode=G_NONE;g->previous=count;
        return none;
    }
    int dx=x-g->x,dy=y-g->y,distance=span-g->span;
    int ax=gesture_abs(dx),ay=gesture_abs(dy),ad=gesture_abs(distance);
    if (count==1) {
        if (ax+ay>350) g->tap=false;
        if (g->tap || g->direct) return none;
        dx/=16;dy/=16;g->x+=dx*16;g->y+=dy*16;
        return (struct gesture_result){G_MOVE,dx,dy};
    }
    if (count==3) {
        if (ax>3600 && ax>ay*2) {
            g->blocked=true;
            return (struct gesture_result){G_WORKSPACE,dx<0?1:-1,0};
        }
        if (ay>3600 && ay>ax*2) {
            g->blocked=true;
            return (struct gesture_result){G_OVERVIEW,0,dy<0?1:-1};
        }
        return none;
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
