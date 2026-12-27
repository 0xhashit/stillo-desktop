#include "settings.h"
#include "editor.h"
#include <gio/gdesktopappinfo.h>
#include <string.h>
#include <sys/utsname.h>

#ifndef STILLO_SETTINGS_DATA
#define STILLO_SETTINGS_DATA "/usr/share/stillo"
#endif

GtkWindow *fg_settings_window;
Page fg_settings_page;
static GtkWidget *contents, *list, *search;
static GtkWidget *page_rows[PAGE_COUNT]; /* sidebar rows by page; the sidebar shows them in sections */
static GSettings *interface, *desktop;
static guint pending_refresh;

typedef struct {
    const char *id, *title, *icon, *keywords;
} Category;
/* The colour of each page's sidebar tile, as System Settings on macOS colours its panes. */
static const char *const tile_colors[PAGE_COUNT] = {
    [APPEARANCE] = "graphite", [DISPLAYS] = "blue",        [SOUND] = "pink",       [NETWORK] = "blue",
    [WIFI] = "blue",           [VPN] = "indigo",           [BLUETOOTH] = "blue",   [PHONE] = "green",   [POWER] = "green",   [DRIVERS] = "teal",
    [NOTIFICATIONS] = "red",   [LOCK_SCREEN] = "graphite",   [LOGIN_SCREEN] = "blue",   [MULTITASKING] = "indigo",  [DOCK] = "graphite", [WIDGETS] = "blue",    [KEYBOARD] = "gray", [TRACKPAD] = "gray",
    [ACCESSIBILITY] = "blue",  [CLIPBOARD] = "orange",     [TERMINAL] = "graphite", [NOTES] = "blue", [MAIL] = "blue",     [SEARCH] = "gray",      [PLUGINS] = "green",
    [DEFAULT_APPS] = "purple", [APPS] = "teal",            [USERS] = "blue", [ACCOUNTS] = "orange",  [AGENT] = "blue", [BACKUP] = "blue", [SOFTWARE_UPDATE] = "blue", [SYSTEM] = "gray"};
static const Category categories[] = {
    [APPEARANCE] = {"appearance", "Appearance", "preferences-desktop-appearance-symbolic",
                    "theme dark light fonts text animations background wallpaper picture desktop color"},
    [DISPLAYS] = {"displays", "Displays", "video-display-symbolic",
                  "monitor screen rotation resolution scale refresh mirror arrangement night light HiDPI"},
    [SOUND] = {"sound", "Sound", "audio-volume-high-symbolic", "audio volume microphone speakers headphones"},
    [NETWORK] = {"network", "Network", "network-wired-symbolic", "ethernet connections IP wired internet"},
    [WIFI] = {"wifi", "Wi-Fi", "network-wireless-symbolic", "wifi wireless SSID internet"},
    [VPN] = {"vpn", "VPN", "network-vpn-symbolic", "private network WireGuard OpenVPN"},
    [BLUETOOTH] = {"bluetooth", "Bluetooth", "bluetooth-active-symbolic", "pair devices headphones radio battery"},
    [PHONE] = {"phone", "Phone", "phone-symbolic",
               "Android iPhone KDE Connect Valent pair notifications clipboard sync send files battery ring find my phone"},
    [POWER] = {"power", "Power", "battery-full-charged-symbolic",
               "energy battery percentage top bar low battery warning notification health capacity condition charge cycles "
               "charging time remaining power mode performance balanced power saver adapter laptop"},
    [DRIVERS] = {"drivers", "Drivers", "application-x-firmware-symbolic",
                 "hardware detection graphics card GPU NVIDIA AMD Intel proprietary open source Nouveau NVK Mesa mhwd "
                 "firmware microcode Wi-Fi Broadcom Bluetooth fingerprint virtual machine guest kernel modules devices"},
    [NOTIFICATIONS] = {"notifications", "Notifications", "preferences-system-notifications-symbolic",
                       "alerts pop-ups do not disturb history privacy actions dunst"},
    [LOCK_SCREEN] = {"lock-screen", "Lock Screen", "system-lock-screen-symbolic",
                     "lock password media controls notifications privacy suspend sleep clock display monitor screen off blank power"},
    [LOGIN_SCREEN] = {"login-screen", "Login Screen", "system-users-symbolic",
                      "greeter greetd display manager GDM sign in log in startup users automatic autologin session background"},
    [MULTITASKING] = {"multitasking", "Multitasking", "view-grid-symbolic",
                      "windows drag snapping tiling corners edges zones thirds halves quarters maximize workspaces seam preview "
                      "alt tab switcher switch windows apps previews icons recent order minimized profiles grouping"},
    [DOCK] = {"dock", "Dock & Top Bar", "user-bookmarks-symbolic",
              "dock pinned favorites apps taskbar panel tray status icons auto-hide smart hide visibility magnification magnify position groups group divider separator bounce hop launch animation background transparent opacity"},
    [WIDGETS] = {"widgets", "Widgets", "stillo-widgets-symbolic",
                 "widgets desktop plugins resource monitor weather news CPU memory glass arrange corner size small medium large"},
    [KEYBOARD] = {"keyboard", "Keyboard", "input-keyboard-symbolic",
                  "shortcuts keys bindings hotkeys lock overview terminal snap thirds workspaces rebind layout repeat typing "
                  "Mac Apple Command Option Super Alt Windows key swap modifier app shortcuts global push to talk Discord "
                  "every app background"},
    [TRACKPAD] = {"trackpad", "Trackpad & Mouse", "input-touchpad-symbolic",
                  "touchpad mouse gestures swipe fingers three four overview workspaces tap click natural scrolling "
                  "pointer tracking speed acceleration typing"},
    [ACCESSIBILITY] = {"accessibility", "Accessibility", "preferences-desktop-accessibility-symbolic",
                       "a11y high contrast large text larger font screen reader orca motion opaque lock suspend"},
    [CLIPBOARD] = {"clipboard", "Clipboard", "edit-paste-symbolic", "terminal paste history GPaste CopyQ selection hidden characters invisible zero-width watermark unicode tags spaces lookalike AI clean"},
    [TERMINAL] = {"terminal", "Terminal", "utilities-terminal-symbolic",
                  "console shell command line tabs splits panes theme colors font cursor opacity status bar layouts session shortcuts leader tmux"},
    [NOTES] = {"notes", "Notes", "document-edit-symbolic",
               "notes quick note widget Super+N dictation voice Vosk agent summarize summary action items rewrite "
               "proofread translate title markdown folder text size notion sync transcribe transcript call calls meeting microphone to-do todo list checklist tasks checked whisper punctuation capitals"},
    [MAIL] = {"mail", "Mail", "mail-unread-symbolic",
              "email e-mail account inbox Gmail iCloud Yahoo GMX WEB.DE Proton AOL Zoho Fastmail QQ NetEase IMAP SMTP app password "
              "signature undo send notifications tracking pictures privacy blocked senders OpenPGP S/MIME encrypt sign spelling"},
    [SEARCH] = {"search", "Search", "system-search-symbolic",
                "applications files folders documents overview"},
    [PLUGINS] = {"plugins", "Plugins", "application-x-addon-symbolic",
                 "extensions resource monitor CPU memory network"},
    [DEFAULT_APPS] = {"default-apps", "Default Apps", "preferences-desktop-default-applications-symbolic",
                      "applications browser web mail email files folders terminal text editor images photos video movies music audio PDF file types associations open with MIME"},
    [APPS] = {"apps", "Apps", "view-app-grid-symbolic",
              "applications profiles details instances isolation accounts command desktop entry"},
    [USERS] = {"users", "Users", "avatar-default-symbolic",
               "user people person profile picture photo avatar camera full name password change administrator admin "
               "standard account type automatic login autologin add remove delete family"},
    [ACCOUNTS] = {"accounts", "Accounts", "goa-panel-symbolic",
                  "GitHub git gh sign in login user name email SSH key credentials switch online accounts Google Microsoft 365 Outlook calendar events reminders sync"},
    [AGENT] = {"agent", "Agent", "stillo-agent-symbolic",
               "AI assistant chat Claude ChatGPT OpenAI Codex Venice Subquadratic SubQ OpenRouter Ollama model provider "
               "API key sign in double shift voice dictation Vosk virtual machine VM FlintVM browser computer use "
               "commands allowlist whitelist access rules websites screenshot sub-agents projects"},
    [BACKUP] = {"backup", "Backup", "drive-harddisk-symbolic",
                "backups restore Time Machine restic encrypt encryption password compression disk external drive schedule "
                "hourly daily weekly folders skip exclude restore points snapshots Btrfs rollback roll back undo update"},
    [SOFTWARE_UPDATE] = {"software-update", "Software Update", "software-update-available-symbolic",
                         "updates upgrade pacman packages security automatic kernel LTS long-term support restart reboot "
                         "kexec AUR yay Flatpak Arch news"},
    [SYSTEM] = {"system", "System", "computer-symbolic", "about operating system kernel hostname computer name hardware restore session restart log out"}};

