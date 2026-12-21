/* USB digitizers: one parallel report or a counted scan split across
 * reports. Publish a whole scan atomically to the shared event1 pointer.
 * Drop an interrupted scan and ignore its tail until all fingers lift. */
#define MT_SCAN_TIMEOUT_NS 50000000ULL
static struct hid_state *mt_owner;
static void mt_cancel(struct hid_state *state) {
    state->scan_expected=state->scan_used=0;
    state->mt_blocked=true;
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
    struct hid_contact packet[NX_MT_SLOTS]={0}, *finger=packet;
    int count=-1, active=0, found=0;
    for (unsigned i=0;i<state->item_count;i++) {
        const struct hid_item *item=&state->items[i];
        if (item->report_id!=id || !(item->flags&ITEM_VARIABLE)) continue;
        unsigned usage=item->usage_min;
        if (!item->finger && usage!=USAGE(13,0x54)) continue;
        if (item->bit+item->size>length*8) goto invalid;
        int value=(int)field(data,item->bit,item->size,item->logical_min<0);
        if (usage==USAGE(13,0x54)) {
            if ((unsigned)value>NX_MT_SLOTS) goto invalid;
            count=value; continue;
        }
        if (item->finger>NX_MT_SLOTS) goto invalid;
        struct hid_contact *p=finger+item->finger-1;
        if (usage==USAGE(13,0x47) && !value) p->untrusted=true; /* HID Confidence */
        if (usage==USAGE(13,0x42)) { p->down=value!=0; p->fields|=1; }
        if (usage==USAGE(13,0x51)) { p->id=value; p->fields|=2; }
        if (usage==USAGE(1,0x30) && !(p->fields&4)) { p->x=scale(value,item); p->fields|=4; }
        if (usage==USAGE(1,0x31) && !(p->fields&8)) { p->y=scale(value,item); p->fields|=8; }
    }
    for (int i=0;i<NX_MT_SLOTS;i++) {
        if (!finger[i].fields) continue;
        if (finger[i].fields!=15) goto invalid;
        found++;
    }
    if (!found) return false;
    if (state->scan_expected || count>found) {
        /* Hybrid convention: the first packet gives the total number
         * of records (including lifts), continuations give zero. */
        uint64_t now=native_clock_ns();
        if (!state->scan_expected) {
            state->scan_expected=(unsigned)count;
            state->scan_id=id;
            state->scan_deadline=now+MT_SCAN_TIMEOUT_NS;
        } else if (count!=0 || id!=state->scan_id || now>=state->scan_deadline) goto invalid;
        for (int i=0;i<NX_MT_SLOTS;i++) if (packet[i].fields) {
            if (state->scan_used<state->scan_expected) state->scan[state->scan_used++]=packet[i];
            else if (packet[i].down) goto invalid;
        }
        if (state->scan_used<state->scan_expected) return false;
        finger=state->scan;
        count=(int)state->scan_expected;
        state->scan_used=state->scan_expected=0;
        for (int i=count;i<NX_MT_SLOTS;i++) finger[i]=(struct hid_contact){0};
    }
    for (int i=0;i<NX_MT_SLOTS;i++) if (finger[i].down) {
        if (finger[i].untrusted || finger[i].id<0 || finger[i].id>65535) goto invalid;
        for (int j=0;j<i;j++) if (finger[j].down && finger[i].id==finger[j].id) goto invalid;
        active++;
    }
    if (count>=0 && count<active) goto invalid;
    if (state->mt_blocked) {
        if (!active) state->mt_blocked=false;
        return false;
    }
    if (mt_owner && mt_owner!=state) return false;
    if (!active && !mt_owner) return false;
    /* Mark a direct surface from its first frame even if two fingers
     * land together. Otherwise a screen tap can right-click a stale cursor. */
    bool position=state->direct && (!mt_owner || active==1);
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
        struct hid_contact *p=finger+i;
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
        if (position) {
            position=false;
            input_source_motion(EV_ABS,0,p->x);
            input_source_motion(EV_ABS,1,p->y);
        }
    }
    return true;
invalid:
    mt_cancel(state);
    return false;
}
