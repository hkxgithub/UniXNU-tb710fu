/* Settings selects networks; upstream wpa_supplicant owns the connection SME. */
#include "utils/includes.h"
#include "utils/common.h"
#include <limits.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>
#include "config.h"
#include "wpa_supplicant_i.h"
#include "ctrl_iface.h"
#include "nw_supplicant_frontend.h"

extern void nw_sheng_report_auth_failure(void *priv);
extern void nw_sheng_report_request_failure(void *priv, unsigned operation, int status);

/*
 * The system's own network policy.
 *
 * This driver never stores a credential and never writes one.  On boot the
 * supplicant comes up with no profile at all, because a profile is built per
 * join and lives only in RAM.  Without help it therefore sits in WPA_INACTIVE
 * and never scans.  So when the radio is turned on and nothing is configured,
 * the driver asks the system which network the user preferred and which
 * passphrase belongs to it:
 *
 *   SSID       PreferredOrder[0] in com.apple.airport.preferences.plist
 *   passphrase generic-password item in the keychain, service "AirPort",
 *              account = SSID  (the item macOS itself writes)
 *
 * Both are read through dlopen so this adapter links against nothing new and
 * still compiles and runs on the host, where the frameworks are absent and the
 * lookup simply reports "no system policy".
 */
const char *(*nw_supplicant_preferred_ssid)(void);
const char *(*nw_supplicant_passphrase_source)(const char *ssid);

#define STORE_SSID_MAX 33
#define STORE_PASSPHRASE_MAX 65
#define CF_UTF8 0x08000100u

struct store {
  void *core, *security;
  /* Signatures follow the real framework prototypes exactly; a wrong arity here
   * would misplace an argument register and only ever fail on device. */
  void *(*data_create)(const void *, const u8 *, long);
  void *(*plist_create)(const void *, const void *, unsigned long, void **, void **);
  const void *(*dictionary_get)(const void *, const void *);
  long (*array_count)(const void *);
  const void *(*array_get)(const void *, long);
  int (*string_get_c_string)(const void *, char *, long, unsigned);
  const void *(*string_create)(const void *, const char *, unsigned);
  void (*release)(const void *);
  int (*item_copy_matching)(const void *, const void **);
  const void *(*data_get_bytes)(const void *);
  long (*data_get_length)(const void *);
  const void *ksec_class, *ksec_class_generic_password, *ksec_attr_service;
  const void *ksec_attr_account, *ksec_return_data, *ksec_match_limit;
  const void *ksec_match_limit_one, *kcf_boolean_true;
};

/* dlsym of an exported CF constant yields the address of the variable, not the
 * object it names. */
static const void *sym_value(void *handle, const char *name)
{
  const void *address = dlsym(handle, name);
  return address ? *(const void *const *)address : NULL;
}

static int sym_function(void *handle, const char *name, void *target, size_t size)
{
  const void *address = dlsym(handle, name);
  if (!address || size != sizeof(address)) return -1;
  memcpy(target, &address, size);
  return 0;
}

static void *cf_string(struct store *s, const char *text)
{
  return s->string_create(NULL, text, CF_UTF8);
}

