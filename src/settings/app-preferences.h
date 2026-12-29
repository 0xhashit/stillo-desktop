#pragma once
#include "settings.h"

/* Each binary links only its own Settings page and these window helpers. */
gboolean fg_stillo_session(void);
char **fg_host_environment(void);
GSettings *fg_app_settings(const char *id);
void fg_open_preferences(GtkWindow *parent, Page page, const char *slug, const char *title,
                         void (*build)(GtkWidget *body));
void fg_mail_add_account(void);
