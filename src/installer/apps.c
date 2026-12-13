/* The catalog of apps on the installer's Apps page. Only GTK and command-line programs: no KDE libraries. */
#include "apps.h"

#include <string.h>

static const AppItem everyday[] = {
    {"firefox", "Firefox", "Mozilla's web browser; plays Netflix and other streaming", "firefox", "firefox", NULL, NULL, 0, TRUE,
     FALSE, NULL},
    {"mousepad", "Text Editor", "Notes and plain text files", "org.xfce.mousepad", "mousepad", NULL, NULL, 0, TRUE, FALSE, NULL},
    {"galculator", "Calculator", NULL, "accessories-calculator", "galculator", NULL, NULL, 0, TRUE, FALSE, NULL},
    {"ristretto", "Image Viewer", NULL, "org.xfce.ristretto", "ristretto", NULL, NULL, 0, TRUE, FALSE, NULL},
    {"atril", "Document Viewer", "PDF and other documents", "atril", "atril", NULL, NULL, 0, TRUE, FALSE, NULL},
    {"xarchiver", "Archive Manager", "Zip and other archives", "xarchiver", "xarchiver", NULL, NULL, 0, TRUE, FALSE, NULL},
    {"parole", "Videos", NULL, "org.xfce.parole", "parole", NULL, NULL, 0, TRUE, FALSE, NULL},
    {"orage", "Calendar", NULL, "orage", "orage", NULL, NULL, 0, TRUE, FALSE, NULL},
    {"gnome-disk-utility", "Disks", "Format drives and check their health", "org.gnome.DiskUtility", "gnome-disk-utility", NULL,
     NULL, 0, TRUE, FALSE, NULL},
    {"baobab", "Disk Usage", NULL, "org.gnome.baobab", "baobab", NULL, NULL, 0, TRUE, FALSE, NULL},
    {"gnome-logs", "Logs", "The system journal", "org.gnome.Logs", "gnome-logs", NULL, NULL, 0, TRUE, FALSE, NULL},
};

static const AppItem internet[] = {
    {"google-chrome", "Google Chrome", "Google's web browser, with streaming support · from the AUR", "google-chrome", "", NULL,
     NULL, 115, FALSE, FALSE, "google-chrome"},
    {"chromium", "Chromium", "The open-source base of Google Chrome, with streaming support", "chromium", "chromium", NULL,
     NULL, 150, FALSE, FALSE, "chromium-widevine"},
    {"epiphany", "GNOME Web", "A simple browser from GNOME", "org.gnome.Epiphany", "epiphany", NULL, NULL, 40, FALSE,
     FALSE, NULL},
    {"thunderbird", "Thunderbird", "Mail, contacts and calendars", "thunderbird", "thunderbird", NULL, NULL, 86, FALSE, FALSE, NULL},
    {"transmission-gtk", "Transmission", "Downloads with BitTorrent", "transmission", "transmission-gtk", NULL, NULL, 2, FALSE,
     FALSE, NULL},
};

static const AppItem office[] = {
    {"libreoffice-fresh", "LibreOffice", "Documents, spreadsheets and presentations", "libreoffice-startcenter",
     "libreoffice-fresh", NULL, NULL, 150, FALSE, FALSE, NULL},
    {"foliate", "Foliate", "Reads e-books", "com.github.johnfactotum.Foliate", "foliate", NULL, NULL, 3, FALSE, FALSE, NULL},
    {"keepassxc", "KeePassXC", "Keeps passwords in an encrypted file", "keepassxc", "keepassxc", NULL, NULL, 10, FALSE, FALSE, NULL},
};

static const AppItem creative[] = {
    {"gimp", "GIMP", "Edits photos and images", "gimp", "gimp", NULL, NULL, 60, FALSE, FALSE, NULL},
    {"inkscape", "Inkscape", "Vector drawing", "inkscape", "inkscape", NULL, NULL, 50, FALSE, FALSE, NULL},
    {"shotwell", "Shotwell", "Organizes photos", "org.gnome.Shotwell", "shotwell", NULL, NULL, 10, FALSE, FALSE, NULL},
    {"celluloid", "Celluloid", "Plays nearly any video, using mpv", "io.github.celluloid_player.Celluloid", "celluloid", NULL,
     NULL, 30, FALSE, FALSE, NULL},
    {"rhythmbox", "Rhythmbox", "Plays and organizes music", "org.gnome.Rhythmbox3", "rhythmbox", NULL, NULL, 8, FALSE, FALSE, NULL},
    {"audacity", "Audacity", "Records and edits audio", "audacity", "audacity", NULL, NULL, 25, FALSE, FALSE, NULL},
    {"obs-studio", "OBS Studio", "Records and streams the screen", "com.obsproject.Studio", "obs-studio", NULL, NULL, 40, FALSE,
     FALSE, NULL},
};

