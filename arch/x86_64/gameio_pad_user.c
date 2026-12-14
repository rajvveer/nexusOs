/* gameio-pad: a scripted game controller made with /dev/uinput, for the Windows-games controller tests
 * (tests/test_wine_io_pad.py). Built there with zig for x86_64-linux-gnu; not part of the system image.
 *
 *   gameio-pad KIND [--delay MS] [--step MS] [--cycles N] [--linger MS] [--wait FILE]
 *
 * KIND is the controller as the Linux driver for it presents it (name, ids, buttons, axes), which is what SDL's and
 * Wine's mappings key on:
 *   x360       Microsoft X-Box 360 pad (045e:028e, xpad): A B X Y LB RB Back Start Guide L3 R3, sticks +-32768, triggers
 *              0..255 on ABS_Z/ABS_RZ, D-pad on ABS_HAT0X/Y, FF_RUMBLE
 *   xone       Microsoft Xbox One S pad (045e:02ea, xpad): the same layout, triggers 0..1023
 *   ds4        Sony DualShock 4 (054c:09cc, hid-playstation: "Wireless Controller"): Cross Circle Triangle Square L1 R1 L2 R2
 *              Share Options PS L3 R3, sticks 0..255, L2/R2 on ABS_Z/ABS_RZ, D-pad hat, FF_RUMBLE
 *   generic    Logitech Dual Action (046d:c216, hid-generic): 12 buttons from BTN_TRIGGER, X/Y/Z/RZ 0..255, hat, no rumble
 *   ffstick    Microsoft SideWinder Force Feedback 2 (045e:001b): 8 buttons, X/Y/RZ/throttle 0..1023, hat, and real force
 *              feedback (FF_CONSTANT, FF_PERIODIC + FF_SINE, FF_SPRING, FF_DAMPER, FF_GAIN, FF_AUTOCENTER): what a
 *              DirectInput force-feedback effect needs (a rumble-only pad has none through DirectInput, as on Windows)
 * After --delay (default 1500 ms; with --wait FILE: once FILE exists, then the delay) the pad plays its pattern --cycles times (default 1): one control at a time for 60 % of
 * --step (default 400 ms), then neutral: the eleven buttons in the order above (the generic pad: its first eleven), D-pad
 * up, down, left, right, left stick right, left, down, up, right stick right, left, down, up, left trigger, right
 * trigger. Each step prints "PAD step=N name=NAME t=MS"; force feedback played by a program prints
 * "PAD rumble strong=S weak=W" (and "PAD rumble stop"). After the pattern the pad stays for --linger (default 500 ms),
 * then it is destroyed ("PAD gone"): that is the unplug. Exit status 0 unless uinput failed. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct kind {
    const char* id; const char* name; uint16_t vendor, product, version; int buttons[13]; int button_count;
    int stick_min, stick_max, trigger_max; int trigger_buttons; int rumble; int right_x, right_y, left_trigger, right_trigger;
};
static const struct kind KINDS[] = {
    {"x360", "Microsoft X-Box 360 pad", 0x045e, 0x028e, 0x0114, {BTN_SOUTH, BTN_EAST, BTN_NORTH, BTN_WEST, BTN_TL, BTN_TR, BTN_SELECT, BTN_START, BTN_MODE, BTN_THUMBL, BTN_THUMBR}, 11,
     -32768, 32767, 255, 0, 1, ABS_RX, ABS_RY, ABS_Z, ABS_RZ},
    {"xone", "Microsoft Xbox One S pad", 0x045e, 0x02ea, 0x0408, {BTN_SOUTH, BTN_EAST, BTN_NORTH, BTN_WEST, BTN_TL, BTN_TR, BTN_SELECT, BTN_START, BTN_MODE, BTN_THUMBL, BTN_THUMBR}, 11,
     -32768, 32767, 1023, 0, 1, ABS_RX, ABS_RY, ABS_Z, ABS_RZ},
    {"ds4", "Wireless Controller", 0x054c, 0x09cc, 0x8111, {BTN_SOUTH, BTN_EAST, BTN_NORTH, BTN_WEST, BTN_TL, BTN_TR, BTN_SELECT, BTN_START, BTN_MODE, BTN_THUMBL, BTN_THUMBR, BTN_TL2, BTN_TR2}, 13,
     0, 255, 255, 1, 1, ABS_RX, ABS_RY, ABS_Z, ABS_RZ},
    {"generic", "Logitech Logitech Dual Action", 0x046d, 0xc216, 0x0110, {BTN_TRIGGER, BTN_THUMB, BTN_THUMB2, BTN_TOP, BTN_TOP2, BTN_PINKIE, BTN_BASE, BTN_BASE2, BTN_BASE3, BTN_BASE4, BTN_BASE5, BTN_BASE6}, 12,
     0, 255, 0, 0, 0, ABS_Z, ABS_RZ, -1, -1},
    {"ffstick", "Microsoft SideWinder Force Feedback 2 Joystick", 0x045e, 0x001b, 0x0100, {BTN_TRIGGER, BTN_THUMB, BTN_THUMB2, BTN_TOP, BTN_TOP2, BTN_PINKIE, BTN_BASE, BTN_BASE2}, 8,
     0, 1023, 0, 0, 2, ABS_RZ, ABS_THROTTLE, -1, -1},
};
static const char* const BUTTON_NAMES[11] = {"a", "b", "x", "y", "lb", "rb", "back", "start", "guide", "l3", "r3"};
static int fd; static uint64_t start_ms; static struct ff_effect effects[16]; static int effect_set[16];

static uint64_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
static void emit(int type, int code, int value) {
    struct input_event e; memset(&e, 0, sizeof(e)); e.type = (uint16_t)type; e.code = (uint16_t)code; e.value = value;
    if (write(fd, &e, sizeof(e)) != (ssize_t)sizeof(e)) perror("gameio-pad: write");
}
static void sync_report(void) { emit(EV_SYN, SYN_REPORT, 0); }
/* Force feedback: the uinput upload/erase protocol and play/stop events (rumble magnitudes of the played effect). */
static void handle_requests(int timeout_ms) {
    struct pollfd p = {fd, POLLIN, 0};
    while (poll(&p, 1, timeout_ms) > 0) {
        struct input_event e; timeout_ms = 0;
        if (read(fd, &e, sizeof(e)) != (ssize_t)sizeof(e)) return;
        if (e.type == EV_UINPUT && e.code == UI_FF_UPLOAD) {
            struct uinput_ff_upload up; memset(&up, 0, sizeof(up)); up.request_id = (uint32_t)e.value;
            if (ioctl(fd, UI_BEGIN_FF_UPLOAD, &up)) continue;
            if (up.effect.id >= 0 && up.effect.id < 16) { effects[up.effect.id] = up.effect; effect_set[up.effect.id] = 1; }
            up.retval = 0; ioctl(fd, UI_END_FF_UPLOAD, &up);
        } else if (e.type == EV_UINPUT && e.code == UI_FF_ERASE) {
            struct uinput_ff_erase er; memset(&er, 0, sizeof(er)); er.request_id = (uint32_t)e.value;
            if (ioctl(fd, UI_BEGIN_FF_ERASE, &er)) continue;
            if (er.effect_id < 16) effect_set[er.effect_id] = 0;
            er.retval = 0; ioctl(fd, UI_END_FF_ERASE, &er);
        } else if (e.type == EV_FF && e.code < 16) {
            if (e.value && effect_set[e.code] && effects[e.code].type == FF_RUMBLE)
                printf("PAD rumble strong=%u weak=%u t=%llu\n", effects[e.code].u.rumble.strong_magnitude, effects[e.code].u.rumble.weak_magnitude, (unsigned long long)(now_ms() - start_ms));
            else if (e.value && effect_set[e.code]) printf("PAD effect type=0x%x level=%d length=%u t=%llu\n", effects[e.code].type,
                                                           effects[e.code].type == FF_CONSTANT ? effects[e.code].u.constant.level : 0, effects[e.code].replay.length, (unsigned long long)(now_ms() - start_ms));
            else printf("PAD rumble stop t=%llu\n", (unsigned long long)(now_ms() - start_ms));
            fflush(stdout);
        }
    }
}
static void wait_ms(int ms) { uint64_t end = now_ms() + (uint64_t)ms; while (now_ms() < end) handle_requests((int)(end - now_ms())); }

