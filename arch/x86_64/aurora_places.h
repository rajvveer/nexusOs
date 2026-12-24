/* The mounted removable drives, for the sidebar of Files (aurora_places.c). */
#ifndef AURORA_PLACES_H
#define AURORA_PLACES_H
#include <stdbool.h>
#include <stddef.h>
struct place_drive { char source[64], point[256], name[64]; };
bool places_tick(void);     /* true when the mounted drives changed (checked at most every 500 ms) */
int places_count(void);
const struct place_drive* places_drive(int i);
bool places_eject(int i);   /* starts to unmount every volume of the drive and to stop it; false: another one is being ejected */
bool places_ejected(char* message, size_t capacity, bool* failed);   /* true once, when that has ended; message says how */
#endif