static const AppItem devices[] = {
    {"cups", "Printing", "Printers on the network and on USB, and printing to PDF", "printer",
     "cups cups-pdf system-config-printer ghostscript gutenprint avahi nss-mdns", "cups.socket avahi-daemon.service",
     "sed -i 's/^hosts: mymachines resolve/hosts: mymachines mdns_minimal [NOTFOUND=return] resolve/' /etc/nsswitch.conf",
     35, FALSE, FALSE, NULL},
    {"simple-scan", "Scanning", "Document Scanner, with network scanners", "org.gnome.SimpleScan", "simple-scan sane-airscan",
     NULL, NULL, 2, FALSE, FALSE, NULL},
    {"nvidia-open", "NVIDIA driver", "NVIDIA's own driver for this computer's graphics card", "nvidia",
     "nvidia-open nvidia-utils nvidia-settings libva-nvidia-driver", NULL, NULL, 420, FALSE, TRUE, NULL},
    {"fwupd", "Firmware updates", "Updates the firmware of supported devices", "firmware-manager", "fwupd", NULL, NULL, 15, FALSE,
     FALSE, NULL},
    {"orca", "Screen reader", "Orca reads the screen aloud", "orca", "orca", NULL, NULL, 15, FALSE, FALSE, NULL},
};

static const AppItem system_tools[] = {
    {"flatpak", "Flatpak", "Installs apps from Flathub", "system-software-install", "flatpak", NULL, NULL, 5, FALSE, FALSE, NULL},
    {"code", "Code - OSS", "The open-source build of Visual Studio Code", "code-oss", "code", NULL, NULL, 130, FALSE, FALSE, NULL},
    {"gnome-boxes", "Boxes", "Runs other systems in virtual machines", "org.gnome.Boxes", "gnome-boxes", NULL, NULL, 60, FALSE,
     FALSE, NULL},
    {"ufw", "Firewall", "Blocks incoming connections; set it up in Firewall Configuration", "gufw", "ufw gufw", "ufw.service",
     "sed -i 's/^ENABLED=no/ENABLED=yes/' /etc/ufw/ufw.conf", 2, FALSE, FALSE, NULL},
};

static const AppGroup groups[] = {
    {"Internet", NULL, internet, G_N_ELEMENTS(internet)},
    {"Office", NULL, office, G_N_ELEMENTS(office)},
    {"Photos, Music and Video", NULL, creative, G_N_ELEMENTS(creative)},
    {"Devices", NULL, devices, G_N_ELEMENTS(devices)},
    {"System and Development", NULL, system_tools, G_N_ELEMENTS(system_tools)},
    {"Everyday Apps", "These come with Stillo and need no download. Turn off what you don't need.", everyday,
     G_N_ELEMENTS(everyday)},
};

const AppGroup *apps_groups(int *count) {
    *count = G_N_ELEMENTS(groups);
    return groups;
}

const AppItem *apps_find(const char *id) {
    if (!id)
        return NULL;
    for (guint g = 0; g < G_N_ELEMENTS(groups); g++)
        for (int i = 0; i < groups[g].n_items; i++)
            if (g_str_equal(groups[g].items[i].id, id))
                return &groups[g].items[i];
    return NULL;
}

gboolean apps_valid_package_name(const char *name) {
    if (!name || !*name || strlen(name) > 100 || name[0] == '-' || name[0] == '.')
        return FALSE;
    for (const char *p = name; *p; p++)
        if (!g_ascii_islower(*p) && !g_ascii_isdigit(*p) && !strchr("@._+-", *p))
            return FALSE;
    return TRUE;
}

gboolean apps_have_nvidia(void) {
    GDir *dir = g_dir_open("/sys/bus/pci/devices", 0, NULL);
    if (!dir)
        return FALSE;
    gboolean found = FALSE;
    const char *name;
    while (!found && (name = g_dir_read_name(dir))) {
        g_autofree char *vendor_path = g_build_filename("/sys/bus/pci/devices", name, "vendor", NULL);
        g_autofree char *class_path = g_build_filename("/sys/bus/pci/devices", name, "class", NULL);
        g_autofree char *vendor = NULL, *klass = NULL;
        if (g_file_get_contents(vendor_path, &vendor, NULL, NULL) && g_file_get_contents(class_path, &klass, NULL, NULL))
            found = g_str_has_prefix(vendor, "0x10de") && g_str_has_prefix(klass, "0x03");
    }
    g_dir_close(dir);
    return found;
}