static GtkWidget *label(const char *text, const char *style) {
    GtkWidget *w = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(w), 0);
    gtk_label_set_line_wrap(GTK_LABEL(w), TRUE);
    if (style)
        gtk_style_context_add_class(gtk_widget_get_style_context(w), style);
    return w;
}

/* ---- Search index: every row of every page, gathered by building the pages off screen once. ---- */
typedef struct {
    Page page;
    char *group, *title, *detail, *sub; /* sub: the page's own subpage that shows the row, or NULL */
    GPtrArray *keys;                    /* a shortcut row's key combinations (Combo), or NULL */
} Entry;
static GPtrArray *search_index; /* of Entry */
static int indexing = -1;       /* the page being indexed, or -1 */
static const char *current_group;
static char *current_sub;                           /* the subpage being indexed, see fg_index_sub */
static void (*sub_openers[PAGE_COUNT])(const char *); /* pages with subpages open one by name */
static GtkWidget *page_title;                        /* the title of the page shown */
static void (*detail_back)(void);                    /* how the page shown returns from a subpage */
static void (*leave_hooks[8])(void);                 /* run once when another page is chosen */
static gboolean showing_results;
static GtkWidget *scroller;

static void entry_free(gpointer data) {
    Entry *e = data;
    g_free(e->group);
    g_free(e->title);
    g_free(e->detail);
    g_free(e->sub);
    if (e->keys) g_ptr_array_unref(e->keys);
    g_free(e);
}

GtkWidget *fg_group(GtkWidget *body, const char *title) {
    current_group = title;
    GtkWidget *section = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    gtk_box_pack_start(GTK_BOX(body), section, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(section), label(title, "fg-group-title"), FALSE, FALSE, 0);
    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(card), "fg-card");
    gtk_box_pack_start(GTK_BOX(section), card, FALSE, FALSE, 0);
    return card;
}

static void index_row(const char *title, const char *detail) {
    if (indexing < 0 || !title)
        return;
    Entry *e = g_new0(Entry, 1);
    e->page = (Page)indexing;
    e->group = g_strdup(current_group);
    e->title = g_strdup(title);
    e->detail = g_strdup(detail);
    e->sub = g_strdup(current_sub);
    g_ptr_array_add(search_index, e);
}

gboolean fg_indexing(void) {
    return indexing >= 0;
}

/* ---- Key combinations: a shortcut is found by typing its keys ("ctrl w", "alt+x", "cmd n") or pressing them. */
typedef struct {
    GdkModifierType mods; /* Ctrl, Alt, Shift and Super only */
    char key[32];         /* the key's lower-case name as GDK spells it (w, tab, left, f5), or "" for any */
} Combo;
#define COMBO_MODS (GDK_CONTROL_MASK | GDK_MOD1_MASK | GDK_SHIFT_MASK | GDK_SUPER_MASK)

static const struct {
    const char *name;
    GdkModifierType mod;
} modifier_names[] = {
    {"ctrl", GDK_CONTROL_MASK}, {"control", GDK_CONTROL_MASK}, {"ctl", GDK_CONTROL_MASK}, {"strg", GDK_CONTROL_MASK},
    {"^", GDK_CONTROL_MASK}, {"⌃", GDK_CONTROL_MASK}, {"alt", GDK_MOD1_MASK}, {"option", GDK_MOD1_MASK},
    {"opt", GDK_MOD1_MASK}, {"⌥", GDK_MOD1_MASK}, {"altgr", GDK_MOD1_MASK}, {"shift", GDK_SHIFT_MASK},
    {"umschalt", GDK_SHIFT_MASK}, {"⇧", GDK_SHIFT_MASK}, {"super", GDK_SUPER_MASK}, {"cmd", GDK_SUPER_MASK},
    {"command", GDK_SUPER_MASK}, {"⌘", GDK_SUPER_MASK}, {"win", GDK_SUPER_MASK}, {"windows", GDK_SUPER_MASK},
    {"meta", GDK_SUPER_MASK}, {"logo", GDK_SUPER_MASK}, {"mod4", GDK_SUPER_MASK}, {"flag", GDK_SUPER_MASK},
};

static const struct {
    const char *typed, *name;
} key_aliases[] = {
    {"esc", "escape"},     {"enter", "return"},   {"ret", "return"},      {"del", "delete"},     {"ins", "insert"},
    {"bksp", "backspace"}, {"spacebar", "space"}, {"pgup", "page_up"},    {"pageup", "page_up"}, {"pgdn", "page_down"},
    {"pagedown", "page_down"}, {"prtsc", "print"}, {"printscreen", "print"}, {"prt", "print"},  {"←", "left"},
    {"→", "right"},        {"↑", "up"},           {"↓", "down"},          {"+", "plus"},         {"-", "minus"},
    {",", "comma"},        {".", "period"},       {"/", "slash"},         {"=", "equal"},        {"`", "grave"},
};

/* Small typos in a modifier's name still count ("contrl", "sueper"): one letter added, missing or changed. */
static gboolean near(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    if (la < 4 || lb < 4 || (la > lb ? la - lb : lb - la) > 1) return FALSE;
    size_t i = 0, j = 0;
    int edits = 0;
    while (i < la && j < lb) {
        if (a[i] == b[j]) { i++, j++; continue; }
        if (++edits > 1) return FALSE;
        if (la > lb) i++;
        else if (lb > la) j++;
        else i++, j++;
    }
    return edits + (int)(la - i) + (int)(lb - j) <= 1;
}

static GdkModifierType modifier_of(const char *word) {
    for (guint i = 0; i < G_N_ELEMENTS(modifier_names); i++)
        if (g_str_equal(word, modifier_names[i].name)) return modifier_names[i].mod;
    for (guint i = 0; i < G_N_ELEMENTS(modifier_names); i++)
        if (near(word, modifier_names[i].name)) return modifier_names[i].mod;
    return 0;
}

static void key_name(const char *typed, char *out, size_t size) {
    for (guint i = 0; i < G_N_ELEMENTS(key_aliases); i++)
        if (g_str_equal(typed, key_aliases[i].typed)) { g_strlcpy(out, key_aliases[i].name, size); return; }
    guint keyval = gdk_keyval_from_name(typed);
    if (keyval == GDK_KEY_VoidSymbol) {
        /* GDK spells some names in mixed case (Page_Up, BackSpace). */
        g_autofree char *upper = g_strdup(typed);
        upper[0] = g_ascii_toupper(upper[0]);
        keyval = gdk_keyval_from_name(upper);
    }
    if (keyval == GDK_KEY_VoidSymbol && g_utf8_strlen(typed, -1) == 1) keyval = gdk_unicode_to_keyval(g_utf8_get_char(typed));
    const char *name = keyval != GDK_KEY_VoidSymbol ? gdk_keyval_name(gdk_keyval_to_lower(keyval)) : NULL;
    g_strlcpy(out, name ? name : typed, size);
    for (char *c = out; *c; c++) *c = g_ascii_tolower(*c);
}

/* "ctrl w", "Ctrl+W", "w ctrl", "contrl-w", "⌘N": TRUE when the query names at least one modifier, and at most
 * one other key. */
static gboolean combo_query(const char *query, Combo *out) {
    memset(out, 0, sizeof *out);
    g_autofree char *lower = g_utf8_strdown(query, -1);
    GString *spaced = g_string_new(NULL);
    /* The symbols ⌘⌥⇧⌃ may be written right before the key, without a space. */
    for (const char *c = lower; *c; c = g_utf8_next_char(c)) {
        gunichar u = g_utf8_get_char(c);
        gboolean symbol = u == 0x2318 || u == 0x2325 || u == 0x21e7 || u == 0x2303;
        if (symbol) g_string_append_c(spaced, ' ');
        g_string_append_unichar(spaced, u);
        if (symbol) g_string_append_c(spaced, ' ');
    }
    g_autofree char *text = g_string_free(spaced, FALSE);
    /* "+" and "-" separate keys, except when they are the key itself ("ctrl +", "ctrl+-"). */
    g_auto(GStrv) words = g_strsplit_set(text, " \t,", -1);
    GPtrArray *tokens = g_ptr_array_new_with_free_func(g_free);
    for (int i = 0; words[i]; i++) {
        const char *w = words[i];
        if (!*w) continue;
        if (g_str_equal(w, "+") || g_str_equal(w, "-")) { g_ptr_array_add(tokens, g_strdup(w)); continue; }
        g_auto(GStrv) parts = g_strsplit_set(w, "+-", -1);
        int n = g_strv_length(parts);
        for (int j = 0; j < n; j++) {
            if (*parts[j]) g_ptr_array_add(tokens, g_strdup(parts[j]));
            else if (j == n - 1 && n > 1) g_ptr_array_add(tokens, g_strdup(w[strlen(w) - 1] == '+' ? "+" : "-"));
        }
    }
    gboolean ok = TRUE;
    const char *key = NULL;
    for (guint i = 0; i < tokens->len; i++) {
        const char *t = tokens->pdata[i];
        GdkModifierType mod = modifier_of(t);
        if (mod) out->mods |= mod;
        else if (!key) key = t;
        else ok = FALSE;
    }
    if (ok && key) key_name(key, out->key, sizeof out->key);
    g_ptr_array_unref(tokens);
    return ok && out->mods;
}

