/* Which folder the app's data is in (data_dir.h), on the PC. */
#define EDEN_DATA_DIR_A "ddc-A"
#define EDEN_DATA_DIR_B "ddc-B"
#include "data_dir.h"
#include <stdlib.h>
#include <unistd.h>
static int failed;
static void put(const char *path, const char *text) { FILE *f = fopen(path, "wb"); if (f) { fputs(text, f); fclose(f); } }
static void is(const char *what, const char *folder, enum eden_data_dirs want)
{
    enum eden_data_dirs state;
    const char *found = eden_find_data_dir(&state);
    int ok = !strcmp(found, folder) && state == want;
    printf("%s %s: %s %d\n", ok ? "ok  " : "FAIL", what, found, (int)state);
    failed += !ok;
}
int main(void)
{
    if (system("rm -rf ddc-A ddc-B")) return 2;
    is("neither", "ddc-A", EDEN_DATA_NONE);
    mkdir("ddc-B", 0777); is("only the second", "ddc-B", EDEN_DATA_ONE);
    mkdir("ddc-A", 0777); is("both, not chosen", "ddc-A", EDEN_DATA_OPEN);
    mkdir("ddc-A/config", 0777); mkdir("ddc-B/config", 0777);
    put("ddc-A/config/data-folder.txt", "ddc-B\n"); is("chosen in the first: the second", "ddc-B", EDEN_DATA_CHOSEN);
    put("ddc-A/config/data-folder.txt", "/etc"); is("something else written", "ddc-A", EDEN_DATA_OPEN);
    unlink("ddc-A/config/data-folder.txt"); put("ddc-B/config/data-folder.txt", "ddc-A"); is("chosen in the second: the first", "ddc-A", EDEN_DATA_CHOSEN);
    if (system("rm -rf ddc-B")) return 2;
    is("only the first", "ddc-A", EDEN_DATA_ONE);
    if (symlink("ddc-A", "ddc-B")) return 2;
    is("two names of one folder", "ddc-A", EDEN_DATA_ONE);
    unlink("ddc-B"); put("ddc-B", "a file"); is("the second is a file", "ddc-A", EDEN_DATA_ONE);
    if (system("rm -rf ddc-A ddc-B")) return 2;
    printf(failed ? "FAILED: %d\n" : "PASS\n", failed);
    return failed != 0;
}
