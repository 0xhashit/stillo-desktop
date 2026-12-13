/* Frozen plugin used as an external v1 consumer written in C. Do not change: see FROZEN. */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv) {
    const char *log = getenv("FAGRAN_COMPAT_LOG");
    FILE *file = log ? fopen(log, "a") : NULL;
    if (!file) return 2;
    fprintf(file, "[%ld, \"%s\", \"%s\", [", (long)getpid(), getenv("FAGRAN_PLUGIN_ID"),
            getenv("FAGRAN_PLUGIN_API_VERSION"));
    for (int i = 1; i < argc; i++) fprintf(file, "%s\"%s\"", i > 1 ? ", " : "", argv[i]);
    fprintf(file, "]]\n");
    fclose(file);
    for (;;) pause();
}