static gboolean combo_of(const char *accelerator, Combo *out) {
    guint key = 0;
    GdkModifierType mods = 0;
    memset(out, 0, sizeof *out);
    if (g_str_equal(accelerator, "Super_L")) { /* the overview: Super on its own */
        out->mods = GDK_SUPER_MASK;
        return TRUE;
    }
    gtk_accelerator_parse(accelerator, &key, &mods);
    if (!key) return FALSE;
    out->mods = mods & COMBO_MODS;
    const char *name = gdk_keyval_name(gdk_keyval_to_lower(key));
    g_strlcpy(out->key, name ? name : "", sizeof out->key);
    for (char *c = out->key; *c; c++) *c = g_ascii_tolower(*c);
    return TRUE;
}

static gboolean combo_matches(const Combo *query, const Combo *have) {
    if (!*query->key) return (have->mods & query->mods) == query->mods; /* "ctrl alt": everything with both */
    if (have->mods != query->mods) return FALSE;
    if (g_str_equal(query->key, have->key)) return TRUE;
    /* Keypad and top-row digits, and "1" for a key GDK calls "exclam" under Shift, count as the same key. */
    return g_str_has_prefix(have->key, "kp_") && g_str_equal(have->key + 3, query->key);
}

void fg_index_keys(const char *const *accelerators) {
    if (indexing < 0 || !search_index->len || !accelerators) return;
    Entry *e = search_index->pdata[search_index->len - 1];
    for (int i = 0; accelerators[i]; i++) {
        Combo c;
        if (!combo_of(accelerators[i], &c)) continue;
        if (!e->keys) e->keys = g_ptr_array_new_with_free_func(g_free);
        g_ptr_array_add(e->keys, g_memdup2(&c, sizeof c));
    }
}

void fg_index_sub(const char *sub) {
    g_free(current_sub);
    current_sub = g_strdup(sub);
}

void fg_subpages(Page page, void (*open)(const char *sub)) {
    sub_openers[page] = open;
}

void fg_on_leave(void (*hook)(void)) {
    for (guint i = 0; i < G_N_ELEMENTS(leave_hooks); i++) {
        if (leave_hooks[i] == hook)
            return;
        if (!leave_hooks[i]) {
            leave_hooks[i] = hook;
            return;
        }
    }
}

static void leave_page(void) {
    if (detail_back)
        detail_back();
    detail_back = NULL;
    for (guint i = 0; i < G_N_ELEMENTS(leave_hooks); i++) {
        void (*hook)(void) = leave_hooks[i];
        leave_hooks[i] = NULL;
        if (hook)
            hook();
    }
}

/* ---- Rows that lead with an icon tile, as the Sound page's devices do. ---- */

GtkWidget *fg_tile(const char *icon, const char *tint) {
    GtkWidget *tile = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    GtkStyleContext *style = gtk_widget_get_style_context(tile);
    gtk_style_context_add_class(style, "fg-icon-tile");
    if (tint && g_str_equal(tint, "active"))
        gtk_style_context_add_class(style, "fg-active");
    else if (tint) {
        g_autofree char *name = g_strdup_printf("fg-tint-%s", tint);
        gtk_style_context_add_class(style, name);
        gtk_style_context_add_class(style, "fg-tinted");
    }
    gtk_widget_set_valign(tile, GTK_ALIGN_CENTER);
    GtkWidget *image = gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_BUTTON);
    gtk_image_set_pixel_size(GTK_IMAGE(image), 18);
    gtk_box_pack_start(GTK_BOX(tile), image, TRUE, TRUE, 0);
    return tile;
}

GtkWidget *fg_icon_row(GtkWidget *group, GtkWidget *tile, const char *title, const char *detail,
                       GtkWidget *trailing, gboolean clickable) {
    index_row(title, detail);
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    if (tile)
        gtk_box_pack_start(GTK_BOX(line), tile, FALSE, FALSE, 0);
    GtkWidget *labels = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_valign(labels, GTK_ALIGN_CENTER);
    GtkWidget *name = label(title, NULL);
    gtk_label_set_line_wrap(GTK_LABEL(name), FALSE);
    gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(labels), name, FALSE, FALSE, 0);
    if (detail && *detail)
        gtk_box_pack_start(GTK_BOX(labels), label(detail, "fg-detail"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(line), labels, TRUE, TRUE, 0);
    GtkWidget *main = line, *row;
    if (clickable) {
        main = gtk_button_new();
        gtk_button_set_relief(GTK_BUTTON(main), GTK_RELIEF_NONE);
        gtk_style_context_add_class(gtk_widget_get_style_context(main), "fg-choice");
        gtk_container_add(GTK_CONTAINER(main), line);
        g_autofree char *spoken = detail && *detail ? g_strdup_printf("%s, %s", title, detail) : g_strdup(title);
        atk_object_set_name(gtk_widget_get_accessible(main), spoken);
    } else {
        gtk_style_context_add_class(gtk_widget_get_style_context(line), "fg-row");
    }
    if (trailing) {
        gtk_widget_set_valign(trailing, GTK_ALIGN_CENTER);
        if (clickable) {
            row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
            gtk_style_context_add_class(gtk_widget_get_style_context(row), "fg-icon-row");
            gtk_box_pack_start(GTK_BOX(row), main, TRUE, TRUE, 0);
            gtk_widget_set_margin_end(trailing, 15);
            gtk_widget_set_margin_start(trailing, 6);
            gtk_box_pack_end(GTK_BOX(row), trailing, FALSE, FALSE, 0);
        } else {
            gtk_box_pack_end(GTK_BOX(line), trailing, FALSE, FALSE, 0);
            row = line;
        }
    } else {
        row = main;
    }
    g_object_set_data_full(G_OBJECT(row), "fg-title", g_strdup(title), g_free);
    if (trailing)
        g_object_set_data(G_OBJECT(row), "fg-control", trailing);
    fg_card_add(group, row);
    return main;
}

GtkWidget *fg_chevron(void) {
    GtkWidget *w = gtk_image_new_from_icon_name("go-next-symbolic", GTK_ICON_SIZE_MENU);
    gtk_style_context_add_class(gtk_widget_get_style_context(w), "fg-chevron");
    return w;
}

GtkWidget *fg_check(gboolean shown) {
    GtkWidget *w = gtk_image_new_from_icon_name("object-select-symbolic", GTK_ICON_SIZE_MENU);
    gtk_style_context_add_class(gtk_widget_get_style_context(w), "fg-check");
    gtk_widget_set_opacity(w, shown ? 1 : 0);
    return w;
}

static void go_back(GtkButton *button, gpointer data) {
    (void)button;
    (void)data;
    if (detail_back)
        detail_back();
    detail_back = NULL;
    fg_rebuild();
    gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroller)), 0);
}

/* A subpage of the page shown, such as one network's details: its title replaces the page's, under a
 * button back to the page. back() forgets the subpage; the page is then built again. */
void fg_detail_header(const char *title, void (*back)(void)) {
    fg_detail_header_from(title, NULL, back);
}

/* The same, for a subpage of a subpage: the button reads "‹ parent" instead of the page's name. */
void fg_detail_header_from(const char *title, const char *parent_title, void (*back)(void)) {
    detail_back = back;
    if (!page_title || indexing >= 0)
        return;
    GtkWidget *button = gtk_button_new();
    gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
    gtk_style_context_add_class(gtk_widget_get_style_context(button), "fg-back");
    GtkWidget *inside = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_box_pack_start(GTK_BOX(inside), gtk_image_new_from_icon_name("go-previous-symbolic", GTK_ICON_SIZE_MENU),
                       FALSE, FALSE, 0);
    const char *parent = parent_title ? parent_title : categories[fg_settings_page].title;
    gtk_box_pack_start(GTK_BOX(inside), gtk_label_new(parent), FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(button), inside);
    gtk_widget_set_halign(button, GTK_ALIGN_START);
    g_autofree char *spoken = g_strdup_printf("Back to %s", parent);
    atk_object_set_name(gtk_widget_get_accessible(button), spoken);
    g_signal_connect(button, "clicked", G_CALLBACK(go_back), NULL);
    gtk_label_set_text(GTK_LABEL(page_title), title);
    GtkWidget *holder = gtk_widget_get_parent(page_title);
    gtk_box_pack_start(GTK_BOX(holder), button, FALSE, FALSE, 0);
    gtk_box_reorder_child(GTK_BOX(holder), button, 0);
    gtk_widget_set_margin_bottom(button, -12);
}

