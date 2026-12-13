/* stillo-choose: a small dmenu-compatible picker.
 * Reads one choice per line on stdin, shows them in a dialog and prints the chosen line.
 * Dunst uses it for notification actions and xdg-desktop-portal-wlr for choosing a screen to share.
 * Exits 1 without output when the person cancels. */
#include <gtk/gtk.h>
#include <stdio.h>
#include <string.h>

static const char *prompt = "Choose";
static const char *message;
static gboolean outputs;

static GOptionEntry entries[] = {
    {"prompt", 'p', 0, G_OPTION_ARG_STRING, &prompt, "Window title", "TEXT"},
    {"message", 'm', 0, G_OPTION_ARG_STRING, &message, "Explanation shown above the choices", "TEXT"},
    {"outputs", 0, 0, G_OPTION_ARG_NONE, &outputs, "Choices are display connectors; describe them", NULL},
    {NULL, 0, 0, 0, NULL, NULL, NULL},
};

/* Labels a connector such as "Virtual-1" with its size when GDK names monitors by connector (X11). */
static char *describe_output(const char *name, int index) {
    GdkDisplay *display = gdk_display_get_default();
    int count = display ? gdk_display_get_n_monitors(display) : 0;
    for (int i = 0; i < count; ++i) {
        GdkMonitor *m = gdk_display_get_monitor(display, i);
        if (g_strcmp0(gdk_monitor_get_model(m), name) != 0) continue;
        GdkRectangle r;
        gdk_monitor_get_geometry(m, &r);
        return g_strdup_printf("Screen %d: %s (%d \u00d7 %d)", index + 1, name, r.width, r.height);
    }
    return g_strdup_printf("Screen %d: %s", index + 1, name);
}

static void activated(GtkListBox *box, GtkListBoxRow *row, gpointer dialog) {
    (void)box;
    (void)row;
    gtk_dialog_response(GTK_DIALOG(dialog), GTK_RESPONSE_ACCEPT);
}

int main(int argc, char **argv) {
    GError *error = NULL;
    if (!gtk_init_with_args(&argc, &argv, "- choose one line from standard input", entries, NULL, &error)) {
        fprintf(stderr, "stillo-choose: %s\n", error ? error->message : "cannot open the display");
        g_clear_error(&error);
        return 2;
    }
    GPtrArray *choices = g_ptr_array_new_with_free_func(g_free);
    char line[4096];
    while (fgets(line, sizeof line, stdin)) {
        line[strcspn(line, "\n")] = '\0';
        if (*line) g_ptr_array_add(choices, g_strdup(line));
    }
    if (choices->len == 0) return 1;

    GtkWidget *dialog = gtk_dialog_new_with_buttons(prompt, NULL, GTK_DIALOG_MODAL,
        "_Cancel", GTK_RESPONSE_CANCEL, outputs ? "_Share" : "_Choose", GTK_RESPONSE_ACCEPT, NULL);
    gtk_window_set_keep_above(GTK_WINDOW(dialog), TRUE);
    gtk_window_set_position(GTK_WINDOW(dialog), GTK_WIN_POS_CENTER);
    gtk_window_set_default_size(GTK_WINDOW(dialog), 380, -1);
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_ACCEPT);
    GtkWidget *area = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
    gtk_container_set_border_width(GTK_CONTAINER(area), 14);
    gtk_box_set_spacing(GTK_BOX(area), 10);
    if (!message && outputs) message = "An app wants to record a screen. Choose the screen it may see.";
    if (message) {
        GtkWidget *label = gtk_label_new(message);
        gtk_label_set_xalign(GTK_LABEL(label), 0);
        gtk_label_set_line_wrap(GTK_LABEL(label), TRUE);
        gtk_label_set_max_width_chars(GTK_LABEL(label), 48);
        gtk_container_add(GTK_CONTAINER(area), label);
    }
    GtkWidget *list = gtk_list_box_new();
    gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(list), FALSE);
    atk_object_set_name(gtk_widget_get_accessible(list), prompt);
    for (guint i = 0; i < choices->len; ++i) {
        const char *choice = choices->pdata[i];
        char *text = outputs ? describe_output(choice, (int)i) : g_strdup(choice);
        GtkWidget *label = gtk_label_new(text);
        gtk_label_set_xalign(GTK_LABEL(label), 0);
        g_object_set(label, "margin", 8, NULL);
        GtkWidget *row = gtk_list_box_row_new();
        gtk_container_add(GTK_CONTAINER(row), label);
        atk_object_set_name(gtk_widget_get_accessible(row), text);
        gtk_container_add(GTK_CONTAINER(list), row);
        g_free(text);
    }
    GtkWidget *frame = gtk_frame_new(NULL);
    gtk_container_add(GTK_CONTAINER(frame), list);
    gtk_container_add(GTK_CONTAINER(area), frame);
    gtk_list_box_select_row(GTK_LIST_BOX(list), gtk_list_box_get_row_at_index(GTK_LIST_BOX(list), 0));
    g_signal_connect(list, "row-activated", G_CALLBACK(activated), dialog);
    gtk_widget_show_all(dialog);
    gtk_widget_grab_focus(GTK_WIDGET(gtk_list_box_get_row_at_index(GTK_LIST_BOX(list), 0)));

    int status = 1;
    if (gtk_dialog_run(GTK_DIALOG(dialog)) == GTK_RESPONSE_ACCEPT) {
        GtkListBoxRow *row = gtk_list_box_get_selected_row(GTK_LIST_BOX(list));
        if (row) {
            printf("%s\n", (const char *)choices->pdata[gtk_list_box_row_get_index(row)]);
            fflush(stdout);
            status = 0;
        }
    }
    gtk_widget_destroy(dialog);
    g_ptr_array_unref(choices);
    return status;
}
