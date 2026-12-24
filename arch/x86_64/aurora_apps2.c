/* aurora_apps2.h: which aurora-app names belong to the second set of default applications. */
#include <stdio.h>
#include <string.h>
#include "aurora_apps2.h"
#include "aurora_mime.h"

static const char* const APPS[] = {"preview", "player", "diskutil", "archive", "textedit"};
bool aurora_apps2_known(const char* app) { for (unsigned i = 0; i < sizeof(APPS) / sizeof(*APPS); i++) if (!strcmp(app, APPS[i])) return true; return false; }
bool aurora_apps2_multi(const char* app) { return aurora_apps2_known(app) && strcmp(app, "diskutil"); }
int aurora_apps2_open(const char* app, int argc, char** argv) {
    if (!strcmp(app, "preview")) return aurora_preview_open(argc, argv);
    if (!strcmp(app, "player")) return aurora_player_open(argc, argv);
    if (!strcmp(app, "diskutil")) return aurora_diskutil_open();
    if (!strcmp(app, "archive")) return aurora_archive_open(argc, argv);
    if (!strcmp(app, "textedit")) return aurora_textedit_open(argc, argv);
    return -1;
}
int aurora_apps2_cli(int argc, char** argv) {
    if (!strcmp(argv[1], "open")) { if (argc != 3) { fprintf(stderr, "Usage: aurora-app open PATH\n"); return 2; } return aurora_mime_open_cli(argv[2]); }
    if (!strcmp(argv[1], "archive") && argc >= 3 && argv[2][0] == '-' && argv[2][1] == '-') return aurora_archive_cli(argc - 1, argv + 1);
    if (!strcmp(argv[1], "diskutil-helper")) return aurora_diskutil_helper(argc - 1, argv + 1);
    if (!strcmp(argv[1], "player") && argc == 4 && !strcmp(argv[2], "--probe")) return aurora_player_probe(argv[3]);
    return -1;
}