void fg_row(GtkWidget *group, const char *title, const char *detail, GtkWidget *control) {
    index_row(title, detail);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_style_context_add_class(gtk_widget_get_style_context(row), "fg-row");
    g_object_set_data_full(G_OBJECT(row), "fg-title", g_strdup(title), g_free);
    GtkWidget *labels = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    gtk_widget_set_valign(labels, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(labels), label(title, NULL), FALSE, FALSE, 0);
    if (detail)
        gtk_box_pack_start(GTK_BOX(labels), label(detail, "fg-detail"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), labels, TRUE, TRUE, 0);
    if (control) {
        gtk_widget_set_valign(control, GTK_ALIGN_CENTER);
        /* A labelled button keeps its verb and gains the row's subject ("Forget StilloLab"). */
        const char *verb = GTK_IS_BUTTON(control) && !GTK_IS_TOGGLE_BUTTON(control)
                               ? gtk_button_get_label(GTK_BUTTON(control)) : NULL;
        g_autofree char *name = verb && *verb ? g_strdup_printf("%s %s", verb, title) : g_strdup(title);
        atk_object_set_name(gtk_widget_get_accessible(control), name);
        g_object_set_data(G_OBJECT(row), "fg-control", control);
        gtk_box_pack_end(GTK_BOX(row), control, FALSE, FALSE, 0);
    }
    fg_card_add(group, row);
}

/* Adds a row of any kind to a card, below a separator when it is not the first. */
void fg_card_add(GtkWidget *group, GtkWidget *row) {
    GList *rows = gtk_container_get_children(GTK_CONTAINER(group));
    if (rows)
        gtk_box_pack_start(GTK_BOX(group), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 0);
    g_list_free(rows);
    gtk_box_pack_start(GTK_BOX(group), row, FALSE, FALSE, 0);
}

void fg_error(const char *message) {
    if (!fg_settings_window)
        return;
    GtkWidget *dialog = gtk_message_dialog_new(fg_settings_window, GTK_DIALOG_DESTROY_WITH_PARENT,
                                               GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE, "%s", message);
    g_signal_connect_swapped(dialog, "response", G_CALLBACK(gtk_widget_destroy), dialog);
    gtk_widget_show(dialog);
}

static void launch(GtkButton *button, gpointer data) {
    (void)button;
    char *args[] = {data, NULL};
    GError *error = NULL;
    if (!g_spawn_async(NULL, args, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &error)) {
        fg_error(error->message);
        g_error_free(error);
    }
}

void fg_tool(GtkWidget *group, const char *title, const char *detail, const char *program) {
    char *path = g_find_program_in_path(program);
    if (!path) {
        char *info = g_strdup_printf("%s is unavailable in this session.", program);
        fg_row(group, title, info, NULL);
        g_free(info);
        return;
    }
    GtkWidget *button = gtk_button_new_with_label("Open");
    g_object_set_data_full(G_OBJECT(button), "fg-tool", path, g_free);
    g_signal_connect(button, "clicked", G_CALLBACK(launch), path);
    fg_row(group, title, detail, button);
}

static void style_theme(void) {
    char *scheme = g_settings_get_string(interface, "color-scheme");
    g_object_set(gtk_settings_get_default(), "gtk-application-prefer-dark-theme",
                 !g_str_equal(scheme, "prefer-light"), NULL);
    g_free(scheme);
}

static void scheme_changed(GSettings *s, const char *key, gpointer unused) {
    (void)s;
    (void)key;
    (void)unused;
    style_theme();
}

static void appearance(GtkWidget *body) {
    GtkWidget *card = fg_group(body, "Color");
    if (!interface) {
        fg_row(card, "Desktop preferences unavailable", "Install gsettings-desktop-schemas.", NULL);
        fg_background_section(body, interface, indexing >= 0);
        return;
    }
    GtkWidget *modes = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(modes), "default", "Default");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(modes), "prefer-dark", "Dark");
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(modes), "prefer-light", "Light");
    g_settings_bind(interface, "color-scheme", modes, "active-id", G_SETTINGS_BIND_DEFAULT);
    fg_row(card, "Color scheme", "Applied to Stillo and compatible applications.", modes);
    fg_color_themes(card, desktop, interface);
    fg_background_section(body, interface, indexing >= 0);
    card = fg_group(body, "Text and motion");
    fg_font_rows(card, interface);
    GtkWidget *scale = gtk_spin_button_new_with_range(0.75, 2.50, 0.05);
    gtk_spin_button_set_digits(GTK_SPIN_BUTTON(scale), 2);
    g_settings_bind(interface, "text-scaling-factor", scale, "value", G_SETTINGS_BIND_DEFAULT);
    fg_row(card, "Text scale", "1.00 uses the default text size.", scale);
    GtkWidget *motion = gtk_switch_new();
    g_settings_bind(interface, "enable-animations", motion, "active", G_SETTINGS_BIND_DEFAULT);
    fg_row(card, "Interface animations", "Animate the overview and windows when minimizing or restoring.", motion);
}

static void system_info(GtkWidget *body) {
    GtkWidget *card = fg_group(body, "This computer");
    char *os = g_get_os_info(G_OS_INFO_KEY_PRETTY_NAME);
    fg_row(card, "Operating system", os ? os : "Linux", NULL);
    g_free(os);
    fg_row(card, "Computer name", g_get_host_name(), NULL);
    struct utsname kernel;
    if (uname(&kernel) == 0) {
        fg_row(card, "Kernel", kernel.release, NULL);
        fg_row(card, "Architecture", kernel.machine, NULL);
    }
    const char *session = g_getenv("XDG_SESSION_TYPE");
    fg_row(card, "Session", session ? session : "Unknown", NULL);
    char *processors = g_strdup_printf("%u", g_get_num_processors());
    fg_row(card, "Logical processors", processors, NULL);
    g_free(processors);
    if (desktop) {
        GtkWidget *restore = gtk_switch_new();
        g_settings_bind(desktop, "restore-session", restore, "active", G_SETTINGS_BIND_DEFAULT);
        fg_row(fg_group(body, "Session"), "Restore apps after logging in",
               "Reopen the apps that were open, on the same workspace and monitor.", restore);
    }
}

static void save_folders(const char *add, const char *remove) {
    char **existing = g_settings_get_strv(desktop, "search-folders");
    GPtrArray *updated = g_ptr_array_new_with_free_func(g_free);
    gboolean found = FALSE;
    for (guint i = 0; existing[i]; ++i) {
        if (g_strcmp0(existing[i], remove) == 0)
            continue;
        if (g_strcmp0(existing[i], add) == 0)
            found = TRUE;
        g_ptr_array_add(updated, g_strdup(existing[i]));
    }
    if (add && !found)
        g_ptr_array_add(updated, g_strdup(add));
    g_ptr_array_add(updated, NULL);
    g_settings_set_strv(desktop, "search-folders", (const char *const *)updated->pdata);
    g_ptr_array_unref(updated);
    g_strfreev(existing);
}
static void folder_chosen(GtkDialog *dialog, int response, gpointer unused) {
    (void)unused;
    if (response == GTK_RESPONSE_ACCEPT) {
        char *path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
        if (path)
            save_folders(path, NULL);
        g_free(path);
    }
    gtk_widget_destroy(GTK_WIDGET(dialog));
}
static void add_folder(GtkButton *button, gpointer unused) {
    (void)button;
    (void)unused;
    GtkWidget *dialog = gtk_file_chooser_dialog_new(
        "Add search folder", fg_settings_window, GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER, "_Cancel",
        GTK_RESPONSE_CANCEL, "_Add folder", GTK_RESPONSE_ACCEPT, NULL);
    gtk_file_chooser_set_local_only(GTK_FILE_CHOOSER(dialog), TRUE);
    g_signal_connect(dialog, "response", G_CALLBACK(folder_chosen), NULL);
    gtk_widget_show(dialog);
}
static void remove_folder(GtkButton *button, gpointer unused) {
    (void)unused;
    save_folders(NULL, g_object_get_data(G_OBJECT(button), "search-path"));
}
static void search_settings(GtkWidget *body) {
    GtkWidget *card = fg_group(body, "Overview search");
    fg_row(card, "Installed applications", "Applications are always included.", NULL);
    if (!desktop) {
        fg_row(card, "Stillo preferences are unavailable", NULL, NULL);
        return;
    }
    GtkWidget *enabled = gtk_switch_new();
    g_settings_bind(desktop, "search-files", enabled, "active", G_SETTINGS_BIND_DEFAULT);
    fg_row(card, "Search files", "Include files from your selected folders.", enabled);
    card = fg_group(body, "Search locations");
    char **paths = g_settings_get_strv(desktop, "search-folders");
    if (!paths[0])
        fg_row(card, "Documents", "Used when file search is on and no folders are selected.", NULL);
    for (guint i = 0; paths[i]; ++i) {
        GtkWidget *remove = gtk_button_new_from_icon_name("list-remove-symbolic", GTK_ICON_SIZE_MENU);
        char *base = g_path_get_basename(paths[i]);
        g_object_set_data_full(G_OBJECT(remove), "search-path", g_strdup(paths[i]), g_free);
        g_signal_connect(remove, "clicked", G_CALLBACK(remove_folder), NULL);
        fg_row(card, base, paths[i], remove);
        g_free(base);
        atk_object_set_name(gtk_widget_get_accessible(remove), "Remove folder");
    }
    g_strfreev(paths);
    GtkWidget *add = gtk_button_new_with_label("Add folder");
    g_signal_connect(add, "clicked", G_CALLBACK(add_folder), NULL);
    fg_row(card, "Choose another location", NULL, add);
}
static void keyboard(GtkWidget *body) {
    fg_shortcuts_page(body);
}
static void multitasking(GtkWidget *body) {
    fg_multitasking_page(body, desktop);
}

