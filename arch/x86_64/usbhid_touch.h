/* Parallel USB HID digitizers. Require complete finger collections so a
 * truncated packet or part of a hybrid scan never becomes a click. The
 * compositor shares one event1 pointer, so only one surface owns a gesture. */
static struct hid_state *mt_owner;
static void mt_cancel(struct hid_state *state) {
    if (mt_owner != state) return;
    input_source_motion(0, 3, 0);  /* SYN_DROPPED cancels taps as well as motion */
    for (int i=0; i<NX_MT_SLOTS; i++) if (state->tracking[i]) {
        input_source_motion(EV_ABS,NX_MT_SLOT,i);
        input_source_motion(EV_ABS,NX_MT_ID,-1);
        state->tracking[i]=0;
    }
    input_source_report(1);
    mt_owner=NULL;
}
static bool mt_report(struct hid_state *state, unsigned id, const uint8_t *data, unsigned length) {
    struct contact { int id,x,y; unsigned fields; bool down; } finger[NX_MT_SLOTS]={0};
    int count=-1, active=0, found=0;
    for (unsigned i=0;i<state->item_count;i++) {
        const struct hid_item *item=&state->items[i];
        if (item->report_id!=id || !(item->flags&ITEM_VARIABLE)) continue;
        unsigned usage=item->usage_min;
        if (!item->finger && usage!=USAGE(13,0x54)) continue;
        if (item->bit+item->size>length*8) goto invalid;
        int value=(int)field(data,item->bit,item->size,item->logical_min<0);
        if (usage==USAGE(13,0x54)) { count=value; continue; }
        if (item->finger>NX_MT_SLOTS) goto invalid;
        struct contact *p=finger+item->finger-1;
        if (usage==USAGE(13,0x42)) { p->down=value!=0; p->fields|=1; }
        if (usage==USAGE(13,0x51)) { p->id=value; p->fields|=2; }
        if (usage==USAGE(1,0x30) && !(p->fields&4)) { p->x=scale(value,item); p->fields|=4; }
        if (usage==USAGE(1,0x31) && !(p->fields&8)) { p->y=scale(value,item); p->fields|=8; }
    }
    for (int i=0;i<NX_MT_SLOTS;i++) {
        if (!finger[i].fields) continue;
        if (finger[i].fields!=15) goto invalid;
        found++;
        if (!finger[i].down) continue;
        if (finger[i].id<0 || finger[i].id>65535) goto invalid;
        for (int j=0;j<i;j++) if (finger[j].down && finger[i].id==finger[j].id) goto invalid;
        active++;
    }
    if (!found) return false;
    if (count>found || (count>=0 && count<active)) goto invalid;
    if (mt_owner && mt_owner!=state) return false;
    if (!active && !mt_owner) return false;
    mt_owner=active?state:NULL;
    /* Preserve slot identity even if a controller changes contact order. */
    for (int s=0;s<NX_MT_SLOTS;s++) if (state->tracking[s]) {
        bool present=false;
        for (int i=0;i<NX_MT_SLOTS;i++) if (finger[i].down && finger[i].id+1==state->tracking[s]) present=true;
        if (!present) {
            state->tracking[s]=0;
            input_source_motion(EV_ABS,NX_MT_SLOT,s);
            input_source_motion(EV_ABS,NX_MT_ID,-1);
        }
    }
    for (int i=0;i<NX_MT_SLOTS;i++) if (finger[i].down) {
        struct contact *p=finger+i;
        int slot=-1;
        for (int s=0;s<NX_MT_SLOTS;s++) {
            if (state->tracking[s]==p->id+1) { slot=s; break; }
            if (slot<0 && !state->tracking[s]) slot=s;
        }
        if (slot<0) goto invalid;
        state->tracking[slot]=p->id+1;
        input_source_motion(EV_ABS,NX_MT_SLOT,slot);
        input_source_motion(EV_ABS,NX_MT_ID,p->id);
        input_source_motion(EV_ABS,NX_MT_X,p->x);
        input_source_motion(EV_ABS,NX_MT_Y,p->y);
        if (state->direct && active==1) {
            input_source_motion(EV_ABS,0,p->x);
            input_source_motion(EV_ABS,1,p->y);
        }
    }
    return true;
invalid:
    mt_cancel(state);
    return false;
}
