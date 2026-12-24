/* The built-in applications that live in their own files (aurora_app.c opens them). Each returns the window id, < 0 on failure. */
#ifndef AURORA_APPS_H
#define AURORA_APPS_H
int calculator_app_open(void);              /* aurora_calculator.c */
int calendar_app_open(void);                /* aurora_calendar.c */
int paint_app_open(const char* path);       /* aurora_paint.c */
int files_app_open(const char* path);         /* aurora_files.c: a folder, or a file to show in its folder */
int mines_app_open(void);                   /* aurora_mines.c */
int notes_app_open(const char* path);       /* aurora_notes.c: NULL: the notebook */
int terminal_app_open(const char* name, const char* argument);      /* aurora_terminal.c: terminal|shell [FOLDER], runfile PROGRAM */
int monitor_app_open(void);                 /* aurora_monitor.c */
int photos_app_open(const char* path);      /* aurora_photos.c: a picture, a folder, or NULL: all pictures */
int software_app_open(const char* argument); /* aurora_software.c: --updates */
int package_app_open(const char* path);     /* aurora_package.c: a .deb file */
int home_app_open(void);                    /* aurora_home.c */
int about_app_open(void), help_app_open(void);      /* aurora_help.c */
#endif
