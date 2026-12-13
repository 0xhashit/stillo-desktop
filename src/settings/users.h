/* Settings > Users: shared between the page (users.c) and its picture editor (users-picture.c). */
#ifndef STILLO_SETTINGS_USERS_H
#define STILLO_SETTINGS_USERS_H
#include <gtk/gtk.h>

/* A round picture of a person: their AccountsService picture, else their initials on a grey gradient. */
GtkWidget *fg_avatar_new(int size);
void fg_avatar_set(GtkWidget *avatar, const char *icon_file, const char *real_name);
void fg_avatar_set_pixbuf(GtkWidget *avatar, GdkPixbuf *picture, const char *real_name);

/* The picture chooser: suggestions, a file to move and scale, or a photo from the camera. done() gets a square
 * picture to save, or NULL with remove set when the person removed their picture. Nothing is done on Cancel. */
typedef void (*FgPictureDone)(GdkPixbuf *picture, gboolean remove, gpointer data);
void fg_picture_dialog(GtkWindow *parent, const char *real_name, const char *icon_file, FgPictureDone done,
                       gpointer data, GDestroyNotify destroy);

/* Initials, such as "ME" for Mathias Enzensberger. */
char *fg_initials(const char *real_name);
#endif