static int store_open(struct store *s)
{
  memset(s, 0, sizeof(*s));
  s->core = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_LAZY);
  if (!s->core) return -1;
  if (sym_function(s->core, "CFDataCreate", &s->data_create, sizeof(s->data_create)) ||
      sym_function(s->core, "CFPropertyListCreateWithData", &s->plist_create, sizeof(s->plist_create)) ||
      sym_function(s->core, "CFDictionaryGetValue", &s->dictionary_get, sizeof(s->dictionary_get)) ||
      sym_function(s->core, "CFArrayGetCount", &s->array_count, sizeof(s->array_count)) ||
      sym_function(s->core, "CFArrayGetValueAtIndex", &s->array_get, sizeof(s->array_get)) ||
      sym_function(s->core, "CFStringGetCString", &s->string_get_c_string, sizeof(s->string_get_c_string)) ||
      sym_function(s->core, "CFStringCreateWithCString", &s->string_create, sizeof(s->string_create)) ||
      sym_function(s->core, "CFRelease", &s->release, sizeof(s->release))) {
    dlclose(s->core);
    memset(s, 0, sizeof(*s));
    return -1;
  }
  s->security = dlopen("/System/Library/Frameworks/Security.framework/Security", RTLD_LAZY);
  if (!s->security) return 0; /* Preferred order alone still works. */
  if (sym_function(s->security, "SecItemCopyMatching", &s->item_copy_matching, sizeof(s->item_copy_matching)) ||
      sym_function(s->core, "CFDataGetBytePtr", &s->data_get_bytes, sizeof(s->data_get_bytes)) ||
      sym_function(s->core, "CFDataGetLength", &s->data_get_length, sizeof(s->data_get_length))) {
    dlclose(s->security);
    s->security = NULL;
    memset(&s->item_copy_matching, 0, sizeof(s->item_copy_matching));
    memset(&s->data_get_bytes, 0, sizeof(s->data_get_bytes));
    memset(&s->data_get_length, 0, sizeof(s->data_get_length));
    return 0;
  }
  s->ksec_class = sym_value(s->security, "kSecClass");
  s->ksec_class_generic_password = sym_value(s->security, "kSecClassGenericPassword");
  s->ksec_attr_service = sym_value(s->security, "kSecAttrService");
  s->ksec_attr_account = sym_value(s->security, "kSecAttrAccount");
  s->ksec_return_data = sym_value(s->security, "kSecReturnData");
  s->ksec_match_limit = sym_value(s->security, "kSecMatchLimit");
  s->ksec_match_limit_one = sym_value(s->security, "kSecMatchLimitOne");
  s->kcf_boolean_true = sym_value(s->core, "kCFBooleanTrue");
  if (!s->ksec_class || !s->ksec_class_generic_password || !s->ksec_attr_service ||
      !s->ksec_attr_account || !s->ksec_return_data || !s->ksec_match_limit ||
      !s->ksec_match_limit_one || !s->kcf_boolean_true) {
    dlclose(s->security);
    s->security = NULL;
    return 0;
  }
  return 0;
}

static void store_close(struct store *s)
{
  if (s->security) dlclose(s->security);
  if (s->core) dlclose(s->core);
  memset(s, 0, sizeof(*s));
}

static int read_file(const char *path, u8 *bytes, size_t capacity, size_t *length)
{
  int fd = open(path, O_RDONLY);
  ssize_t got;
  if (fd < 0) return -1;
  got = read(fd, bytes, capacity);
  close(fd);
  if (got <= 0) return -1;
  *length = (size_t)got;
  return 0;
}

/* The preferred order lists the networks the user joined, best first. Taking
 * its head is the same decision airportd makes when it does associate. */
static int store_preferred_ssid(char *out, size_t size)
{
  static const char path[] =
      "/Library/Preferences/SystemConfiguration/com.apple.airport.preferences.plist";
  u8 bytes[64 * 1024];
  size_t length = 0;
  struct store s;
  int result = -1;
  if (read_file(path, bytes, sizeof(bytes), &length)) return -1;
  if (store_open(&s)) return -1;
  {
    void *data = s.data_create(NULL, bytes, (long)length);
    /* CFPropertyListCreateWithData takes the allocator first; the bytes follow. */
    void *plist = data ? s.plist_create(NULL, data, 0, NULL, NULL) : NULL;
    if (plist) {
      void *key = cf_string(&s, "PreferredOrder");
      const void *order = key ? s.dictionary_get(plist, key) : NULL;
      if (order && s.array_count(order) > 0) {
        const void *first = s.array_get(order, 0);
        if (first && s.string_get_c_string(first, out, (long)size, CF_UTF8)) result = 0;
      }
      if (key) s.release(key);
      s.release(plist);
    }
    if (data) s.release(data);
  }
  store_close(&s);
  return result;
}

/* macOS keeps the Wi-Fi passphrase as a generic-password item whose service is
 * "AirPort" and whose account is the SSID.  Reading it here means the driver
 * holds the credential only long enough to hand it to the supplicant, exactly
 * as a Settings-initiated join does. */
