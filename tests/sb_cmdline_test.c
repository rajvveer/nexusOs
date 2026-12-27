/* Host-side check of the UEFI loader's Secure Boot command-line policy (arch/x86_64/uefi/cmdline_policy.h), driven by
 * tests/test_x64_sb_cmdline.py:  sb_cmdline_test SOURCE OPTION...   (SOURCE: file | loadoptions = chained LoadOptions)
 * prints "allow" or "refuse" per option, one per line. */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "../arch/x86_64/uefi/cmdline_policy.h"

int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "usage: sb_cmdline_test file|loadoptions OPTION...\n"); return 2; }
    bool load_options = !strcmp(argv[1], "loadoptions");
    for (int i = 2; i < argc; i++) printf("%s\n", cmdline_unsigned_allowed(argv[i], (unsigned)strlen(argv[i]), load_options) ? "allow" : "refuse");
    return 0;
}
