// SPDX-License-Identifier: MIT
// Adapted from UniXNU/UniXNU-sheng@1108068537d5396edb2c63b2f8c6f5b97b0a4bbc,
// package/BootWatchdogPolicy.c. Runs after writable Data + firmlinks mount,
// before /sbin/launchd exec, to write disabled.plist when disable-watchdogd=1.
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/sysproto.h>
#include <sys/fcntl.h>
#include <sys/stat.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
#include <sys/uio.h>
#include <sys/dirent.h>
#include <pexpert/pexpert.h>

/* vnode_if.h keeps this behind XNU_KERNEL_PRIVATE, which MakeInc.def defines
 * for the kernel build. A second identical prototype costs nothing and keeps
 * this file compiling if the record ever drops the define. */
extern errno_t VNOP_READDIR(vnode_t, struct uio *, int, int *, int *,
                            vfs_context_t);

static const char policy_head[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\"><dict>";
static const char policy_watchdogd[] =
    "<key>com.apple.watchdogd</key><true/>"
    "<key>com.apple.lskdd</key><true/>"
    "<key>com.apple.CSCSupportd</key><true/>"
    "<key>com.apple.mdmclient.daemon.runatboot</key><true/>";
static const char policy_tail[] = "</dict></plist>\n";

static void
clean_stale_network_interfaces(proc_t p, user_addr_t scratch)
{
    unsigned wifi = 0;
    if (!PE_parse_boot_argn("wifi", &wifi, sizeof(wifi)) || wifi < 5u) {
        return;
    }
    const char *plist = "/Library/Preferences/SystemConfiguration/NetworkInterfaces.plist";
    int32_t result = 0;
    if (copyout(plist, scratch, strlen(plist) + 1) != 0) {
        return;
    }
    struct open_args op = { .path = scratch, .flags = O_RDONLY, .mode = 0 };
    if (open(p, &op, &result) != 0 || result < 0) {
        return;
    }
    int fd = result;
    char buf[2048];
    struct read_args rd = { .fd = fd, .cbuf = scratch + 0x200, .nbyte = sizeof(buf) - 1 };
    user_ssize_t nread = 0;
    int rerr = read(p, &rd, &nread);
    struct close_args cl = { .fd = fd };
    (void)sys_close(p, &cl, &result);
    if (rerr != 0 || nread <= 0) {
        return;
    }
    if ((size_t)nread >= sizeof(buf)) {
        nread = (user_ssize_t)(sizeof(buf) - 1);
    }
    if (copyin(scratch + 0x200, buf, (size_t)nread) != 0) {
        return;
    }
    buf[nread] = '\0';
    const char *needle = "Tb710fuEthernet";
    const size_t nlen = strlen(needle);
    int found = 0;
    for (size_t i = 0; i + nlen <= (size_t)nread; ++i) {
        if (memcmp(buf + i, needle, nlen) == 0) {
            found = 1;
            break;
        }
    }
    if (!found) {
        return;
    }
    if (copyout(plist, scratch, strlen(plist) + 1) != 0) {
        return;
    }
    struct unlink_args ua = { .path = scratch };
    int uerr = unlink(p, &ua, &result);
    printf("TB710FU boot-policy: removed stale NetworkInterfaces.plist (Tb710fuEthernet -> en0 WifiNet) status=%d\n", uerr);
}

/* -------------------------------------------------------------------------
 * Wi-Fi auto-join repair.
 *
 * Two separate defects keep the saved network from coming back by itself:
 *
 *  1. The Tb710fuEthernet -> Tb710fuWifiNet migration left the en0
 *     NetworkService typed as "Ethernet". NetworkInterfaces.plist already names
 *     en0 as IEEE80211 / Wi-Fi, so configd rebuilds a correct service once the
 *     stale preferences.plist is gone. That is the same repair this file already
 *     applies to NetworkInterfaces.plist, and it has to run before launchd
 *     because configd rewrites the file from memory afterwards.
 *
 *  2. airportd auto-joins by walking PreferredOrder in
 *     com.apple.airport.preferences.plist. The list is empty here because every
 *     association so far was started by the kernel, never by the daemon itself,
 *     so the daemon has nothing to walk. Fill it from the saved networks.
 *
 * The saved-network store is a binary plist whose dictionary key is the literal
 * string "wifi.network.ssid." followed by the SSID. A bplist ASCII string of 15
 * or more bytes is encoded as 0x5F, an int marker 0x10, then the byte length, so
 * the SSID length is exactly length - 18 and no printable-run guessing is
 * needed. Anything else is treated as an unexpected layout and left alone.
 * ------------------------------------------------------------------------- */
#define TB710FU_BOOTP_FILE_MAX 16384
#define TB710FU_BOOTP_SSID_MARK "wifi.network.ssid."
#define TB710FU_BOOTP_SSID_SKIP (sizeof(TB710FU_BOOTP_SSID_MARK) - 1)

static char gBootPolicySource[TB710FU_BOOTP_FILE_MAX];
static char gBootPolicyTarget[TB710FU_BOOTP_FILE_MAX];

static const char *
boot_policy_find(const char *hay, size_t hay_len, const char *needle)
{
    const size_t nlen = strlen(needle);
    if (!nlen || hay_len < nlen) {
        return NULL;
    }
    for (size_t i = 0; i + nlen <= hay_len; ++i) {
        if (memcmp(hay + i, needle, nlen) == 0) {
            return hay + i;
        }
    }
    return NULL;
}

static size_t
boot_policy_read(proc_t p, user_addr_t scratch, const char *path, char *dst, size_t cap)
{
    if (copyout(path, scratch, strlen(path) + 1) != 0) {
        return 0;
    }
    int32_t result = 0;
    struct open_args op = { .path = scratch, .flags = O_RDONLY, .mode = 0 };
    if (open(p, &op, &result) != 0 || result < 0) {
        return 0;
    }
    int fd = result;
    size_t total = 0;
    while (total < cap) {
        size_t want = cap - total;
        if (want > 0x1f0) {
            want = 0x1f0;
        }
        struct read_args rd = { .fd = fd, .cbuf = scratch + 0x200, .nbyte = want };
        user_ssize_t nread = 0;
        if (read(p, &rd, &nread) != 0 || nread <= 0) {
            break;
        }
        if (copyin(scratch + 0x200, dst + total, (size_t)nread) != 0) {
            break;
        }
        total += (size_t)nread;
        if ((size_t)nread < want) {
            break;
        }
    }
    struct close_args cl = { .fd = fd };
    (void)sys_close(p, &cl, &result);
    return total;
}

static int
boot_policy_write(proc_t p, user_addr_t scratch, const char *path, const char *src, size_t len)
{
    if (copyout(path, scratch, strlen(path) + 1) != 0) {
        return -1;
    }
    int32_t result = 0;
    struct open_args op = {
        .path = scratch,
        .flags = O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW,
        .mode = 0644,
    };
    if (open(p, &op, &result) != 0 || result < 0) {
        return -1;
    }
    int fd = result;
    size_t sent = 0;
    while (sent < len) {
        size_t piece = len - sent;
        if (piece > 0x1f0) {
            piece = 0x1f0;
        }
        if (copyout(src + sent, scratch + 0x200, piece) != 0) {
            break;
        }
        struct write_args wr = { .fd = fd, .cbuf = scratch + 0x200, .nbyte = piece };
        user_ssize_t written = 0;
        if (write(p, &wr, &written) != 0 || written != (user_ssize_t)piece) {
            break;
        }
        sent += piece;
    }
    struct fchown_args owner = { .fd = fd, .uid = 0, .gid = 0 };
    struct fchmod_args mode = { .fd = fd, .mode = 0644 };
    struct fsync_args sync = { .fd = fd };
    int error = sent == len ? fchown(p, &owner, &result) : EIO;
    if (!error) error = fchmod(p, &mode, &result);
    if (!error) error = fsync(p, &sync, &result);
    struct close_args cl = { .fd = fd };
    const int close_error = sys_close(p, &cl, &result);
    return error ? error : close_error;
}

static int
boot_policy_replace(proc_t p, user_addr_t scratch, const char *path, const char *temp,
                    const char *src, size_t len)
{
    int error = boot_policy_write(p, scratch, temp, src, len);
    if (!error) error = copyout(temp, scratch, strlen(temp) + 1);
    if (!error) error = copyout(path, scratch + 0x200, strlen(path) + 1);
    if (!error) {
        int32_t result = 0;
        struct rename_args mv = { .from = scratch, .to = scratch + 0x200 };
        error = rename(p, &mv, &result);
    }
    return error;
}

/* The saved SSID as the store spells it, or 0 when the layout is not the one
 * this repair understands. */
static size_t
boot_policy_saved_ssid(const char *data, size_t len, char *ssid, size_t cap)
{
    const size_t skip = TB710FU_BOOTP_SSID_SKIP;
    for (size_t i = 0; i + skip < len; ++i) {
        if (memcmp(data + i, TB710FU_BOOTP_SSID_MARK, skip) != 0) {
            continue;
        }
        if (i < 3 || (unsigned char)data[i - 3] != 0x5f ||
            (unsigned char)data[i - 2] != 0x10) {
            continue;
        }
        const size_t total = (unsigned char)data[i - 1];
        if (total <= skip || total - skip > cap || i + total > len) {
            continue;
        }
        const size_t name_len = total - skip;
        memcpy(ssid, data + i + skip, name_len);
        return name_len;
    }
    return 0;
}

/* configd 585b7f2, SCNetworkInterface.c: _SCNetworkInterfaceCreateWithEntity
 * maps Type=Ethernet plus Hardware=AirPort to SCNetworkInterfaceType IEEE80211.
 * Repair the on-disk entity types written by 1471d42 and abc02c6. */
#define TB710FU_BOOTP_MAX_EDITS 4

struct boot_policy_edit {
    size_t at;
    size_t old_len;
    const char *text;
    size_t text_len;
};

static const char *
boot_policy_skip_space(const char *cursor, const char *end)
{
    while (cursor < end && (*cursor == ' ' || *cursor == '\t' || *cursor == '\n' ||
                            *cursor == '\r')) {
        ++cursor;
    }
    return cursor;
}

static const char *
boot_policy_xml_value(const char *start, const char *end, const char *key)
{
    const char *at = boot_policy_find(start, (size_t)(end - start), key);
    return at ? boot_policy_skip_space(at + strlen(key), end) : end;
}

static bool
boot_policy_xml_matches(const char *value, const char *end, const char *tag)
{
    const size_t n = strlen(tag);
    return (size_t)(end - value) >= n && memcmp(value, tag, n) == 0;
}

static void
repair_wifi_service(proc_t p, user_addr_t scratch)
{
    unsigned wifi = 0;
    if (!PE_parse_boot_argn("wifi", &wifi, sizeof(wifi)) || wifi < 5u) {
        return;
    }
    const char *path = "/Library/Preferences/SystemConfiguration/preferences.plist";
    const size_t len = boot_policy_read(p, scratch, path, gBootPolicySource,
                                       sizeof(gBootPolicySource));
    if (!len) {
        printf("TB710FU boot-policy: preferences.plist absent, configd builds the Wi-Fi service\n");
        return;
    }
    if (len == sizeof(gBootPolicySource)) {
        printf("TB710FU boot-policy: preferences.plist larger than this repair reads, left alone\n");
        return;
    }
    const char *end = gBootPolicySource + len;
    static const char ethernet_tag[] = "<string>Ethernet</string>";
    static const char *const wrong_tags[] = {
        "<string>Wi-Fi</string>",
        "<string>IEEE80211</string>",
    };

    struct boot_policy_edit edits[TB710FU_BOOTP_MAX_EDITS];
    size_t edit_count = 0;
    const char *cursor = gBootPolicySource;
    while (cursor < end && edit_count < TB710FU_BOOTP_MAX_EDITS) {
        const char *dict = boot_policy_xml_value(cursor, end, "<key>Interface</key>");
        if (dict == end) break;
        cursor = dict;
        if (!boot_policy_xml_matches(dict, end, "<dict>")) continue;
        const char *start = dict + sizeof("<dict>") - 1;
        const char *limit = boot_policy_find(start, (size_t)(end - start), "</dict>");
        if (!limit) break;
        cursor = limit + sizeof("</dict>") - 1;
        if (boot_policy_find(start, (size_t)(limit - start), "<dict>")) continue;
        if (!boot_policy_xml_matches(boot_policy_xml_value(start, limit, "<key>DeviceName</key>"),
                                     limit, "<string>en0</string>") ||
            !boot_policy_xml_matches(boot_policy_xml_value(start, limit, "<key>Hardware</key>"),
                                     limit, "<string>AirPort</string>")) continue;
        const char *value = boot_policy_xml_value(start, limit, "<key>Type</key>");
        size_t old_len = 0;
        for (size_t w = 0; w < sizeof(wrong_tags) / sizeof(wrong_tags[0]); ++w) {
            const size_t wrong_len = strlen(wrong_tags[w]);
            if (boot_policy_xml_matches(value, limit, wrong_tags[w])) {
                old_len = wrong_len;
                break;
            }
        }
        if (!old_len) {
            continue;
        }
        edits[edit_count].at = (size_t)(value - gBootPolicySource);
        edits[edit_count].old_len = old_len;
        edits[edit_count].text = ethernet_tag;
        edits[edit_count].text_len = sizeof(ethernet_tag) - 1;
        ++edit_count;
    }
    if (!edit_count) {
        return;
    }
    size_t out_len = len;
    for (size_t e = 0; e < edit_count; ++e) {
        out_len += edits[e].text_len - edits[e].old_len;
    }
    if (out_len > sizeof(gBootPolicyTarget)) {
        printf("TB710FU boot-policy: preferences.plist too large to repair\n");
        return;
    }
    size_t src = 0;
    size_t dst = 0;
    for (size_t e = 0; e < edit_count; ++e) {
        const size_t keep = edits[e].at - src;
        memcpy(gBootPolicyTarget + dst, gBootPolicySource + src, keep);
        dst += keep;
        memcpy(gBootPolicyTarget + dst, edits[e].text, edits[e].text_len);
        dst += edits[e].text_len;
        src = edits[e].at + edits[e].old_len;
    }
    memcpy(gBootPolicyTarget + dst, gBootPolicySource + src, len - src);
    dst += len - src;
    /* Keep a copy so the previous configuration can be restored by hand if the
     * rewritten one turns out wrong. The write below only happens once that copy
     * is on disk, so a failed backup leaves the boot working as before. */
    const char *backup = "/Library/Preferences/SystemConfiguration/preferences.plist.tb710fu-before-entity-repair";
    if (boot_policy_write(p, scratch, backup, gBootPolicySource, len) != 0) {
        printf("TB710FU boot-policy: preferences.plist backup failed, stale service kept\n");
        return;
    }
    const char *temp = "/Library/Preferences/SystemConfiguration/.tb710fu-preferences.tmp";
    if (boot_policy_replace(p, scratch, path, temp, gBootPolicyTarget, dst) != 0) {
        printf("TB710FU boot-policy: preferences.plist write failed, stale service kept\n");
        return;
    }
    printf("TB710FU boot-policy: repaired %zu en0 AirPort service entity type(s) (%zu bytes)\n",
           edit_count, dst);
}

static void
seed_preferred_order(proc_t p, user_addr_t scratch)
{
    unsigned wifi = 0;
    if (!PE_parse_boot_argn("wifi", &wifi, sizeof(wifi)) || wifi < 5u) {
        return;
    }
    const char *known = "/Library/Preferences/com.apple.wifi.known-networks.plist";
    const size_t known_len = boot_policy_read(p, scratch, known, gBootPolicySource,
                                              sizeof(gBootPolicySource));
    if (!known_len) {
        printf("TB710FU boot-policy: no saved Wi-Fi network, preferred order left empty\n");
        return;
    }
    if (known_len == sizeof(gBootPolicySource)) {
        printf("TB710FU boot-policy: saved network store larger than this repair reads\n");
        return;
    }
    char ssid[33] = { 0 };
    const size_t ssid_len = boot_policy_saved_ssid(gBootPolicySource, known_len, ssid, 32);
    if (!ssid_len) {
        printf("TB710FU boot-policy: saved network store has no ssid key this build reads\n");
        return;
    }
    const char *prefs = "/Library/Preferences/SystemConfiguration/com.apple.airport.preferences.plist";
    const size_t prefs_len = boot_policy_read(p, scratch, prefs, gBootPolicySource,
                                              sizeof(gBootPolicySource));
    if (!prefs_len) {
        printf("TB710FU boot-policy: airport preferences unreadable, preferred order left empty\n");
        return;
    }
    if (prefs_len == sizeof(gBootPolicySource)) {
        printf("TB710FU boot-policy: airport preferences larger than this repair reads\n");
        return;
    }
    const char *key = "<key>PreferredOrder</key>";
    const char *at = boot_policy_find(gBootPolicySource, prefs_len, key);
    if (!at) {
        printf("TB710FU boot-policy: airport preferences carry no PreferredOrder key\n");
        return;
    }
    const char *end = gBootPolicySource + prefs_len;
    const char *empty = at + strlen(key);
    while (empty < end && (*empty == ' ' || *empty == '\t' || *empty == '\n' || *empty == '\r')) {
        ++empty;
    }
    const char *empty_tag = "<array/>";
    const size_t empty_len = strlen(empty_tag);
    if ((size_t)(end - empty) < empty_len || memcmp(empty, empty_tag, empty_len) != 0) {
        printf("TB710FU boot-policy: preferred order has no empty array to seed\n");
        return;
    }
    const char *open_tag = "<array><string>";
    const char *close_tag = "</string></array>";
    // Each byte of the ASCII bplist key expands to at most five XML bytes.
    char insert[sizeof("<array><string></string></array>") + (sizeof(ssid) - 1) * 5];
    size_t used = strlen(open_tag);
    memcpy(insert, open_tag, used);
    for (size_t i = 0; i < ssid_len; ++i) {
        const unsigned char c = (unsigned char)ssid[i];
        if (c < ' ' || c > '~') {
            printf("TB710FU boot-policy: saved Wi-Fi name is outside the supported ASCII range\n");
            return;
        }
        const char *entity = c == '&' ? "&amp;" : c == '<' ? "&lt;" : c == '>' ? "&gt;" : NULL;
        if (entity) {
            const size_t entity_len = strlen(entity);
            memcpy(insert + used, entity, entity_len);
            used += entity_len;
        } else {
            insert[used++] = (char)c;
        }
    }
    memcpy(insert + used, close_tag, strlen(close_tag));
    used += strlen(close_tag);

    const size_t head = (size_t)(empty - gBootPolicySource);
    const size_t tail_at = head + empty_len;
    if (tail_at > prefs_len || head + used + (prefs_len - tail_at) > sizeof(gBootPolicyTarget)) {
        printf("TB710FU boot-policy: airport preferences too large to repair\n");
        return;
    }
    memcpy(gBootPolicyTarget, gBootPolicySource, head);
    memcpy(gBootPolicyTarget + head, insert, used);
    memcpy(gBootPolicyTarget + head + used, gBootPolicySource + tail_at, prefs_len - tail_at);
    const size_t out_len = head + used + (prefs_len - tail_at);
    if (boot_policy_write(p, scratch, prefs, gBootPolicyTarget, out_len) != 0) {
        printf("TB710FU boot-policy: airport preferences write failed\n");
        return;
    }
    printf("TB710FU boot-policy: preferred Wi-Fi network \"%s\" added to the airport order\n", ssid);
}

static const char bt_power_agent_plist[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\"><dict>\n"
    "<key>Label</key><string>org.unixnu.tb710fu.bt-power</string>\n"
    "<key>LimitLoadToSessionType</key><array><string>LoginWindow</string><string>Aqua</string></array>\n"
    "<key>ProgramArguments</key><array>\n"
    "<string>/bin/sh</string><string>-c</string>\n"
    "<string>i=0; while [ ! -c /dev/cu.BLTH ] &amp;&amp; [ $i -lt 40 ]; do /bin/sleep 1; i=$((i+1)); done; "
    "[ -c /dev/cu.BLTH ] &amp;&amp; /usr/bin/osascript -l JavaScript -e "
    "'ObjC.import(\"IOBluetooth\"); ObjC.bindFunction(\"IOBluetoothPreferenceSetControllerPowerState\",[\"void\",[\"int\"]]); $.IOBluetoothPreferenceSetControllerPowerState(1);'</string>\n"
    "</array>\n"
    "<key>RunAtLoad</key><true/>\n"
    "</dict></plist>\n";

static void
install_bt_power_agent(proc_t p, user_addr_t scratch)
{
    unsigned bt = 0;
    if (!PE_parse_boot_argn("bt", &bt, sizeof(bt)) || bt < 4u) {
        return;
    }
    int32_t result = 0;
    const char *dir = "/Library/LaunchAgents";
    const char *path = "/Library/LaunchAgents/org.unixnu.tb710fu.bt-power.plist";
    if (copyout(dir, scratch, strlen(dir) + 1) == 0) {
        struct mkdir_args md = { .path = scratch, .mode = 0755 };
        (void)mkdir(p, &md, &result);
    }
    if (copyout(path, scratch, strlen(path) + 1) != 0) {
        return;
    }
    struct open_args op = {
        .path = scratch,
        .flags = O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW,
        .mode = 0644,
    };
    int err = open(p, &op, &result);
    if (err != 0 || result < 0) {
        printf("TB710FU boot-policy: bt-power agent open failed (%d)\n", err);
        return;
    }
    int fd = result;
    size_t total = strlen(bt_power_agent_plist);
    for (size_t sent = 0; sent < total;) {
        size_t piece = total - sent < 0x1f0 ? total - sent : 0x1f0;
        if (copyout(bt_power_agent_plist + sent, scratch + 0x200, piece) != 0) {
            break;
        }
        struct write_args wr = { .fd = fd, .cbuf = scratch + 0x200, .nbyte = piece };
        user_ssize_t written = 0;
        if (write(p, &wr, &written) != 0 || written != (user_ssize_t)piece) {
            break;
        }
        sent += piece;
    }
    struct fchown_args owner = { .fd = fd, .uid = 0, .gid = 0 };
    (void)fchown(p, &owner, &result);
    struct fchmod_args mode = { .fd = fd, .mode = 0644 };
    (void)fchmod(p, &mode, &result);
    struct fsync_args sync = { .fd = fd };
    (void)fsync(p, &sync, &result);
    struct close_args cl = { .fd = fd };
    (void)sys_close(p, &cl, &result);
    printf("TB710FU boot-policy: installed bt-power LaunchAgent (%zu bytes)\n", total);
}

/* v91 launched watchdogd even after writing the pre-launch override.
 * Ask the running system domain to unload the job for this boot. The
 * existing kernel guard still covers exits before launchctl can run. */
static const char watchdog_bootout_plist[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<plist version=\"1.0\"><dict>"
    "<key>Label</key><string>org.unixnu.tb710fu.watchdog-bootout</string>"
    "<key>RunAtLoad</key><true/>"
    "<key>ProgramArguments</key><array>"
    "<string>/bin/sh</string><string>-c</string>"
    "<string>args=$(/usr/sbin/sysctl -n kern.bootargs) || exit 1; "
    "case \" $args \" in *\" disable-watchdogd=1 \"*) ;; *) exit 0;; esac; "
    "output=$(/bin/launchctl bootout system/com.apple.watchdogd 2&gt;&amp;1); rc=$?; "
    "/usr/bin/logger -t tb710fu-watchdog \"bootout status=$rc $output\"; exit \"$rc\"</string>"
    "</array></dict></plist>\n";

static void
install_watchdog_bootout(proc_t p, user_addr_t scratch)
{
    const char *dir = "/Library/LaunchDaemons";
    const char *path = "/Library/LaunchDaemons/org.unixnu.tb710fu.watchdog-bootout.plist";
    const char *temp = "/Library/LaunchDaemons/.tb710fu-watchdog-bootout.tmp";
    int32_t result = 0;
    int error = copyout(dir, scratch, strlen(dir) + 1);
    if (!error) {
        struct mkdir_args md = { .path = scratch, .mode = 0755 };
        error = mkdir(p, &md, &result);
        if (error == EEXIST) error = 0;
    }
    if (!error) {
        error = boot_policy_replace(p, scratch, path, temp, watchdog_bootout_plist,
                                    sizeof(watchdog_bootout_plist) - 1);
    }
    printf("TB710FU boot-policy: watchdogd bootout job install status=%d\n", error);
}

volatile int tb710fu_watchdog_policy_status = -1;

static int
append_job(char *policy, size_t cap, const char **cursor)
{
    const char *p = *cursor;
    while (*p == ',') {
        ++p;
    }
    if (!*p) {
        *cursor = p;
        return 0;
    }
    const char *start = p;
    while (*p && *p != ',') {
        char ch = *p;
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') || ch == '.' || ch == '-' || ch == '_')) {
            return EINVAL;
        }
        ++p;
    }
    size_t len = (size_t)(p - start);
    if (!len || len > 120) {
        return EINVAL;
    }
    char label[128];
    memcpy(label, start, len);
    label[len] = '\0';
    if (strlcat(policy, "<key>", cap) >= cap ||
        strlcat(policy, label, cap) >= cap ||
        strlcat(policy, "</key><true/>", cap) >= cap) {
        return ENAMETOOLONG;
    }
    *cursor = p;
    return 0;
}

static void
probe_path(proc_t p, user_addr_t scratch, const char *path)
{
    int32_t result = 0;
    if (copyout(path, scratch, strlen(path) + 1) != 0) {
        return;
    }
    struct open_args op = { .path = scratch, .flags = O_RDONLY, .mode = 0 };
    int err = open(p, &op, &result);
    if (err == 0 && result >= 0) {
        struct close_args cl = { .fd = result };
        (void)sys_close(p, &cl, &result);
    }
    printf("TB710FU boot-policy: open %s -> %d\n", path, err);
}

int
native_boot_watchdog_policy_apply(proc_t p, user_addr_t scratch)
{
    unsigned enabled = 0;
    char jobs[256] = { 0 };
    PE_parse_boot_argn("disable-watchdogd", &enabled, sizeof(enabled));
    PE_parse_boot_arg_str("disable-jobs", jobs, sizeof(jobs));

    /* Non-fatal P0-5 diagnostic: verify Preboot & Cryptexes/OS visibility before launchd. */
    probe_path(p, scratch, "/System/Volumes/Preboot/Cryptexes/OS");
    probe_path(p, scratch, "/System/Volumes/Preboot/84581E99-85BE-4957-AC53-2947E887B3E4");
    clean_stale_network_interfaces(p, scratch);
    repair_wifi_service(p, scratch);
    seed_preferred_order(p, scratch);
    install_bt_power_agent(p, scratch);
    if (enabled == 1u) install_watchdog_bootout(p, scratch);

    if (!enabled && !jobs[0]) {
        tb710fu_watchdog_policy_status = 0;
        return 0;
    }

    char policy[2048];
    policy[0] = '\0';
    strlcat(policy, policy_head, sizeof(policy));
    if (enabled) {
        strlcat(policy, policy_watchdogd, sizeof(policy));
    }
    int error = 0;
    for (const char *c = jobs; *c;) {
        if ((error = append_job(policy, sizeof(policy), &c)) != 0) {
            tb710fu_watchdog_policy_status = error;
            printf("TB710FU boot-policy: invalid disable-jobs (%d)\n", error);
            return error;
        }
    }
    strlcat(policy, policy_tail, sizeof(policy));

    int32_t result = 0;
    int fd = -1;
    const char *directory = "/private/var/db/com.apple.xpc.launchd";
    const char *path = "/private/var/db/com.apple.xpc.launchd/disabled.plist";
    if ((error = copyout(directory, scratch, strlen(directory) + 1)) != 0) {
        goto done;
    }
    struct mkdir_args md = { .path = scratch, .mode = 0755 };
    error = mkdir(p, &md, &result);
    if (error && error != EEXIST) {
        goto done;
    }
    if ((error = copyout(path, scratch, strlen(path) + 1)) != 0) {
        goto done;
    }
    struct open_args op = {
        .path = scratch,
        .flags = O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW,
        .mode = 0644,
    };
    if ((error = open(p, &op, &result)) != 0) {
        goto done;
    }
    fd = result;
    for (size_t sent = 0, policy_len = strlen(policy); sent < policy_len;) {
        size_t piece = policy_len - sent < 0x1f0 ? policy_len - sent : 0x1f0;
        if ((error = copyout(policy + sent, scratch + 0x200, piece)) != 0) {
            goto done;
        }
        struct write_args wr = { .fd = fd, .cbuf = scratch + 0x200, .nbyte = piece };
        user_ssize_t written = 0;
        if ((error = write(p, &wr, &written)) != 0) {
            goto done;
        }
        if (written != (user_ssize_t)piece) {
            error = EIO;
            goto done;
        }
        sent += piece;
    }
    struct fchown_args owner = { .fd = fd, .uid = 0, .gid = 0 };
    if ((error = fchown(p, &owner, &result)) != 0) {
        goto done;
    }
    struct fchmod_args mode = { .fd = fd, .mode = 0644 };
    if ((error = fchmod(p, &mode, &result)) != 0) {
        goto done;
    }
    struct fsync_args sync = { .fd = fd };
    if ((error = fsync(p, &sync, &result)) != 0) {
        goto done;
    }
    struct fstat64_args sa = { .fd = fd, .ub = scratch + 0x800 };
    struct stat64 st = { 0 };
    if ((error = sys_fstat64(p, &sa, &result)) != 0 ||
        (error = copyin(sa.ub, &st, sizeof(st))) != 0) {
        goto done;
    }
    if (st.st_uid != 0 || st.st_gid != 0 || !S_ISREG(st.st_mode) ||
        (st.st_mode & 0777) != 0644 || st.st_size != (off_t)strlen(policy)) {
        error = EINVAL;
    }
done:
    if (fd >= 0) {
        struct close_args cl = { .fd = fd };
        int e = sys_close(p, &cl, &result);
        if (!error) {
            error = e;
        }
    }
    if (!error) {
        const char *marker = "/private/var/db/com.apple.xpc.launchd/disabled.migrated";
        error = copyout(marker, scratch, strlen(marker) + 1);
        if (!error) {
            struct open_args mark = {
                .path = scratch,
                .flags = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW,
                .mode = 0644,
            };
            error = open(p, &mark, &result);
            if (!error) {
                struct close_args cl = { .fd = result };
                error = sys_close(p, &cl, &result);
            } else if (error == EEXIST) {
                error = 0;
            }
        }
    }
    tb710fu_watchdog_policy_status = error;
    printf("TB710FU boot-policy: disable-watchdogd=%u status=%d\n", enabled, error);
    if (!error && enabled == 1u) {
        /* The plist only gates launchd's job import; pl45b showed the job still ran
         * (exec pid 84/239 watchdogd) and its brk #1 exit panicked the kernel. The
         * kernel side of the same boot argument (patch 0050) is what keeps that exit
         * from becoming a panic, so report both halves in one place. */
        printf("TB710FU boot-policy: launchd override written; kernel watchdogd exit guard armed\n");
    }
    return error;
}

extern task_t proc_task(proc_t);
extern int get_task_numacts(task_t);
extern uint64_t get_task_phys_footprint(task_t);
extern volatile uint32_t native_aes_kat_status __attribute__((weak_import));
extern volatile uint32_t native_aes_registered __attribute__((weak_import));
extern volatile uint32_t native_aes_completed __attribute__((weak_import));
extern volatile uint32_t native_aes_nonce_key_uses __attribute__((weak_import));

void
tb710fu_dump_procs(void)
{
    unsigned count = 0;
    printf("TB710FU PS: begin watchdog_policy=%d aes_kat=%u aes_reg=%u aes_done=%u aes_nonce=%u\n",
           tb710fu_watchdog_policy_status,
           &native_aes_kat_status ? native_aes_kat_status : 0u,
           &native_aes_registered ? native_aes_registered : 0u,
           &native_aes_completed ? native_aes_completed : 0u,
           &native_aes_nonce_key_uses ? native_aes_nonce_key_uses : 0u);
    for (int pid = 1; pid <= 256; ++pid) {
        proc_t p = proc_find(pid);
        if (p != PROC_NULL) {
            char name[32] = { 0 };
            proc_name(pid, name, (int)sizeof(name));
            task_t t = proc_task(p);
            int threads = t ? get_task_numacts(t) : -1;
            uint64_t fp = t ? get_task_phys_footprint(t) : 0;
            printf("TB710FU PS: pid=%d ppid=%d name=%s thr=%d fp=%llu\n",
                   pid, proc_ppid(p), name, threads,
                   (unsigned long long)fp);
            proc_rele(p);
            ++count;
        }
    }
    printf("TB710FU PS: end count=%u\n", count);
}

/* ---------------------------------------------------------------------------
 * COM5 debug shell: read-only VFS verbs.
 *
 * These run inside cdc_worker, a kernel thread created by
 * kernel_thread_start_priority whose current_proc() is kernproc. There is no
 * uthread behind it, so vfs_context_current() can resolve to a NULL BSD thread
 * info; every call here therefore passes vfs_context_kernel() explicitly, which
 * is the same context bsd_init.c uses for its own kernel-thread vnode lookup.
 *
 * Only one worker calls these, so the transfer buffers are plain file static
 * arrays instead of kalloc_data: fewer symbols to depend on, and no failure path
 * that could leave a page behind.
 * ------------------------------------------------------------------------- */
#define TB710FU_SHELL_PATH_MAX 256
#define TB710FU_SHELL_LS_BYTES 5120
#define TB710FU_SHELL_LS_ENTRIES 96
#define TB710FU_SHELL_CAT_BYTES 4096
#define TB710FU_SHELL_TAIL_BYTES 8192

static uint8_t gShellLsBuf[TB710FU_SHELL_LS_BYTES];
/* cat and tail share one buffer: the same single worker drives both verbs and
 * neither is re-entrant, so a separate array would only add BSS. The extra 512
 * bytes are the read window tail can overshoot by after it aligns its offset
 * down to a sector; without them the newest sector would be left unread. */
static char gShellCatBuf[TB710FU_SHELL_TAIL_BYTES + 512];

static const char
*shell_type(enum vtype type)
{
    switch (type) {
    case VREG: return "reg";
    case VDIR: return "dir";
    case VLNK: return "lnk";
    case VBLK: return "blk";
    case VCHR: return "chr";
    case VSOCK: return "sock";
    case VFIFO: return "fifo";
    case VSTR: return "str";
    case VCPLX: return "cplx";
    case VBAD: return "bad";
    default: return "non";
    }
}

/* Resolves an absolute path to a vnode with an iocount held. The caller owns
 * vnode_put() on success and nothing on failure. */
static int
shell_lookup(const char *path, vnode_t *vpp, vfs_context_t *ctxp)
{
    *vpp = NULL;
    if (path == NULL || path[0] != '/') {
        printf("TB710FU SHELL: an absolute path is required\n");
        return EINVAL;
    }
    if (strlen(path) >= TB710FU_SHELL_PATH_MAX) {
        printf("TB710FU SHELL: path too long (max %d)\n", TB710FU_SHELL_PATH_MAX - 1);
        return ENAMETOOLONG;
    }
    *ctxp = vfs_context_kernel();
    errno_t error = vnode_lookup(path, 0, vpp, *ctxp);
    if (error != 0 || *vpp == NULL) {
        *vpp = NULL;
        printf("TB710FU SHELL: lookup %s -> %d\n", path, (int)error);
        return error != 0 ? (int)error : ENOENT;
    }
    return 0;
}

/* VNOP_READDIR into one bounded transfer buffer. A directory with more entries
 * than fit (or than the display cap) reports itself truncated instead of
 * looping: the shell is a diagnostic, not a filesystem browser. */
int
tb710fu_shell_ls(const char *path)
{
    vnode_t vp = NULL;
    vfs_context_t ctx = NULL;
    int error = shell_lookup(path, &vp, &ctx);
    if (error) {
        return error;
    }
    if (!vnode_isdir(vp)) {
        printf("TB710FU LS: %s is not a directory (%s)\n", path, shell_type(vnode_vtype(vp)));
        vnode_put(vp);
        return ENOTDIR;
    }
    uio_t uio = uio_create(1, 0, UIO_SYSSPACE, UIO_READ);
    if (uio == NULL) {
        vnode_put(vp);
        printf("TB710FU LS: %s uio_create failed\n", path);
        return ENOMEM;
    }
    (void)uio_addiov(uio, (user_addr_t)(uintptr_t)gShellLsBuf, sizeof(gShellLsBuf));
    int eofflag = 0, numdirent = 0;
    error = (int)VNOP_READDIR(vp, uio, 0, &eofflag, &numdirent, ctx);
    user_ssize_t resid = uio_resid(uio);
    uio_free(uio);
    vnode_put(vp);
    if (error != 0 || resid < 0) {
        printf("TB710FU LS: %s readdir -> %d\n", path, error);
        return error != 0 ? error : EIO;
    }
    /* d_reclen/d_namlen are the only authority here: the FS packs records of
     * whatever size it likes into the buffer, and a zero-length record would
     * otherwise spin forever. */
    const unsigned header = (unsigned)(sizeof(struct dirent) -
                                       sizeof(((struct dirent *)0)->d_name));
    const unsigned used = (unsigned)(sizeof(gShellLsBuf) - (size_t)resid);
    unsigned offset = 0, count = 0;
    while (offset + header + 1u <= used) {
        struct dirent *entry = (struct dirent *)(void *)(gShellLsBuf + offset);
        if (entry->d_reclen < header + 1u || entry->d_reclen > used - offset ||
            entry->d_namlen + 1u > entry->d_reclen - header) {
            printf("TB710FU LS: %s malformed entry at %u (reclen=%u namlen=%u)\n",
                   path, offset, (unsigned)entry->d_reclen, (unsigned)entry->d_namlen);
            break;
        }
        if (count >= TB710FU_SHELL_LS_ENTRIES) {
            printf("TB710FU LS: %s truncated after %u entries\n", path,
                   (unsigned)TB710FU_SHELL_LS_ENTRIES);
            break;
        }
        char name[sizeof(((struct dirent *)0)->d_name)];
        memcpy(name, entry->d_name, entry->d_namlen);
        name[entry->d_namlen] = '\0';
        printf("TB710FU LS: %c %s\n",
               entry->d_type == DT_DIR ? 'd' :
               entry->d_type == DT_REG ? '-' :
               entry->d_type == DT_LNK ? 'l' : '?', name);
        ++count;
        offset += entry->d_reclen;
    }
    if (!eofflag && count < TB710FU_SHELL_LS_ENTRIES) {
        printf("TB710FU LS: %s more entries not shown\n", path);
    }
    printf("TB710FU LS: %s entries=%u eof=%d\n", path, count, eofflag);
    return 0;
}

/* First 4096 bytes of a regular file. Printable bytes are passed through,
 * newlines/tabs are literal, everything else becomes \xNN so a binary or a
 * lossy console encoding cannot swallow the transcript. */
int
tb710fu_shell_cat(const char *path)
{
    static const char hex[] = "0123456789abcdef";
    vnode_t vp = NULL;
    vfs_context_t ctx = NULL;
    int error = shell_lookup(path, &vp, &ctx);
    if (error) {
        return error;
    }
    if (!vnode_isreg(vp)) {
        printf("TB710FU CAT: %s is not a regular file (%s)\n", path,
               shell_type(vnode_vtype(vp)));
        vnode_put(vp);
        return EINVAL;
    }
    int resid = 0;
    error = vn_rdwr(UIO_READ, vp, (caddr_t)gShellCatBuf, TB710FU_SHELL_CAT_BYTES, 0,
                    UIO_SYSSPACE, IO_NODELOCKED, vfs_context_ucred(ctx), &resid,
                    kernproc);
    vnode_put(vp);
    if (error != 0 || resid < 0) {
        printf("TB710FU CAT: %s read -> %d\n", path, error);
        return error != 0 ? error : EIO;
    }
    const int bytes = (int)TB710FU_SHELL_CAT_BYTES - resid;
    char text[128];
    unsigned used = 0;
    printf("TB710FU CAT: begin %s\n", path);
    for (int i = 0; i < bytes; ++i) {
        char piece[4];
        unsigned count = 0;
        const char ch = gShellCatBuf[i];
        if (ch == '\n' || ch == '\t') {
            piece[count++] = ch;
        } else if (ch == '\\') {
            piece[count++] = '\\';
            piece[count++] = '\\';
        } else if (ch >= 0x20 && ch < 0x7f) {
            piece[count++] = ch;
        } else {
            piece[count++] = '\\';
            piece[count++] = 'x';
            piece[count++] = hex[((unsigned)ch >> 4) & 0xfu];
            piece[count++] = hex[(unsigned)ch & 0xfu];
        }
        if (used + count >= sizeof(text)) {
            text[used] = '\0';
            printf("%s", text);
            used = 0;
        }
        memcpy(text + used, piece, count);
        used += count;
    }
    if (used) {
        text[used] = '\0';
        printf("%s", text);
    }
    if (bytes > 0 && gShellCatBuf[bytes - 1] == '\n') {
        printf("\n");
    }
    printf("TB710FU CAT: %s bytes=%d resid=%d\n", path, bytes, (int)resid);
    return bytes;
}

/* Last TB710FU_SHELL_TAIL_BYTES bytes of a regular file, or the last <bytes>
 * when the argument is a plain decimal count. The logs that matter here
 * (wifi.log, system.log) are append-only and run to megabytes, and the reason a
 * daemon took a decision is always the newest part of them. Offsets are aligned
 * down to 512 bytes so one read is enough: APFS serves a single vn_rdwr of
 * 8 KiB without a scatter-gather chain. */
int
tb710fu_shell_tail(const char *args)
{
    char path[TB710FU_SHELL_PATH_MAX];
    size_t want = TB710FU_SHELL_TAIL_BYTES;
    /* Trailing form: "<path> <count>", so a token made only of digits at the
     * end is the count and everything before it is the path. */
    size_t length = args ? strlen(args) : 0u;
    while (length > 0u && args[length - 1u] == ' ') --length;
    size_t digits = 0u;
    while (digits < length && args[length - 1u - digits] >= '0' &&
           args[length - 1u - digits] <= '9') {
        ++digits;
    }
    if (digits > 0u && digits < length && args[length - 1u - digits] == ' ') {
        size_t path_length = length - 1u - digits;
        while (path_length > 0u && args[path_length - 1u] == ' ') --path_length;
        unsigned long long count = 0;
        for (size_t i = length - digits; i < length; ++i) {
            if (count > 1024u) break;
            count = count * 10u + (unsigned long long)(args[i] - '0');
        }
        if (count >= 256u && count <= TB710FU_SHELL_TAIL_BYTES) want = (size_t)count;
        if (path_length == 0u || length - 1u - digits >= sizeof(path)) {
            printf("TB710FU TAIL: needs an absolute path\n");
            return EINVAL;
        }
        memcpy(path, args, path_length);
        path[path_length] = '\0';
    } else {
        if (length == 0u) {
            printf("TB710FU TAIL: needs an absolute path\n");
            return EINVAL;
        }
        if (length >= sizeof(path)) {
            printf("TB710FU TAIL: path too long (max %d)\n", (int)sizeof(path) - 1);
            return ENAMETOOLONG;
        }
        memcpy(path, args, length);
        path[length] = '\0';
    }
    vnode_t vp = NULL;
    vfs_context_t ctx = NULL;
    int error = shell_lookup(path, &vp, &ctx);
    if (error) {
        return error;
    }
    if (!vnode_isreg(vp)) {
        printf("TB710FU TAIL: %s is not a regular file (%s)\n", path,
               shell_type(vnode_vtype(vp)));
        vnode_put(vp);
        return EINVAL;
    }
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    error = vnode_getattr(vp, &va, ctx);
    if (error != 0) {
        printf("TB710FU TAIL: %s getattr -> %d\n", path, (int)error);
        vnode_put(vp);
        return error;
    }
    const off_t size = (off_t)va.va_data_size;
    off_t offset = size > (off_t)want ? size - (off_t)want : 0;
    offset &= ~(off_t)511;
    const size_t span = (size_t)(size - offset) < sizeof(gShellCatBuf) ?
        (size_t)(size - offset) : sizeof(gShellCatBuf);
    int resid = 0;
    error = vn_rdwr(UIO_READ, vp, (caddr_t)gShellCatBuf, (int)span, offset,
                    UIO_SYSSPACE, IO_NODELOCKED, vfs_context_ucred(ctx), &resid,
                    kernproc);
    vnode_put(vp);
    if (error != 0 || resid < 0) {
        printf("TB710FU TAIL: %s read -> %d\n", path, error);
        return error != 0 ? error : EIO;
    }
    const int bytes = (int)span - resid;
    char text[192];
    unsigned used = 0;
    unsigned lines = 0;
    printf("TB710FU TAIL: begin %s size=%lld offset=%lld span=%d\n", path,
           (long long)size, (long long)offset, bytes);
    for (int i = 0; i < bytes; ++i) {
        const char ch = gShellCatBuf[i];
        char piece[4];
        unsigned count = 0;
        if (ch == '\n' || ch == '\t') {
            piece[count++] = ch;
        } else if (ch == '\\') {
            piece[count++] = '\\';
            piece[count++] = '\\';
        } else if (ch >= 0x20 && ch < 0x7f) {
            piece[count++] = ch;
        } else {
            static const char hex[] = "0123456789abcdef";
            piece[count++] = '\\';
            piece[count++] = 'x';
            piece[count++] = hex[((unsigned)ch >> 4) & 0xfu];
            piece[count++] = hex[(unsigned)ch & 0xfu];
        }
        if (used + count >= sizeof(text)) {
            text[used] = '\0';
            printf("%s", text);
            used = 0;
        }
        memcpy(text + used, piece, count);
        used += count;
        if (ch == '\n') ++lines;
    }
    if (used) {
        text[used] = '\0';
        printf("%s", text);
    }
    if (bytes > 0 && gShellCatBuf[bytes - 1] != '\n') {
        printf("\n");
    }
    printf("TB710FU TAIL: %s bytes=%d lines=%u\n", path, bytes, lines);
    return bytes;
}

/* size/mode/uid/gid/type without opening the file: VNOP_GETATTR is allowed to
 * come without a preceding open, which keeps this usable on directories and on
 * paths the caller may not write. */int
tb710fu_shell_stat(const char *path)
{
    vnode_t vp = NULL;
    vfs_context_t ctx = NULL;
    int error = shell_lookup(path, &vp, &ctx);
    if (error) {
        return error;
    }
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_type);
    VATTR_WANTED(&va, va_mode);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_gid);
    VATTR_WANTED(&va, va_data_size);
    VATTR_WANTED(&va, va_nlink);
    VATTR_WANTED(&va, va_fsid);
    VATTR_WANTED(&va, va_fileid);
    error = vnode_getattr(vp, &va, ctx);
    vnode_put(vp);
    if (error != 0) {
        printf("TB710FU STAT: %s getattr -> %d\n", path, (int)error);
        return error;
    }
    printf("TB710FU STAT: %s type=%s mode=%04o uid=%u gid=%u size=%llu "
           "nlink=%llu fsid=%08x fileid=%llu\n",
           path, shell_type(va.va_type), (unsigned)(va.va_mode & 07777u),
           (unsigned)va.va_uid, (unsigned)va.va_gid,
           (unsigned long long)va.va_data_size, (unsigned long long)va.va_nlink,
           (unsigned)va.va_fsid, (unsigned long long)va.va_fileid);
    return 0;
}
