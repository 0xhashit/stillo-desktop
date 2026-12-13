#include <glib.h>

void fg_plugins_init(void);
int main(void) {
    fg_plugins_init();
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    g_main_loop_run(loop);
    g_main_loop_unref(loop);
    return 0;
}