static void folders_changed(GSettings *s, const char *key, gpointer data) {
    (void)s;
    (void)key;
    (void)data;
    if (fg_settings_page == SEARCH)
        fg_refresh_later();
}

/* Night Light: the shell warms every display through its gamma table; the quick settings panel has the same
 * switch and slider. */
static void night_light(GtkWidget *body, GSettings *settings) {
    if (!settings) return;
    GSettings *desktop = settings;
    g_autoptr(GSettingsSchema) schema = NULL;
    g_object_get(desktop, "settings-schema", &schema, NULL);
    if (!schema || !g_settings_schema_has_key(schema, "night-light-enabled")) return;
    GtkWidget *card = fg_group(body, "Night Light");
    GtkWidget *on = gtk_switch_new();
    g_settings_bind(desktop, "night-light-enabled", on, "active", G_SETTINGS_BIND_DEFAULT);
    fg_row(card, "Night Light", "Warmer colors that are easier on the eyes at night", on);
    GtkWidget *scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 1700, 6500, 100);
    gtk_scale_set_draw_value(GTK_SCALE(scale), FALSE);
    gtk_range_set_inverted(GTK_RANGE(scale), TRUE); /* warmer to the right, as in the panel */
    gtk_widget_set_size_request(scale, 220, -1);
    gtk_scale_add_mark(GTK_SCALE(scale), 6500, GTK_POS_BOTTOM, "Cooler");
    gtk_scale_add_mark(GTK_SCALE(scale), 1700, GTK_POS_BOTTOM, "Warmer");
    g_settings_bind(desktop, "night-light-temperature", gtk_range_get_adjustment(GTK_RANGE(scale)), "value",
                    G_SETTINGS_BIND_DEFAULT);
    atk_object_set_name(gtk_widget_get_accessible(scale), "Night Light color temperature");
    fg_row(card, "Color temperature", "How warm the screen looks while Night Light is on", scale);
}

static void build_page(GtkWidget *contents, Page page) {
    current_group = NULL;
    fg_index_sub(NULL);
    switch (page) {
    case APPEARANCE:
        appearance(contents);
        break;
    case DEFAULT_APPS:
        fg_default_apps_page(contents, indexing >= 0);
        break;
    case APPS:
        fg_apps_page(contents);
        break;
    case CLIPBOARD:
        fg_clipboard_page(contents, desktop);
        break;
    case NOTES:
        fg_notes_page(contents);
        break;
    case MAIL:
        fg_mail_page(contents);
        break;
    case TERMINAL:
        fg_terminal_page(contents);
        break;
    case SEARCH:
        search_settings(contents);
        break;
    case PLUGINS:
        fg_plugins_page(contents, desktop);
        break;
    case USERS:
        fg_users_page(contents);
        break;
    case ACCOUNTS:
        fg_accounts_page(contents, indexing >= 0);
        break;
    case MULTITASKING:
        multitasking(contents);
        break;
    case DOCK:
        fg_dock_page(contents);
        break;
    case WIDGETS:
        fg_widgets_page(contents);
        break;
    case KEYBOARD:
        keyboard(contents);
        break;
    case TRACKPAD:
        fg_trackpad_page(contents, desktop);
        break;
    case ACCESSIBILITY:
        fg_accessibility_page(contents, desktop);
        break;
    case NOTIFICATIONS:
        fg_notifications_page(contents, desktop);
        break;
    case LOCK_SCREEN:
        fg_lock_screen_page(contents, desktop);
        break;
    case LOGIN_SCREEN:
        fg_login_screen_page(contents);
        break;
    case DRIVERS:
        fg_drivers_page(contents);
        break;
    case SOFTWARE_UPDATE:
        fg_updates_page(contents);
        break;
    case AGENT:
        fg_agent_page(contents);
        break;
    case BACKUP:
        fg_backup_page(contents);
        break;
    case SYSTEM:
        system_info(contents);
        break;
    case DISPLAYS:
        gtk_box_pack_start(GTK_BOX(contents), display_editor_new(), FALSE, FALSE, 0);
        night_light(contents, desktop);
        break;
    case NETWORK:
    case WIFI:
    case VPN:
        fg_network_page(contents, page);
        break;
    case SOUND:
        fg_sound_page(contents);
        break;
    case PHONE:
        fg_phone_page(contents, desktop);
        break;
    case BLUETOOTH:
        fg_devices_page(contents, page, desktop);
        break;
    case POWER:
        fg_power_page(contents, desktop);
        break;
    default:
        break;
    }
}

static void clear_contents(void) {
    GList *children = gtk_container_get_children(GTK_CONTAINER(contents));
    for (GList *p = children; p; p = p->next)
        gtk_widget_destroy(p->data);
    g_list_free(children);
}

static void show_results(void);

void fg_rebuild(void) {
    if (!contents)
        return;
    if (showing_results) {
        show_results();
        return;
    }
    clear_contents();
    page_title = label(categories[fg_settings_page].title, "fg-page-title");
    gtk_box_pack_start(GTK_BOX(contents), page_title, FALSE, FALSE, 0);
    detail_back = NULL; /* a page that still shows a subpage says so again */
    build_page(contents, fg_settings_page);
    gtk_widget_show_all(contents);
}

/* Pages whose rows are live devices and connections are found by their keywords only: building them off
 * screen would start device watchers just to read names that change. */
/* Pages of optional packages that are not installed. */
static gboolean page_hidden(int page) {
    return (page == SOFTWARE_UPDATE && !fg_updates_available()) || (page == AGENT && !fg_agent_available()) || (page == NOTES && !fg_notes_available()) || (page == MAIL && !fg_mail_available()) || (page == BACKUP && !fg_backup_available()) ||
           (page == DRIVERS && !fg_drivers_available());
}

static gboolean live_page(Page page) {
    return page == DISPLAYS || page == NETWORK || page == WIFI || page == VPN || page == SOUND || page == BLUETOOTH || page == PHONE || page == POWER;
}

