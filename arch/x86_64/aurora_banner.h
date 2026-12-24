/* The desktop's messages (aurora_banner.c): a notification of a program is a card at the top right, newest first; a
 * short message of the desktop itself ("Opening application...") is a small bar at the top centre. */
#ifndef AURORA_BANNER_H
#define AURORA_BANNER_H
#include <stdbool.h>
#include <stdint.h>
void aurora_banner_post(const char* app, const char* title, const char* body, int icon, uint32_t now);   /* icon: ICON_*, -1: a letter */
bool aurora_banner_bounds(int screen_w, int* x, int* y, int* w, int* h);   /* all cards with their shadow; false: none */
void aurora_banner_draw(int screen_w);
int aurora_banner_at(int screen_w, int x, int y);       /* the card there, -1: none; screen coordinates */
void aurora_banner_dismiss(int index);                  /* -1: all */
bool aurora_banner_expire(uint32_t now);                /* true: a card went away */
int aurora_banner_timeout(uint32_t now);                /* ms until the next card goes, -1: none */
bool aurora_message_bounds(const char* text, int screen_w, int* x, int* y, int* w, int* h);
void aurora_message_draw(const char* text, int screen_w);
#endif
