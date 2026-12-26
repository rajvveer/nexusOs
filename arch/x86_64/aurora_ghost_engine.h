#ifndef AURORA_GHOST_ENGINE_H
#define AURORA_GHOST_ENGINE_H
#include <stdbool.h>
void ghost_init(const char* path);
const char* ghost_file(void);
bool ghost_send(const char* prompt, bool attach);
bool ghost_screen(const char* prompt);
bool ghost_guide(const char* prompt);
bool ghost_voice(void);
bool ghost_can_read(void);
bool ghost_read_aloud(void);
bool ghost_busy(void);
bool ghost_guiding(void);
bool ghost_tick(void);
void ghost_stop(void);
void ghost_reset(void);
const char* ghost_answer(void);
const char* ghost_status(void);
const char* ghost_action(void);
bool ghost_apply(void);
void ghost_save(void);
#endif