static void build_index(void) {
    if (search_index)
        return;
    search_index = g_ptr_array_new_with_free_func(entry_free);
    for (int i = 0; i < PAGE_COUNT; i++) {
        if (live_page((Page)i) || page_hidden(i))
            continue;
        GtkWidget *scratch = g_object_ref_sink(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
        indexing = i;
        build_page(scratch, (Page)i);
        indexing = -1;
        gtk_widget_destroy(scratch);
        g_object_unref(scratch);
    }
}

/* Every word typed must start a word of the text, ignoring case and accents; a plural also finds its
 * singular ("thirds" finds "left third"). */
static gboolean text_matches(const char *query, const char *text) {
    g_auto(GStrv) words = g_str_tokenize_and_fold(query, NULL, NULL);
    for (int i = 0; words[i]; i++) {
        if (g_str_match_string(words[i], text, TRUE))
            continue;
        size_t n = strlen(words[i]);
        if (n > 3 && words[i][n - 1] == 's') {
            words[i][n - 1] = '\0';
            if (g_str_match_string(words[i], text, TRUE))
                continue;
        }
        return FALSE;
    }
    return words[0] != NULL;
}

static gboolean entry_matches(const Entry *e, const char *query) {
    Combo combo;
    if (combo_query(query, &combo)) {
        for (guint i = 0; e->keys && i < e->keys->len; i++)
            if (combo_matches(&combo, e->keys->pdata[i])) return TRUE;
        /* A whole combination ("ctrl w") finds shortcuts only; a modifier alone ("control") is also a word. */
        if (*combo.key) return FALSE;
    }
    g_autofree char *text = g_strjoin(" ", e->title, e->detail ? e->detail : "", e->group ? e->group : "", NULL);
    return text_matches(query, text);
}

static gboolean page_matches(int page, const char *query) {
    if (page_hidden(page))
        return FALSE;
    g_autofree char *text = g_strjoin(" ", categories[page].title, categories[page].keywords, NULL);
    return text_matches(query, text);
}

/* ---- Opening a result: the page, scrolled to the setting, which glows for a moment. ---- */

static GtkWidget *find_row(GtkWidget *widget, const char *title) {
    const char *own = g_object_get_data(G_OBJECT(widget), "fg-title");
    if (own && g_str_equal(own, title))
        return widget;
    if (!GTK_IS_CONTAINER(widget))
        return NULL;
    GList *children = gtk_container_get_children(GTK_CONTAINER(widget));
    GtkWidget *found = NULL;
    for (GList *p = children; p && !found; p = p->next)
        found = find_row(p->data, title);
    g_list_free(children);
    return found;
}

static gboolean unglow(gpointer data) {
    gtk_style_context_remove_class(gtk_widget_get_style_context(data), "fg-highlight");
    g_object_unref(data);
    return G_SOURCE_REMOVE;
}

static gboolean reveal(gpointer data) {
    char *title = data;
    GtkWidget *row = contents ? find_row(contents, title) : NULL;
    if (row) {
        int x = 0, y = 0;
        gtk_widget_translate_coordinates(row, contents, 0, 0, &x, &y);
        GtkAdjustment *adjust = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroller));
        gtk_adjustment_set_value(adjust, MAX(0, y - 72));
        gtk_style_context_add_class(gtk_widget_get_style_context(row), "fg-highlight");
        g_timeout_add(1800, unglow, g_object_ref(row));
        GtkWidget *control = g_object_get_data(G_OBJECT(row), "fg-control");
        if (control && gtk_widget_get_can_focus(control))
            gtk_widget_grab_focus(control);
    }
    g_free(title);
    return G_SOURCE_REMOVE;
}

static void open_page(int page, const char *setting, const char *sub) {
    showing_results = FALSE;
    leave_page();
    if (sub && sub_openers[page])
        sub_openers[page](sub);
    if (gtk_entry_get_text(GTK_ENTRY(search))[0])
        gtk_entry_set_text(GTK_ENTRY(search), ""); /* its search-changed finds no results to show */
    gtk_list_box_invalidate_filter(GTK_LIST_BOX(list));
    GtkListBoxRow *row = GTK_LIST_BOX_ROW(page_rows[page]);
    if (gtk_list_box_get_selected_row(GTK_LIST_BOX(list)) == row)
        fg_rebuild();
    else
        gtk_list_box_select_row(GTK_LIST_BOX(list), row);
    if (setting)
        g_timeout_add(80, reveal, g_strdup(setting)); /* once the page has its size */
}

void fg_show_page(Page page) {
    open_page(page, NULL, NULL);
}

static void open_types(GtkButton *button, gpointer data) {
    (void)data;
    fg_default_apps_show_types(g_object_get_data(G_OBJECT(button), "query"));
    open_page(DEFAULT_APPS, NULL, "types");
}

static void open_result(GtkButton *button, gpointer data) {
    (void)data;
    open_page(GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "page")),
              g_object_get_data(G_OBJECT(button), "setting"), g_object_get_data(G_OBJECT(button), "sub"));
}

static GtkWidget *result_button(int page, const char *title, const char *where, const char *detail) {
    GtkWidget *button = gtk_button_new();
    gtk_style_context_add_class(gtk_widget_get_style_context(button), "flat");
    gtk_style_context_add_class(gtk_widget_get_style_context(button), "fg-result");
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_box_pack_start(GTK_BOX(line), gtk_image_new_from_icon_name(categories[page].icon, GTK_ICON_SIZE_LARGE_TOOLBAR),
                       FALSE, FALSE, 0);
    GtkWidget *labels = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_box_pack_start(GTK_BOX(labels), label(title, NULL), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(labels), label(where, "fg-detail"), FALSE, FALSE, 0);
    if (detail)
        gtk_box_pack_start(GTK_BOX(labels), label(detail, "fg-detail"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(line), labels, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(line), gtk_image_new_from_icon_name("go-next-symbolic", GTK_ICON_SIZE_MENU), FALSE,
                     FALSE, 0);
    gtk_container_add(GTK_CONTAINER(button), line);
    g_object_set_data(G_OBJECT(button), "page", GINT_TO_POINTER(page));
    g_autofree char *name = g_strdup_printf("%s, %s", title, where);
    atk_object_set_name(gtk_widget_get_accessible(button), name);
    g_signal_connect(button, "clicked", G_CALLBACK(open_result), NULL);
    return button;
}

static GtkWidget *first_result;

static void show_results(void) {
    build_index();
    clear_contents();
    first_result = NULL;
    const char *query = gtk_entry_get_text(GTK_ENTRY(search));
    gtk_box_pack_start(GTK_BOX(contents), label("Search results", "fg-page-title"), FALSE, FALSE, 0);
    GtkWidget *pages = NULL, *settings = NULL;
    int count = 0;
    for (int i = 0; i < PAGE_COUNT; i++) {
        if (!page_matches(i, query))
            continue;
        if (!pages)
            pages = fg_group(contents, "Pages");
        GtkWidget *b = result_button(i, categories[i].title, "Settings page", NULL);
        gtk_box_pack_start(GTK_BOX(pages), b, FALSE, FALSE, 0);
        if (!first_result) first_result = b;
        count++;
    }
    for (guint i = 0; i < search_index->len && count < 60; i++) {
        const Entry *e = search_index->pdata[i];
        if (!entry_matches(e, query))
            continue;
        if (!settings)
            settings = fg_group(contents, "Settings");
        g_autofree char *where = e->group ? g_strdup_printf("%s › %s", categories[e->page].title, e->group)
                                          : g_strdup(categories[e->page].title);
        GtkWidget *b = result_button(e->page, e->title, where, NULL);
        g_object_set_data_full(G_OBJECT(b), "setting", g_strdup(e->title), g_free);
        g_object_set_data_full(G_OBJECT(b), "sub", g_strdup(e->sub), g_free);
        gtk_box_pack_start(GTK_BOX(settings), b, FALSE, FALSE, 0);
        if (!first_result) first_result = b;
        count++;
    }
    unsigned types = fg_default_apps_count_types(query);
    if (types) {
        g_autofree char *title = g_strdup_printf("Choose the app for %u file type%s matching “%s”", types,
                                                 types == 1 ? "" : "s", query);
        GtkWidget *b = result_button(DEFAULT_APPS, title, "Default Apps › File types", NULL);
        g_signal_handlers_disconnect_by_func(b, open_result, NULL);
        g_object_set_data_full(G_OBJECT(b), "query", g_strdup(query), g_free);
        g_signal_connect(b, "clicked", G_CALLBACK(open_types), NULL);
        gtk_box_pack_start(GTK_BOX(fg_group(contents, "File types")), b, FALSE, FALSE, 0);
        if (!first_result) first_result = b;
        count++;
    }
    Combo combo;
    if (!count && combo_query(query, &combo) && *combo.key) {
        g_autofree char *keys = gtk_accelerator_get_label(gdk_keyval_from_name(combo.key) != GDK_KEY_VoidSymbol
                                                              ? gdk_keyval_from_name(combo.key) : 0, combo.mods);
        g_autofree char *none = g_strdup_printf("No desktop shortcut uses %s, so apps get it. Set one in Keyboard › "
                                                "Shortcuts to use it for the desktop.", keys);
        gtk_box_pack_start(GTK_BOX(contents), label(none, "fg-detail"), FALSE, FALSE, 0);
    } else if (!count) {
        g_autofree char *none = g_strdup_printf("Nothing matches “%s”.", query);
        gtk_box_pack_start(GTK_BOX(contents), label(none, "fg-detail"), FALSE, FALSE, 0);
    }
    gtk_widget_show_all(contents);
    gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroller)), 0);
}

static gboolean refresh_now(gpointer data) {
    (void)data;
    /* An open menu or list belongs to a widget a rebuild destroys: wait until it closes. */
    if (gtk_grab_get_current()) return G_SOURCE_CONTINUE;
    pending_refresh = 0;
    fg_rebuild();
    return G_SOURCE_REMOVE;
}
void fg_refresh_later(void) {
    if (fg_settings_window && !pending_refresh)
        pending_refresh = g_timeout_add(140, refresh_now, NULL);
}