static int store_passphrase(const char *ssid, char *out, size_t size, int *status_out)
{
  struct store s;
  int result = -1;
  if (status_out) *status_out = -1;
  if (store_open(&s)) return -1;
  if (!s.security) {
    if (status_out) *status_out = -2;
    store_close(&s);
    return -1;
  }
  {
    void *(*dictionary_create)(const void *, long, const void *, const void *) = NULL;
    void (*dictionary_set)(void *, const void *, const void *) = NULL;
    const void *key_callbacks = dlsym(s.core, "kCFTypeDictionaryKeyCallBacks");
    const void *value_callbacks = dlsym(s.core, "kCFTypeDictionaryValueCallBacks");
    if (!sym_function(s.core, "CFDictionaryCreateMutable", &dictionary_create,
                      sizeof(dictionary_create)) &&
        !sym_function(s.core, "CFDictionarySetValue", &dictionary_set, sizeof(dictionary_set)) &&
        key_callbacks && value_callbacks) {
      void *dict = dictionary_create(NULL, 0, key_callbacks, value_callbacks);
      void *service = cf_string(&s, "AirPort");
      void *account = cf_string(&s, ssid);
      if (dict && service && account) {
        dictionary_set(dict, s.ksec_class, s.ksec_class_generic_password);
        dictionary_set(dict, s.ksec_attr_service, service);
        dictionary_set(dict, s.ksec_attr_account, account);
        dictionary_set(dict, s.ksec_return_data, s.kcf_boolean_true);
        dictionary_set(dict, s.ksec_match_limit, s.ksec_match_limit_one);
        {
          const void *secret = NULL;
          int sec_status = s.item_copy_matching(dict, &secret);
          if (status_out) *status_out = sec_status;
          if (!sec_status && secret) {
            long length = s.data_get_length(secret);
            const void *bytes = s.data_get_bytes(secret);
            if (bytes && length > 0 && (size_t)length < size) {
              memcpy(out, bytes, (size_t)length);
              out[length] = 0;
              result = 0;
            }
            s.release(secret);
          }
        }
      } else if (status_out) {
        *status_out = -4;
      }
      if (service) s.release(service);
      if (account) s.release(account);
      if (dict) s.release(dict);
    } else if (status_out) {
      *status_out = -3;
    }
  }
  store_close(&s);
  return result;
}

static int command(struct wpa_supplicant *supplicant, char *text, int network_id)
{
  size_t length = 0;
  char *reply = wpa_supplicant_ctrl_iface_process(supplicant, text, &length);
  int result = -1;
  if (reply) {
    if (network_id) {
      char *end;
      long id = strtol(reply, &end, 10);
      if (end != reply && end <= reply + length && id >= 0 && id <= INT_MAX) result = (int)id;
    } else if (length >= 2 && os_memcmp(reply, "OK", 2) == 0) {
      result = 0;
    }
    os_free(reply);
  } else if (!network_id && length == 2) {
    result = 0;
  }
  return result;
}

static int fixed_command(struct wpa_supplicant *supplicant, const char *text)
{
  char buffer[64];
  if (os_strlcpy(buffer, text, sizeof(buffer)) >= sizeof(buffer)) return -1;
  return command(supplicant, buffer, 0);
}

/* One profile, then select it.  The supplicant keeps only the active profile in
 * RAM, so removing the old one first also drops the previous SME, PMK and
 * handshake ownership. */
static int install_profile(struct wpa_supplicant *supplicant, const u8 *ssid, size_t ssid_length,
                           const u8 *bssid, const char *password, size_t password_length)
{
  char text[512] = "ADD_NETWORK";
  char ssid_hex[65];
  int id = command(supplicant, text, 1);
  if (id < 0) return -1;
  wpa_snprintf_hex(ssid_hex, sizeof(ssid_hex), ssid, ssid_length);
  os_snprintf(text, sizeof(text), "SET_NETWORK %d ssid %s", id, ssid_hex);
  if (command(supplicant, text, 0)) goto fail;
  if (bssid) {
    os_snprintf(text, sizeof(text), "SET_NETWORK %d bssid " MACSTR, id, MAC2STR(bssid));
    if (command(supplicant, text, 0)) goto fail;
  }
  os_snprintf(text, sizeof(text), "SET_NETWORK %d key_mgmt %s", id,
              password_length ? "WPA-PSK WPA-PSK-SHA256" : "NONE");
  if (command(supplicant, text, 0)) goto fail;
  if (password_length) {
    char encoded[4 * 64 + 1];
    if (password_length == 64) {
      os_memcpy(encoded, password, 64);
      encoded[64] = 0;
      os_snprintf(text, sizeof(text), "SET_NETWORK %d psk %s", id, encoded);
    } else {
      printf_encode(encoded, sizeof(encoded), (const u8 *)password, password_length);
      os_snprintf(text, sizeof(text), "SET_NETWORK %d psk \"%s\"", id, encoded);
    }
    {
      int result = command(supplicant, text, 0);
      forced_memzero(encoded, sizeof(encoded));
      forced_memzero(text, sizeof(text));
      if (result) goto fail;
    }
    os_snprintf(text, sizeof(text), "SET_NETWORK %d proto RSN", id);
    if (command(supplicant, text, 0)) goto fail;
    os_snprintf(text, sizeof(text), "SET_NETWORK %d ieee80211w 1", id);
    if (command(supplicant, text, 0)) goto fail;
  }
  os_snprintf(text, sizeof(text), "SET_NETWORK %d scan_ssid 1", id);
  if (command(supplicant, text, 0)) goto fail;
  os_snprintf(text, sizeof(text), "SELECT_NETWORK %d", id);
  if (!command(supplicant, text, 0)) return 0;
fail:
  forced_memzero(text, sizeof(text));
  os_snprintf(text, sizeof(text), "REMOVE_NETWORK %d", id);
  command(supplicant, text, 0);
  return -1;
}