int main(int argc, char** argv) {
    const struct kind* k = NULL; int delay = 1500, step = 400, cycles = 1, linger = 500; const char* wait_file = NULL;
    for (unsigned i = 0; argc > 1 && i < sizeof(KINDS) / sizeof(KINDS[0]); i++) if (!strcmp(argv[1], KINDS[i].id)) k = &KINDS[i];
    if (!k) { fprintf(stderr, "usage: gameio-pad x360|xone|ds4|generic|ffstick [--delay MS] [--step MS] [--cycles N] [--linger MS] [--wait FILE]\n"); return 2; }
    for (int i = 2; i + 1 < argc; i += 2) {
        int value = atoi(argv[i + 1]);
        if (!strcmp(argv[i], "--wait")) { wait_file = argv[i + 1]; continue; }
        if (!strcmp(argv[i], "--delay")) delay = value; else if (!strcmp(argv[i], "--step")) step = value;
        else if (!strcmp(argv[i], "--cycles")) cycles = value; else if (!strcmp(argv[i], "--linger")) linger = value;
    }
    fd = open("/dev/uinput", O_RDWR | O_NONBLOCK);
    if (fd < 0) { perror("gameio-pad: /dev/uinput"); return 1; }
    int failed = ioctl(fd, UI_SET_EVBIT, EV_KEY) | ioctl(fd, UI_SET_EVBIT, EV_ABS);
    for (int i = 0; i < k->button_count; i++) failed |= ioctl(fd, UI_SET_KEYBIT, k->buttons[i]);
    int center = (k->stick_min + k->stick_max + 1) / 2;
    const int sticks[4] = {ABS_X, ABS_Y, k->right_x, k->right_y};
    for (int i = 0; i < 4; i++) {
        struct uinput_abs_setup a; memset(&a, 0, sizeof(a)); a.code = (uint16_t)sticks[i]; a.absinfo.value = center; a.absinfo.minimum = k->stick_min; a.absinfo.maximum = k->stick_max;
        if (k->stick_min < 0) { a.absinfo.fuzz = 16; a.absinfo.flat = 128; }
        failed |= ioctl(fd, UI_ABS_SETUP, &a);
    }
    const int triggers[2] = {k->left_trigger, k->right_trigger};
    for (int i = 0; i < 2; i++) if (triggers[i] >= 0) {
        struct uinput_abs_setup a; memset(&a, 0, sizeof(a)); a.code = (uint16_t)triggers[i]; a.absinfo.maximum = k->trigger_max; failed |= ioctl(fd, UI_ABS_SETUP, &a);
    }
    for (int code = ABS_HAT0X; code <= ABS_HAT0Y; code++) {
        struct uinput_abs_setup a; memset(&a, 0, sizeof(a)); a.code = (uint16_t)code; a.absinfo.minimum = -1; a.absinfo.maximum = 1; failed |= ioctl(fd, UI_ABS_SETUP, &a);
    }
    struct uinput_setup setup; memset(&setup, 0, sizeof(setup));
    setup.id.bustype = BUS_USB; setup.id.vendor = k->vendor; setup.id.product = k->product; setup.id.version = k->version; strcpy(setup.name, k->name);
    if (k->rumble) { failed |= ioctl(fd, UI_SET_EVBIT, EV_FF) | ioctl(fd, UI_SET_FFBIT, FF_RUMBLE); setup.ff_effects_max = 16; }
    if (k->rumble == 2) {
        static const int force_bits[] = {FF_CONSTANT, FF_PERIODIC, FF_SINE, FF_SPRING, FF_DAMPER, FF_GAIN, FF_AUTOCENTER};
        for (unsigned i = 0; i < sizeof(force_bits) / sizeof(force_bits[0]); i++) failed |= ioctl(fd, UI_SET_FFBIT, force_bits[i]);
    }
    failed |= ioctl(fd, UI_DEV_SETUP, &setup) | ioctl(fd, UI_DEV_CREATE);
    if (failed) { perror("gameio-pad: uinput setup"); return 1; }
    char sysname[64] = ""; ioctl(fd, UI_GET_SYSNAME(sizeof(sysname)), sysname);
    start_ms = now_ms(); printf("PAD created kind=%s name=\"%s\" id=%04x:%04x sys=%s\n", k->id, k->name, k->vendor, k->product, sysname); fflush(stdout);
    for (int i = 0; i < 4; i++) emit(EV_ABS, sticks[i], center);
    sync_report();
    if (wait_file) {
        struct stat st; uint64_t limit = now_ms() + 600000;
        while (stat(wait_file, &st) && now_ms() < limit) wait_ms(50);
        printf("PAD go t=%llu\n", (unsigned long long)(now_ms() - start_ms)); fflush(stdout);
    }
    wait_ms(delay);
    int hold = step * 6 / 10, number = 0;
    for (int cycle = 0; cycle < cycles; cycle++) {
        for (int i = 0; i < 11; i++) {
            printf("PAD step=%d name=%s t=%llu\n", number++, BUTTON_NAMES[i], (unsigned long long)(now_ms() - start_ms)); fflush(stdout);
            if (i < k->button_count) { emit(EV_KEY, k->buttons[i], 1); sync_report(); }
            wait_ms(hold);
            if (i < k->button_count) { emit(EV_KEY, k->buttons[i], 0); sync_report(); }
            wait_ms(step - hold);
        }
        static const struct { const char* name; int code, value; } hat[4] = {{"up", ABS_HAT0Y, -1}, {"down", ABS_HAT0Y, 1}, {"left", ABS_HAT0X, -1}, {"right", ABS_HAT0X, 1}};
        for (int i = 0; i < 4; i++) {
            printf("PAD step=%d name=%s t=%llu\n", number++, hat[i].name, (unsigned long long)(now_ms() - start_ms)); fflush(stdout);
            emit(EV_ABS, hat[i].code, hat[i].value); sync_report(); wait_ms(hold); emit(EV_ABS, hat[i].code, 0); sync_report(); wait_ms(step - hold);
        }
        static const char* const stick_names[8] = {"lx+", "lx-", "ly+", "ly-", "rx+", "rx-", "ry+", "ry-"};
        for (int i = 0; i < 8; i++) {
            printf("PAD step=%d name=%s t=%llu\n", number++, stick_names[i], (unsigned long long)(now_ms() - start_ms)); fflush(stdout);
            emit(EV_ABS, sticks[i / 2], i % 2 ? k->stick_min : k->stick_max); sync_report(); wait_ms(hold); emit(EV_ABS, sticks[i / 2], center); sync_report(); wait_ms(step - hold);
        }
        for (int i = 0; i < 2; i++) {
            printf("PAD step=%d name=%s t=%llu\n", number++, i ? "rt" : "lt", (unsigned long long)(now_ms() - start_ms)); fflush(stdout);
            if (triggers[i] >= 0) emit(EV_ABS, triggers[i], k->trigger_max);
            if (k->trigger_buttons) emit(EV_KEY, k->buttons[11 + i], 1);
            if (triggers[i] < 0 && !k->trigger_buttons) emit(EV_KEY, k->buttons[6 + i], 1);           /* no trigger axes: buttons 7 and 8 */
            sync_report(); wait_ms(hold);
            if (triggers[i] >= 0) emit(EV_ABS, triggers[i], 0);
            if (k->trigger_buttons) emit(EV_KEY, k->buttons[11 + i], 0);
            if (triggers[i] < 0 && !k->trigger_buttons) emit(EV_KEY, k->buttons[6 + i], 0);
            sync_report(); wait_ms(step - hold);
        }
    }
    printf("PAD pattern done t=%llu\n", (unsigned long long)(now_ms() - start_ms)); fflush(stdout);
    wait_ms(linger);
    ioctl(fd, UI_DEV_DESTROY); close(fd);
    printf("PAD gone t=%llu\n", (unsigned long long)(now_ms() - start_ms)); fflush(stdout);
    return 0;
}
