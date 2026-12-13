/* App profiles: the shell starts each profile of an app with STILLO_APP_PROFILE=<desktop id>:<profile>
 * in its environment. Window lists find a window's profile through the owning process. On Wayland the
 * compositor appends FG_APP_PROFILE_MARK and that value to the app id it publishes to the dock.
 *
 * Chromium and Electron overwrite their own environment block to retitle the process, so the main process of
 * such an app (the one that owns its windows) shows an empty /proc/<pid>/environ. The shell therefore also
 * records each launch in $XDG_RUNTIME_DIR/stillo/app-profiles/<pid> as "<start time> <tag>", and the lookup
 * falls back to that record for the process and a few of its ancestors. */
#ifndef STILLO_APP_PROFILE_H
#define STILLO_APP_PROFILE_H

#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#define FG_APP_PROFILE_ENV "STILLO_APP_PROFILE"
#define FG_APP_PROFILE_MARK "#stillo-profile="

/* Copy the STILLO_APP_PROFILE value in the process's environment into out. */
static inline bool fg_app_profile_of_environ(pid_t pid, char *out, size_t size) {
    if (pid <= 0 || size < 2) return false;
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/environ", (int)pid);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    static const char key[] = FG_APP_PROFILE_ENV "=";
    char buffer[8192];
    size_t used = 0, keep = 0;
    bool found = false;
    for (;;) {
        ssize_t n = read(fd, buffer + keep, sizeof buffer - 1 - keep);
        if (n <= 0) break;
        used = keep + (size_t)n;
        buffer[used] = '\0';
        /* Scan complete NUL-terminated entries; carry a partial last entry into the next read. */
        size_t start = 0;
        while (start < used) {
            size_t end = start;
            while (end < used && buffer[end]) end++;
            if (end == used) break;
            if (strncmp(buffer + start, key, sizeof key - 1) == 0) {
                snprintf(out, size, "%s", buffer + start + sizeof key - 1);
                found = out[0] != '\0';
                close(fd);
                return found;
            }
            start = end + 1;
        }
        keep = used - start;
        if (keep >= sizeof buffer - 1) keep = 0; /* an entry longer than the buffer cannot be ours */
        else memmove(buffer, buffer + start, keep);
    }
    close(fd);
    return found;
}

/* The process's start time and parent from /proc/<pid>/stat; false when it is gone. */
static inline bool fg_app_profile_stat(pid_t pid, unsigned long long *start, pid_t *parent) {
    char path[64], buffer[1024];
    snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    ssize_t n = read(fd, buffer, sizeof buffer - 1);
    close(fd);
    if (n <= 0) return false;
    buffer[n] = '\0';
    char *p = strrchr(buffer, ')'); /* the command name may hold spaces and parentheses */
    if (!p) return false;
    p++;
    /* Fields after the name: state(3) ppid(4) ... starttime(22). */
    char *fields[21] = {0};
    int count = 0;
    char *save = NULL;
    for (char *t = strtok_r(p, " ", &save); t && count < 21; t = strtok_r(NULL, " ", &save)) fields[count++] = t;
    if (count < 20) return false;
    if (parent) *parent = (pid_t)atoi(fields[1]);
    if (start) *start = strtoull(fields[19], NULL, 10);
    return true;
}

static inline bool fg_app_profile_record_path(pid_t pid, char *out, size_t size) {
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (!runtime || !*runtime) return false;
    return snprintf(out, size, "%s/stillo/app-profiles/%d", runtime, (int)pid) < (int)size;
}

/* Record that the shell started pid with this tag. */
static inline void fg_app_profile_record(pid_t pid, const char *tag) {
    char path[512];
    unsigned long long start;
    if (pid <= 0 || !tag || !fg_app_profile_stat(pid, &start, NULL) || !fg_app_profile_record_path(pid, path, sizeof path))
        return;
    char *slash = strrchr(path, '/');
    *slash = '\0';
    char *mid = strrchr(path, '/');
    *mid = '\0';
    mkdir(path, 0700); /* $XDG_RUNTIME_DIR/stillo */
    *mid = '/';
    mkdir(path, 0700);
    *slash = '/';
    FILE *file = fopen(path, "w");
    if (!file) return;
    fprintf(file, "%llu %s\n", start, tag);
    fclose(file);
}

/* The tag the shell recorded for pid, if that record is about this very process. */
static inline bool fg_app_profile_of_record(pid_t pid, unsigned long long start, char *out, size_t size) {
    char path[512], line[600];
    if (!fg_app_profile_record_path(pid, path, sizeof path)) return false;
    FILE *file = fopen(path, "r");
    if (!file) return false;
    bool ok = fgets(line, sizeof line, file) != NULL;
    fclose(file);
    if (!ok) return false;
    char *space = strchr(line, ' ');
    if (!space || strtoull(line, NULL, 10) != start) return false;
    space++;
    space[strcspn(space, "\n")] = '\0';
    if (!*space) return false;
    snprintf(out, size, "%s", space);
    return true;
}

/* Copy the process's profile tag into out: from its environment, or from the shell's launch record for it or
 * one of its nearest ancestors. Returns false when the process has none or cannot be read. */
static inline bool fg_app_profile_of_pid(pid_t pid, char *out, size_t size) {
    if (fg_app_profile_of_environ(pid, out, size)) return true;
    for (int depth = 0; depth < 4 && pid > 1; depth++) {
        unsigned long long start;
        pid_t parent;
        if (!fg_app_profile_stat(pid, &start, &parent)) return false;
        if (fg_app_profile_of_record(pid, start, out, size)) return true;
        pid = parent;
    }
    return false;
}

#endif