static int join(struct wpa_supplicant *supplicant, const struct nw_control_view *event)
{
  size_t ssid_length, password_length, bssid_length;
  const u8 *ssid = nw_control_get(event, NW_CONTROL_ATTR_SSID, &ssid_length);
  const u8 *password = nw_control_get(event, NW_CONTROL_ATTR_PASSWORD, &password_length);
  const u8 *bssid = nw_control_get(event, NW_CONTROL_ATTR_BSSID, &bssid_length);
  if (!ssid || !ssid_length || ssid_length > 32 || password_length > 64 ||
      (password_length && password_length < 8) ||
      (bssid && (bssid_length != ETH_ALEN || is_zero_ether_addr(bssid) ||
                 is_multicast_ether_addr(bssid))))
    return -1;
  if (password_length == 64) {
    u8 psk[32];
    int invalid = hexstr2bin((const char *)password, psk, sizeof(psk));
    forced_memzero(psk, sizeof(psk));
    if (invalid) return -1;
  }
  /* A Settings join replaces whatever the supplicant holds: the user just chose
   * a different network, so the old SME, PMK and handshake ownership go first. */
  if (fixed_command(supplicant, "REMOVE_NETWORK all")) return -1;
  return install_profile(supplicant, ssid, ssid_length, bssid, (const char *)password,
                         password_length);
}

static int has_enabled_network(struct wpa_supplicant *supplicant)
{
  struct wpa_ssid *ssid;
  if (!supplicant->conf) return 0;
  for (ssid = supplicant->conf->ssid; ssid; ssid = ssid->next)
    if (ssid->disabled != 1) return 1;
  return 0;
}

int nw_supplicant_autoselect(void *context)
{
  struct wpa_supplicant *supplicant = context;
  char ssid[STORE_SSID_MAX], passphrase[STORE_PASSPHRASE_MAX];
  const char *text;
  size_t ssid_length = 0, passphrase_length = 0;
  int pref_rc = 0, sec_status = 0, result = -1;
  if (!supplicant || !supplicant->conf) return -1;
  /* Only the idle boot state qualifies.  A live or in-progress connection is
   * never touched. */
  if (supplicant->wpa_state != WPA_INACTIVE && supplicant->wpa_state != WPA_DISCONNECTED) {
    wpa_printf(MSG_WARNING, "sheng-wifi: autoselect skip state=%d", supplicant->wpa_state);
    return 0;
  }
  if (has_enabled_network(supplicant)) {
    wpa_printf(MSG_WARNING, "sheng-wifi: autoselect skip enabled=1 state=%d", supplicant->wpa_state);
    return 0;
  }
  if (nw_supplicant_preferred_ssid) {
    text = nw_supplicant_preferred_ssid();
    if (!text || os_strlcpy(ssid, text, sizeof(ssid)) >= sizeof(ssid)) {
      pref_rc = -1;
      wpa_printf(MSG_WARNING, "sheng-wifi: autoselect pref=%d", pref_rc);
      return -1;
    }
  } else if (store_preferred_ssid(ssid, sizeof(ssid))) {
    pref_rc = -1;
    wpa_printf(MSG_WARNING, "sheng-wifi: autoselect pref=%d", pref_rc);
    return -1;
  }
  ssid_length = os_strlen(ssid);
  if (!ssid_length || ssid_length > 32) {
    wpa_printf(MSG_WARNING, "sheng-wifi: autoselect invalid ssid_len=%zu", ssid_length);
    return -1;
  }
  if (nw_supplicant_passphrase_source) {
    text = nw_supplicant_passphrase_source(ssid);
    if (text && os_strlcpy(passphrase, text, sizeof(passphrase)) < sizeof(passphrase))
      passphrase_length = os_strlen(passphrase);
  } else if (!store_passphrase(ssid, passphrase, sizeof(passphrase), &sec_status)) {
    passphrase_length = os_strlen(passphrase);
  }
  if (passphrase_length && passphrase_length < 8) passphrase_length = 0;
  /* Only errSecItemNotFound (-25300) can indicate an open network; other
   * keychain failures must not install a bogus open profile. */
  if (!passphrase_length && !nw_supplicant_passphrase_source && sec_status != -25300) {
    wpa_printf(MSG_WARNING, "sheng-wifi: autoselect state=%d pref=%d ssid_len=%zu sec=%d pass_len=0 skip=1",
               supplicant->wpa_state, pref_rc, ssid_length, sec_status);
    forced_memzero(passphrase, sizeof(passphrase));
    forced_memzero(ssid, sizeof(ssid));
    return -1;
  }
  result = install_profile(supplicant, (const u8 *)ssid, ssid_length, NULL,
                           passphrase_length ? passphrase : NULL, passphrase_length);
  wpa_printf(MSG_WARNING, "sheng-wifi: autoselect state=%d pref=%d ssid_len=%zu sec=%d pass_len=%zu install=%d",
             supplicant->wpa_state, pref_rc, ssid_length, sec_status, passphrase_length, result);
  forced_memzero(passphrase, sizeof(passphrase));
  forced_memzero(ssid, sizeof(ssid));
  return result;
}