static void selection(GtkListBox *box, GtkListBoxRow *row, gpointer data) {
    (void)box;
    (void)data;
    if (!row)
        return;
    Page chosen = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "page"));
    if (chosen != fg_settings_page)
        leave_page();
    fg_settings_page = chosen;
    if (showing_results) {
        open_page(fg_settings_page, NULL, NULL);
        return;
    }
    fg_rebuild();
}
static void search_changed(GtkSearchEntry *entry, gpointer data) {
    (void)entry;
    (void)data;
    gtk_list_box_invalidate_filter(GTK_LIST_BOX(list));
    if (gtk_entry_get_text(GTK_ENTRY(search))[0]) {
        showing_results = TRUE;
        show_results();
    } else if (showing_results) {
        showing_results = FALSE;
        fg_rebuild();
    }
}
static void open_search_result(GtkEntry *entry, gpointer data) {
    (void)entry;
    (void)data;
    if (showing_results) {
        if (first_result)
            gtk_button_clicked(GTK_BUTTON(first_result));
        return;
    }
    gtk_list_box_invalidate_filter(GTK_LIST_BOX(list));
    for (int i = 0; i < PAGE_COUNT; ++i) {
        GtkListBoxRow *row = gtk_list_box_get_row_at_index(GTK_LIST_BOX(list), i);
        if (gtk_widget_get_child_visible(GTK_WIDGET(row))) {
            gtk_list_box_select_row(GTK_LIST_BOX(list), row);
            gtk_widget_grab_focus(GTK_WIDGET(row));
            return;
        }
    }
}
static gboolean matches(GtkListBoxRow *row, gpointer data) {
    (void)data;
    const char *query = gtk_entry_get_text(GTK_ENTRY(search));
    int page = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "page"));
    if (page_hidden(page))
        return FALSE;
    if (!*query)
        return TRUE;
    if (page_matches(page, query))
        return TRUE;
    build_index();
    for (guint i = 0; i < search_index->len; i++) {
        const Entry *e = search_index->pdata[i];
        if ((int)e->page == page && entry_matches(e, query))
            return TRUE;
    }
    return FALSE;
}

static void closed(GtkWidget *w, gpointer data) {
    (void)w;
    (void)data;
    fg_settings_window = NULL;
    contents = NULL;
    showing_results = FALSE;
    g_clear_pointer(&search_index, g_ptr_array_unref);
    g_clear_handle_id(&pending_refresh, g_source_remove);
}

static void load_css(const char *path, guint priority) {
    if (!g_file_test(path, G_FILE_TEST_IS_REGULAR))
        return;
    GtkCssProvider *css = gtk_css_provider_new();
    GError *error = NULL;
    if (gtk_css_provider_load_from_path(css, path, &error))
        gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(css),
                                                  priority);
    else {
        g_warning("Stylesheet %s: %s", path, error->message);
        g_error_free(error);
    }
    g_object_unref(css);
}

static gboolean window_key(GtkWidget *window, GdkEventKey *event, gpointer data) {
    (void)window;
    (void)data;
    if ((event->state & GDK_CONTROL_MASK) && (event->keyval == GDK_KEY_f || event->keyval == GDK_KEY_F)) {
        gtk_widget_grab_focus(search);
        return TRUE;
    }
    /* In the search field, pressing a key combination types its name, which finds the shortcut ("Ctrl+W"). Keys
     * that edit the text keep doing that. */
    GdkModifierType mods = event->state & (GDK_CONTROL_MASK | GDK_MOD1_MASK | GDK_SUPER_MASK);
    if (gtk_widget_has_focus(search) && mods && !event->is_modifier) {
        guint key = gdk_keyval_to_lower(event->keyval);
        gboolean editing = (event->state & GDK_CONTROL_MASK) && !(event->state & (GDK_MOD1_MASK | GDK_SUPER_MASK)) &&
                           (key == GDK_KEY_a || key == GDK_KEY_c || key == GDK_KEY_v || key == GDK_KEY_x ||
                            key == GDK_KEY_z || key == GDK_KEY_y || key == GDK_KEY_BackSpace ||
                            key == GDK_KEY_Delete || key == GDK_KEY_Left || key == GDK_KEY_Right ||
                            key == GDK_KEY_Home || key == GDK_KEY_End || key == GDK_KEY_Insert);
        if (!editing) {
            g_autofree char *label = gtk_accelerator_get_label(key, event->state & COMBO_MODS);
            gtk_entry_set_text(GTK_ENTRY(search), label);
            gtk_editable_set_position(GTK_EDITABLE(search), -1);
            return TRUE;
        }
    }
    return FALSE;
}

/* The sidebar in sections, as System Settings on macOS groups its panes. */
#define SIDEBAR_WIDTH 230
#define PAGE_MIN_WIDTH 640
static const struct {
    Page page;
    const char *section;
} sidebar_order[] = {
    {USERS, ""},
    {WIFI, "Connections"},        {NETWORK, "Connections"},  {VPN, "Connections"},
    {BLUETOOTH, "Connections"},   {PHONE, "Connections"},    {DISPLAYS, "Hardware"},    {SOUND, "Hardware"},
    {KEYBOARD, "Hardware"},       {TRACKPAD, "Hardware"},       {POWER, "Hardware"},       {DRIVERS, "Hardware"},       {APPEARANCE, "Desktop"},
    {DOCK, "Desktop"},            {WIDGETS, "Desktop"},      {MULTITASKING, "Desktop"}, {NOTIFICATIONS, "Desktop"}, {LOCK_SCREEN, "Desktop"}, {LOGIN_SCREEN, "Desktop"},
    {SEARCH, "Desktop"},          {APPS, "Apps"},            {DEFAULT_APPS, "Apps"},
    {CLIPBOARD, "Apps"},          {TERMINAL, "Apps"}, {NOTES, "Apps"}, {MAIL, "Apps"}, {PLUGINS, "Apps"},         {ACCESSIBILITY, "System"},
    {ACCOUNTS, "System"},         {AGENT, "System"}, {BACKUP, "System"}, {SOFTWARE_UPDATE, "System"}, {SYSTEM, "System"},
};
G_STATIC_ASSERT(G_N_ELEMENTS(sidebar_order) == PAGE_COUNT);

static void section_header(GtkListBoxRow *row, GtkListBoxRow *before, gpointer data) {
    (void)data;
    const char *section = g_object_get_data(G_OBJECT(row), "section");
    if (!section || !*section) { /* the profile at the top has no heading */
        gtk_list_box_row_set_header(row, NULL);
        return;
    }
    if (before && g_strcmp0(section, g_object_get_data(G_OBJECT(before), "section")) == 0) {
        gtk_list_box_row_set_header(row, NULL);
        return;
    }
    GtkWidget *header = gtk_list_box_row_get_header(row);
    if (header && g_strcmp0(gtk_label_get_text(GTK_LABEL(header)), section) == 0)
        return;
    header = gtk_label_new(section);
    gtk_label_set_xalign(GTK_LABEL(header), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(header), "fg-sidebar-section");
    if (!before)
        gtk_style_context_add_class(gtk_widget_get_style_context(header), "fg-first");
    gtk_list_box_row_set_header(row, header);
}

/* A coloured rounded tile behind each sidebar icon, macOS style. */
static GtkWidget *sidebar_icon(const char *icon, const char *color) {
    GtkWidget *tile = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(tile), "fg-sidebar-tile");
    g_autofree char *tint = g_strdup_printf("fg-tint-%s", color);
    gtk_style_context_add_class(gtk_widget_get_style_context(tile), tint);
    gtk_style_context_add_class(gtk_widget_get_style_context(tile), "fg-tinted");
    gtk_widget_set_valign(tile, GTK_ALIGN_CENTER);
    GtkWidget *image = gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_MENU);
    gtk_image_set_pixel_size(GTK_IMAGE(image), 14);
    gtk_box_pack_start(GTK_BOX(tile), image, TRUE, TRUE, 0);
    return tile;
}

