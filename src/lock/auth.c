/* Password checks. A helper process forked at start-up, before any thread exists, runs PAM for each
 * attempt, so a slow or crashing PAM module never freezes or breaks the lock screen itself. The helper
 * answers one byte per attempt: 1 accepted, 0 refused. Only that byte can unlock. */
#include "lock.h"
#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <pwd.h>
#include <security/pam_appl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <syslog.h>
#include <unistd.h>

#define MAX_PASSWORD 1024

static int to_helper = -1, from_helper = -1;
static pid_t helper = -1;

static bool full_write(int fd, const void *data, size_t size) {
    const char *p = data;
    while (size) {
        ssize_t n = write(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        size -= (size_t)n;
    }
    return true;
}

static bool full_read(int fd, void *data, size_t size) {
    char *p = data;
    while (size) {
        ssize_t n = read(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        p += n;
        size -= (size_t)n;
    }
    return true;
}

/* ---- the helper ---- */

typedef struct {
    const char *password, *user;
    char said[256]; /* the last error or information text, such as faillock's "account locked" */
} Answer;

static int converse(int count, const struct pam_message **messages, struct pam_response **responses, void *data) {
    Answer *answer = data;
    struct pam_response *replies = calloc((size_t)count, sizeof(*replies));
    if (!replies) return PAM_BUF_ERR;
    for (int i = 0; i < count; i++) {
        switch (messages[i]->msg_style) {
        case PAM_PROMPT_ECHO_OFF:
            replies[i].resp = strdup(answer->password);
            break;
        case PAM_PROMPT_ECHO_ON:
            replies[i].resp = strdup(answer->user);
            break;
        case PAM_ERROR_MSG:
        case PAM_TEXT_INFO:
            if (messages[i]->msg && *messages[i]->msg)
                snprintf(answer->said, sizeof(answer->said), "%s", messages[i]->msg);
            break;
        default:
            break;
        }
        if ((messages[i]->msg_style == PAM_PROMPT_ECHO_OFF || messages[i]->msg_style == PAM_PROMPT_ECHO_ON) &&
            !replies[i].resp) {
            for (int j = 0; j < i; j++) {
                if (replies[j].resp) {
                    explicit_bzero(replies[j].resp, strlen(replies[j].resp));
                    free(replies[j].resp);
                }
            }
            free(replies);
            return PAM_BUF_ERR;
        }
    }
    *responses = replies;
    return PAM_SUCCESS;
}

/* The package installs /etc/pam.d/stillo-lock. A build run from the tree falls back to the service of a
 * locker that is installed, and then to login; a missing service is refused by PAM's "other" policy. */
static const char *service(void) {
    static const char *const names[] = {"stillo-lock", "swaylock", "i3lock"};
    for (size_t i = 0; i < G_N_ELEMENTS(names); i++) {
        char path[64];
        snprintf(path, sizeof(path), "/etc/pam.d/%s", names[i]);
        if (access(path, R_OK) == 0) return names[i];
        snprintf(path, sizeof(path), "/usr/lib/pam.d/%s", names[i]);
        if (access(path, R_OK) == 0) return names[i];
    }
    return "login";
}

static bool authenticate(const char *user, const char *password, char *said, size_t said_size) {
    Answer answer = {password, user, {0}};
    struct pam_conv conversation = {converse, &answer};
    pam_handle_t *handle = NULL;
    int status = pam_start(service(), user, &conversation, &handle);
    if (status != PAM_SUCCESS) return false;
    status = pam_authenticate(handle, 0);
    if (status == PAM_SUCCESS) pam_setcred(handle, PAM_REFRESH_CRED);
    if (status == PAM_MAXTRIES && !answer.said[0])
        snprintf(answer.said, sizeof(answer.said), "Too many attempts. Wait a while and try again.");
    pam_end(handle, status);
    snprintf(said, said_size, "%s", answer.said);
    return status == PAM_SUCCESS;
}

static void helper_main(int requests, int results) {
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (getppid() == 1) _exit(0);
    struct passwd *pw = getpwuid(getuid());
    if (!pw) _exit(1);
    char *user = strdup(pw->pw_name);
    openlog("stillo-lock", LOG_PID, LOG_AUTHPRIV);
    static char password[MAX_PASSWORD + 1];
    for (;;) {
        uint32_t length;
        if (!full_read(requests, &length, sizeof(length)) || length > MAX_PASSWORD) _exit(0);
        bool read_all = full_read(requests, password, length);
        password[read_all ? length : 0] = '\0';
        char said[256] = {0};
        char ok = read_all && authenticate(user, password, said, sizeof(said)) ? 1 : 0;
        explicit_bzero(password, sizeof(password));
        /* The answer: one byte for the result, one for the length of PAM's message, then the message. */
        unsigned char said_length = (unsigned char)strnlen(said, 255);
        if (!read_all || !full_write(results, &ok, 1) || !full_write(results, &said_length, 1) ||
            !full_write(results, said, said_length))
            _exit(0);
    }
}

bool fg_auth_spawn(void) {
    int requests[2], results[2];
    if (pipe2(requests, O_CLOEXEC) < 0) return false;
    if (pipe2(results, O_CLOEXEC) < 0) {
        close(requests[0]);
        close(requests[1]);
        return false;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(requests[0]); close(requests[1]); close(results[0]); close(results[1]);
        return false;
    }
    if (pid == 0) {
        close(requests[1]);
        close(results[0]);
        helper_main(requests[0], results[1]);
        _exit(0);
    }
    close(requests[0]);
    close(results[1]);
    if (to_helper >= 0) close(to_helper);
    if (from_helper >= 0) close(from_helper);
    to_helper = requests[1];
    from_helper = results[0];
    helper = pid;
    return true;
}

/* ---- the locker's side ---- */

typedef struct {
    void (*done)(bool ok, const char *message, gpointer data);
    gpointer data;
} Pending;

static void helper_gone(void) {
    if (helper > 0) {
        kill(helper, SIGKILL);
        waitpid(helper, NULL, 0);
    }
    helper = -1;
    /* Start a new helper for the next attempt. fork() here is safe enough: the child only runs PAM. */
    if (!fg_auth_spawn()) g_warning("Could not restart the password checker");
}

static gboolean answered(gint fd, GIOCondition condition, gpointer data) {
    (void)condition;
    Pending *pending = data;
    char ok = 0, said[256] = {0};
    unsigned char said_length = 0;
    bool read = full_read(fd, &ok, 1) && full_read(fd, &said_length, 1) && full_read(fd, said, said_length);
    if (!read) helper_gone();
    pending->done(read && ok == 1, read ? said : NULL, pending->data);
    g_free(pending);
    return G_SOURCE_REMOVE;
}

static gboolean refuse_later(gpointer data) {
    Pending *pending = data;
    pending->done(false, NULL, pending->data);
    g_free(pending);
    return G_SOURCE_REMOVE;
}

void fg_auth_check(const char *password, size_t length, void (*done)(bool ok, const char *message, gpointer data),
                   gpointer data) {
    Pending *pending = g_new0(Pending, 1);
    pending->done = done;
    pending->data = data;
    uint32_t size = (uint32_t)MIN(length, (size_t)MAX_PASSWORD);
    if (to_helper < 0 || !full_write(to_helper, &size, sizeof(size)) || !full_write(to_helper, password, size)) {
        helper_gone();
        g_timeout_add(500, refuse_later, pending);
        return;
    }
    g_unix_fd_add(from_helper, G_IO_IN | G_IO_HUP | G_IO_ERR, answered, pending);
}