int nw_supplicant_request(void *context, const struct nw_control_view *event)
{
  struct wpa_supplicant *supplicant = context;
  int result = -1;
  switch (event->header.operation) {
  case NW_CONTROL_JOIN_REQUEST:
    result = join(supplicant, event);
    break;
  case NW_CONTROL_DISCONNECT_REQUEST:
    result = fixed_command(supplicant, "DISCONNECT");
    break;
  case NW_CONTROL_SCAN_REQUEST: {
    size_t length; const u8 *ssid = nw_control_get(event, NW_CONTROL_ATTR_SSID, &length);
    if (ssid && length && length <= 32) {
      char hex[65], text[80]; wpa_snprintf_hex(hex, sizeof(hex), ssid, length);
      os_snprintf(text, sizeof(text), "SCAN ssid %s", hex); result = command(supplicant, text, 0);
    } else result = fixed_command(supplicant, "SCAN");
    break;
  }
  case NW_CONTROL_POWER_REQUEST: {
    uint32_t state;
    if (nw_control_get_u32(event, NW_CONTROL_ATTR_OPERSTATE, &state)) break;
    wpa_printf(MSG_WARNING, "sheng-wifi: power=%u state=%d has_ssid=%d",
               state, supplicant->wpa_state, supplicant->current_ssid != NULL);
    if (!state) {
      /* Off really means off: drop the association and stop the SME. */
      result = fixed_command(supplicant, "DISCONNECT");
    } else if (supplicant->wpa_state == WPA_DISCONNECTED ||
               supplicant->wpa_state == WPA_INACTIVE) {
      /* Enabling the radio must not tear down a live connection.  An idle
       * supplicant that still holds a profile is nudged back into service; one
       * that holds nothing asks the system which network the user preferred. */
      if (supplicant->current_ssid) {
        result = fixed_command(supplicant, "REASSOCIATE");
      } else {
        nw_supplicant_autoselect(supplicant);
        result = 0;
      }
    } else {
      /* Already scanning, associating or connected: nothing to do. */
      result = 0;
    }
    break;
  }
  default:
    break;
  }
  if (result && event->header.operation == NW_CONTROL_JOIN_REQUEST)
    nw_sheng_report_request_failure(supplicant->drv_priv, event->header.operation, NW_CONTROL_INVALID);
  if (result && event->header.operation == NW_CONTROL_SCAN_REQUEST)
    nw_sheng_report_request_failure(supplicant->drv_priv, event->header.operation, NW_CONTROL_BUSY);
  return result;
}

void nw_supplicant_auth_failed(void *context, const char *reason)
{
  struct wpa_supplicant *supplicant = context;
  if (supplicant->driver && !os_strcmp(supplicant->driver->name, "sheng") &&
      (!os_strcmp(reason, "WRONG_KEY") || !os_strcmp(reason, "NO_PSK_AVAILABLE")))
    nw_sheng_report_auth_failure(supplicant->drv_priv);
}
