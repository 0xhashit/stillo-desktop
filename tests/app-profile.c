/* The window-to-profile lookup reads STILLO_APP_PROFILE from a process's environment. */
#define _DEFAULT_SOURCE
#include "../src/core/app-profile.h"
#include <assert.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/wait.h>

static pid_t start(char *const env[]) {
    pid_t pid = fork();
    if (pid == 0) {
        char *argv[] = {"sleep", "5", NULL};
        execve("/bin/sleep", argv, env);
        _exit(127);
    }
    return pid;
}

/* Wait until the child has replaced the test's own environment with its own. */
static void wait_exec(pid_t pid) {
    char path[64], name[32] = "";
    snprintf(path, sizeof path, "/proc/%d/comm", (int)pid);
    for (int i = 0; i < 200 && strncmp(name, "sleep", 5) != 0; i++) {
        FILE *f = fopen(path, "r");
        if (f) { if (!fgets(name, sizeof name, f)) name[0] = 0; fclose(f); }
        usleep(10000);
    }
}

static void stop(pid_t pid) {
    kill(pid, SIGTERM);
    waitpid(pid, NULL, 0);
}

int main(void) {
    char value[256];
    /* Launch records go to a private runtime directory, never the session's. */
    char runtime[] = "/tmp/stillo-app-profile-XXXXXX";
    assert(mkdtemp(runtime));
    setenv("XDG_RUNTIME_DIR", runtime, 1);
    /* Many variables before ours cross the reader's buffer boundary. */
    static char padding[64][300];
    char *env[70];
    int n = 0;
    for (int i = 0; i < 64; i++) {
        snprintf(padding[i], sizeof padding[i], "PAD%d=%0280d", i, i);
        env[n++] = padding[i];
    }
    env[n++] = "STILLO_APP_PROFILE_NOT=wrong";
    env[n++] = "STILLO_APP_PROFILE=com.example.App.desktop:Work: Client";
    env[n] = NULL;
    pid_t tagged = start(env);
    char *plain_env[] = {"PATH=/usr/bin", NULL};
    pid_t plain = start(plain_env);
    wait_exec(tagged);
    wait_exec(plain);
    assert(fg_app_profile_of_pid(tagged, value, sizeof value));
    assert(strcmp(value, "com.example.App.desktop:Work: Client") == 0);
    assert(!fg_app_profile_of_pid(plain, value, sizeof value));
    assert(!fg_app_profile_of_pid(0, value, sizeof value));
    char tiny[8];
    assert(fg_app_profile_of_pid(tagged, tiny, sizeof tiny) && strcmp(tiny, "com.exa") == 0);
    /* A process that cleared its environment (as Chromium does) is found through the shell's record. */
    pid_t cleared = start(plain_env);
    wait_exec(cleared);
    assert(!fg_app_profile_of_pid(cleared, value, sizeof value));
    fg_app_profile_record(cleared, "com.example.App.desktop:Work");
    assert(fg_app_profile_of_pid(cleared, value, sizeof value) && strcmp(value, "com.example.App.desktop:Work") == 0);
    /* A record left by an earlier process with the same pid is not believed. */
    char path[512];
    assert(fg_app_profile_record_path(cleared, path, sizeof path));
    FILE *f = fopen(path, "w");
    fprintf(f, "1 com.example.App.desktop:Stale\n");
    fclose(f);
    assert(!fg_app_profile_of_pid(cleared, value, sizeof value));
    /* A child of a recorded process is found through its parent. */
    pid_t parent = fork();
    if (parent == 0) {
        pid_t child = start(plain_env);
        waitpid(child, NULL, 0);
        _exit(0);
    }
    fg_app_profile_record(parent, "com.example.App.desktop:Home");
    usleep(100000);
    char children[64], line[64] = "";
    snprintf(children, sizeof children, "/proc/%d/task/%d/children", (int)parent, (int)parent);
    f = fopen(children, "r");
    if (f) { if (!fgets(line, sizeof line, f)) line[0] = 0; fclose(f); }
    pid_t child = (pid_t)atoi(line);
    assert(child > 0);
    wait_exec(child);
    assert(fg_app_profile_of_pid(child, value, sizeof value) && strcmp(value, "com.example.App.desktop:Home") == 0);
    stop(child);
    waitpid(parent, NULL, 0);
    stop(cleared);
    stop(tagged);
    stop(plain);
    unlink(path);
    char record[512];
    if (fg_app_profile_record_path(parent, record, sizeof record)) unlink(record);
    snprintf(record, sizeof record, "%s/stillo/app-profiles", runtime);
    rmdir(record);
    snprintf(record, sizeof record, "%s/stillo", runtime);
    rmdir(record);
    rmdir(runtime);
    return 0;
}
