/* Settings requests enter the original supplicant control interface. */
#ifndef NW_SUPPLICANT_FRONTEND_H
#define NW_SUPPLICANT_FRONTEND_H

#include "nw_control.h"

int nw_supplicant_request(void *context, const struct nw_control_view *event);
void nw_supplicant_auth_failed(void *context, const char *reason);

/*
 * Select the network the system already prefers, for the boot case where the
 * supplicant came up with no profile at all.  The SSID comes from the preferred
 * order in com.apple.airport.preferences.plist and the passphrase from the
 * system keychain; this driver never stores, caches or writes either of them.
 * Returns 0 when a profile was installed and selected.
 */
int nw_supplicant_autoselect(void *context);

/*
 * Test seams.  Both are NULL in the shipped daemon, so the system store is the
 * only source.  The host tests set them to stand in for the frameworks, which
 * do not exist off device.
 */
extern const char *(*nw_supplicant_preferred_ssid)(void);
extern const char *(*nw_supplicant_passphrase_source)(const char *ssid);

#endif /* NW_SUPPLICANT_FRONTEND_H */