static void create_window(GtkApplication *app) {
    fg_settings_window = GTK_WINDOW(gtk_application_window_new(app));
    gtk_window_set_title(fg_settings_window, "Stillo Settings");
    gtk_window_set_default_size(fg_settings_window, 980, 720);
    /* STILLO_SETTINGS_SIZE=WIDTHxHEIGHT: a bigger window for whole-page screenshots in labs. */
    int lab_w = 0, lab_h = 0;
    if (g_getenv("STILLO_SETTINGS_SIZE") && sscanf(g_getenv("STILLO_SETTINGS_SIZE"), "%dx%d", &lab_w, &lab_h) == 2)
        gtk_window_set_default_size(fg_settings_window, lab_w, lab_h);
    gtk_window_set_icon_name(fg_settings_window, "org.stillo.Settings");
    g_signal_connect(fg_settings_window, "destroy", G_CALLBACK(closed), NULL);
    GtkWidget *bar = gtk_header_bar_new();
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(bar), TRUE);
    gtk_header_bar_set_title(GTK_HEADER_BAR(bar), "Stillo Settings");
    gtk_window_set_titlebar(fg_settings_window, bar);
    GtkWidget *columns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_container_add(GTK_CONTAINER(fg_settings_window), columns);
    GtkWidget *sidebar = gtk_box_new(GTK_ORIENTATION_VERTICAL, 9);
    gtk_style_context_add_class(gtk_widget_get_style_context(sidebar), "fg-sidebar");
    gtk_widget_set_size_request(sidebar, SIDEBAR_WIDTH, -1);
    gtk_box_pack_start(GTK_BOX(columns), sidebar, FALSE, FALSE, 0);
    search = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(search), "Search settings");
    gtk_widget_set_margin_top(search, 12);
    gtk_widget_set_margin_start(search, 10);
    gtk_widget_set_margin_end(search, 10);
    gtk_box_pack_start(GTK_BOX(sidebar), search, FALSE, FALSE, 0);
    GtkWidget *nav = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(nav), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_box_pack_start(GTK_BOX(sidebar), nav, TRUE, TRUE, 0);
    list = gtk_list_box_new();
    gtk_container_add(GTK_CONTAINER(nav), list);
    for (guint k = 0; k < G_N_ELEMENTS(sidebar_order); ++k) {
        int i = sidebar_order[k].page;
        GtkWidget *row = gtk_list_box_row_new(), *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 11);
        page_rows[i] = row;
        g_object_set_data(G_OBJECT(row), "section", (gpointer)sidebar_order[k].section);
        gtk_container_set_border_width(GTK_CONTAINER(line), 7);
        if (i == USERS) {
            /* The person's picture and name lead the sidebar, as on a Mac. */
            gtk_widget_destroy(line);
            line = fg_users_sidebar_line();
            gtk_container_set_border_width(GTK_CONTAINER(line), 6);
            gtk_style_context_add_class(gtk_widget_get_style_context(row), "fg-sidebar-profile");
        } else {
            gtk_box_pack_start(GTK_BOX(line), sidebar_icon(categories[i].icon, tile_colors[i]), FALSE, FALSE, 0);
            GtkWidget *title = gtk_label_new(categories[i].title);
            gtk_label_set_xalign(GTK_LABEL(title), 0);
            gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
            gtk_box_pack_start(GTK_BOX(line), title, TRUE, TRUE, 0);
        }
        gtk_container_add(GTK_CONTAINER(row), line);
        g_object_set_data(G_OBJECT(row), "page", GINT_TO_POINTER(i));
        atk_object_set_name(gtk_widget_get_accessible(row), categories[i].title);
        gtk_container_add(GTK_CONTAINER(list), row);
    }
    gtk_list_box_set_header_func(GTK_LIST_BOX(list), section_header, NULL, NULL);
    gtk_list_box_set_filter_func(GTK_LIST_BOX(list), matches, NULL, NULL);
    g_signal_connect(search, "search-changed", G_CALLBACK(search_changed), NULL);
    g_signal_connect(search, "activate", G_CALLBACK(open_search_result), NULL);
    g_signal_connect(fg_settings_window, "key-press-event", G_CALLBACK(window_key), NULL);
    g_signal_connect(list, "row-selected", G_CALLBACK(selection), NULL);
    scroller = gtk_scrolled_window_new(NULL, NULL);
    /* The page area has one fixed minimum width, so the window keeps its size whichever page is
     * shown: a page that needs more is clipped at the window's minimum rather than widening it. */
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_EXTERNAL, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_min_content_width(GTK_SCROLLED_WINDOW(scroller), PAGE_MIN_WIDTH);
    gtk_box_pack_start(GTK_BOX(columns), scroller, TRUE, TRUE, 0);
    contents = gtk_box_new(GTK_ORIENTATION_VERTICAL, 19);
    gtk_container_set_border_width(GTK_CONTAINER(contents), 24);
    gtk_container_add(GTK_CONTAINER(scroller), contents);
    gtk_widget_show_all(GTK_WIDGET(fg_settings_window));
}

static int command(GApplication *application, GApplicationCommandLine *cli, gpointer data) {
    (void)data;
    int argc;
    char **argv = g_application_command_line_get_arguments(cli, &argc);
    const char *page = NULL, *app = NULL, *plugin = NULL, *notifying = NULL;
    gboolean usage = FALSE;
    for (int i = 1; i < argc && !usage; i++) {
        if (g_str_equal(argv[i], "--page") && i + 1 < argc)
            page = argv[++i];
        else if (g_str_has_prefix(argv[i], "--page="))
            page = argv[i] + 7;
        else if (g_str_equal(argv[i], "--app") && i + 1 < argc)
            app = argv[++i];
        else if (g_str_equal(argv[i], "--plugin") && i + 1 < argc)
            plugin = argv[++i];
        else if (g_str_equal(argv[i], "--notification-app") && i + 1 < argc)
            notifying = argv[++i];
        else
            usage = TRUE;
    }
    if (usage) {
        g_application_command_line_printerr(cli, "Usage: stillo-settings [--page CATEGORY] [--app DESKTOP-ID] [--plugin PLUGIN-ID] [--notification-app KEY]\n");
        g_strfreev(argv);
        return 2;
    }
    if (page && g_str_equal(page, "background"))
        page = "appearance"; /* the Background section is near the top of the Appearance page */
    if (plugin) {
        if (page && g_str_equal(page, "widgets"))
            fg_widgets_select(plugin);
        else
            fg_plugins_select(plugin);
        if (!page)
            page = "plugins";
    }
    if (notifying) {
        fg_notifications_select(notifying);
        if (!page)
            page = "notifications";
    }
    if (app) {
        fg_apps_select(app);
        if (!page)
            page = "apps";
    }
    int selected = fg_settings_page;
    if (page) {
        selected = -1;
        for (int i = 0; i < PAGE_COUNT; i++)
            if (g_str_equal(page, categories[i].id))
                selected = i;
        /* Software Update exists only on Stillo Linux, Agent only with stillo-agent; otherwise System opens. */
        if (page_hidden(selected))
            selected = SYSTEM;
        if (selected < 0) {
            g_application_command_line_printerr(cli, "Unknown category: %s\n", page);
            g_strfreev(argv);
            return 2;
        }
    }
    if (!fg_settings_window)
        create_window(GTK_APPLICATION(application));
    showing_results = FALSE;
    gtk_entry_set_text(GTK_ENTRY(search), "");
    gtk_list_box_invalidate_filter(GTK_LIST_BOX(list));
    GtkListBoxRow *row = GTK_LIST_BOX_ROW(page_rows[selected]);
    if (gtk_list_box_get_selected_row(GTK_LIST_BOX(list)) == row)
        fg_rebuild();
    else
        gtk_list_box_select_row(GTK_LIST_BOX(list), row);
    gtk_window_present(fg_settings_window);
    g_strfreev(argv);
    return 0;
}

static void startup(GApplication *app, gpointer data) {
    (void)app;
    (void)data;
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    GSettingsSchema *schema =
        source ? g_settings_schema_source_lookup(source, "org.gnome.desktop.interface", TRUE) : NULL;
    if (schema) {
        if (g_settings_schema_has_key(schema, "color-scheme"))
            interface = g_settings_new_full(schema, NULL, NULL);
        g_settings_schema_unref(schema);
    }
    if (interface) {
        style_theme();
        g_signal_connect(interface, "changed::color-scheme", G_CALLBACK(scheme_changed), NULL);
    }
    schema = source ? g_settings_schema_source_lookup(source, "org.stillo.desktop", TRUE) : NULL;
    if (schema) {
        desktop = g_settings_new_full(schema, NULL, NULL);
        g_settings_schema_unref(schema);
        g_signal_connect(desktop, "changed::search-folders", G_CALLBACK(folders_changed), NULL);
    }
    load_css(STILLO_SETTINGS_DATA "/settings.css", GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    char *custom = g_build_filename(g_get_user_config_dir(), "stillo", "settings.css", NULL);
    load_css(custom, GTK_STYLE_PROVIDER_PRIORITY_USER);
    g_free(custom);
}

int main(int argc, char **argv) {
    /* File choosers (Add Picture, VPN imports) go through the desktop portal when one runs. */
    g_setenv("GTK_USE_PORTAL", "1", FALSE);
    /* GTK 3 names windows after the program. With the desktop file's name, the dock and top bar find Settings
     * itself and not another entry that runs it, such as Drivers. */
    g_set_prgname("org.stillo.Settings");
    GtkApplication *app = gtk_application_new("org.stillo.Settings", G_APPLICATION_HANDLES_COMMAND_LINE);
    g_signal_connect(app, "startup", G_CALLBACK(startup), NULL);
    g_signal_connect(app, "command-line", G_CALLBACK(command), NULL);
    int status = g_application_run(G_APPLICATION(app), argc, argv);
    g_clear_object(&interface);
    g_clear_object(&desktop);
    g_object_unref(app);
    return status;
}
