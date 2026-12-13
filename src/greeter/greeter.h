/* stillo-greeter: Stillo's login screen, a greetd greeter. It runs unprivileged inside
 * stillo-greeter-compositor and never decides who may log in: greetd and PAM do (docs/GREETER_SECURITY.md).
 *
 * main.c     windows (one per display), the login card, power, accessibility and keyboard layout menus
 * greetd.c   the greetd IPC client; secrets go through locked memory and are wiped after sending
 * users.c    who can log in (AccountsService, else /etc/passwd) and their pictures
 * sessions.c installed Wayland and X11 sessions */
#ifndef STILLO_GREETER_H
#define STILLO_GREETER_H

#include <gtk/gtk.h>
#include <sys/types.h>

typedef struct {
    char *name;      /* login name */
    char *real_name; /* display name, never empty */
    char *icon;      /* picture file, or NULL */
    char *session;   /* AccountsService's last session id, or NULL */
    uid_t uid;
} FgUser;

typedef struct {
    char *id;            /* desktop file name without .desktop */
    char *name;          /* shown in the menu */
    char *exec;          /* Exec line */
    char *desktop_names; /* XDG_CURRENT_DESKTOP value, or NULL */
    gboolean x11;
} FgSession;

/* ---- users.c ---- */
/* Users who can log in, sorted by display name; hidden lists login names to leave out. */
GPtrArray *fg_users_load(char **hidden);
void fg_user_free(FgUser *user);

/* ---- sessions.c ---- */
/* Installed sessions, Stillo's first. X11 sessions only when Xorg can be started (xinit). */
GPtrArray *fg_sessions_load(void);
FgSession *fg_sessions_find(GPtrArray *sessions, const char *id);

/* ---- greetd.c ---- */
typedef enum {
    FG_GREETD_SUCCESS,
    FG_GREETD_ERROR,        /* error_type is "auth_error" or "error" */
    FG_GREETD_AUTH_MESSAGE, /* message_type is "visible", "secret", "info" or "error" */
    FG_GREETD_BROKEN,       /* the connection failed or the reply made no sense */
} FgGreetdKind;

typedef struct {
    FgGreetdKind kind;
    char *error_type, *description;
    char *message_type, *message;
} FgGreetdReply;

typedef void (*FgGreetdDone)(const FgGreetdReply *reply, gpointer data);

/* Connect to $GREETD_SOCK. FALSE when it is not set or cannot be reached. */
gboolean fg_greetd_connect(GError **error);
gboolean fg_greetd_busy(void);
void fg_greetd_create_session(const char *username, FgGreetdDone done, gpointer data);
/* Answer a prompt. response may be NULL (for info and error messages). It is copied into locked memory,
 * sent and wiped; the caller wipes its own copy. */
void fg_greetd_respond(const char *response, FgGreetdDone done, gpointer data);
void fg_greetd_start_session(char **command, char **environment, FgGreetdDone done, gpointer data);
void fg_greetd_cancel(FgGreetdDone done, gpointer data);

#endif
