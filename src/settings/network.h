#ifndef STILLO_SETTINGS_NETWORK_H
#define STILLO_SETTINGS_NETWORK_H
/* Shared between the Network, Wi-Fi and VPN lists (network.c) and one connection's details and its
 * subpages (network-details.c). */
#include "settings.h"
#include <NetworkManager.h>

extern NMClient *fg_nm;
NMActiveConnection *fg_nm_active_for(NMConnection *profile);
/* A Connect or Disconnect button for a connection, device or access point. */
GtkWidget *fg_nm_action(NMActiveConnection *active, NMConnection *profile, NMDevice *device, NMAccessPoint *ap);
GtkWidget *fg_nm_forget_button(NMConnection *profile);
const char *fg_nm_address(NMDevice *device);
gboolean fg_nm_secured(NMAccessPoint *ap);
char *fg_nm_ssid(NMAccessPoint *ap);

/* One connection's details page, with its Security, Identity, IPv4, IPv6 and VPN subpages. close()
 * returns to the list. */
void fg_nm_details(GtkWidget *body, Page page, NMConnection *profile, NMActiveConnection *active, NMDevice *device,
                   void (*close)(void));
/* Forgets the subpage and anything typed in it, when the details page closes. */
void fg_nm_details_reset(void);
/* TRUE while a subpage holds changes not yet applied: the page is then not rebuilt under the person. */
gboolean fg_nm_editing(void);
/* The system proxy (GNOME's proxy keys), a subpage of Network. */
void fg_nm_proxy_row(GtkWidget *body, void (*open)(GtkButton *, gpointer));
void fg_nm_proxy_page(GtkWidget *body, void (*close)(void));
#endif
