/* Activity Monitor (aurora_activity.c): aurora-app activity. */
#ifndef AURORA_ACTIVITY_H
#define AURORA_ACTIVITY_H
#include <stdbool.h>
#define AURORA_ACTION_ACTIVITY 151     /* desktop action: Activity Monitor */
#define AURORA_ACTION_SCREENSHOT 150   /* desktop action: the Screenshot panel (aurora_screenshot.h) */
int aurora_activity_open(void);
bool aurora_activity_tick(void);       /* the main loop: one sample a second */
#endif
