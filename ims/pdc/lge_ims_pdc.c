// lge_ims_pdc: QMI PDC (persistent device config) client over QRTR for LG
// modems, to see and set the active carrier config (software MBN).
//
//   lge_ims_pdc                    print active and loaded software configs
//   lge_ims_pdc activate <id_hex>  select and activate a loaded config
//   lge_ims_pdc deactivate         deactivate the active software config
//   lge_ims_pdc ensure <list>      boot mode, see ensure() below
//
// activate, deactivate and ensure (when it activates) restart the modem.
#include <android/log.h>
#include <linux/qrtr.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif

#define PDC_SERVICE 36
#define SW_CONFIG 1
#define MODEM_CONFIG_DIR "/data/vendor/modem_config/"

enum { PDC_REGISTER = 0x20, PDC_GET_SELECTED = 0x22, PDC_SET_SELECTED = 0x23, PDC_LIST = 0x24,
       PDC_ACTIVATE = 0x27, PDC_GET_INFO = 0x28, PDC_DEACTIVATE = 0x2B };

static int fd;
static struct sockaddr_qrtr srv;
static uint16_t txn = 1;
static uint8_t rx[8192];

static void say(int prio, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt); vprintf(fmt, ap); va_end(ap);
    printf("\n");
    va_start(ap, fmt); __android_log_vprint(prio, "lge_ims_pdc", fmt, ap); va_end(ap);
}

struct config { uint8_t id[255]; uint8_t idlen; char desc[256]; uint32_t version; };

struct tlvbuf { uint8_t b[512]; int n; };

static void put(struct tlvbuf *t, uint8_t type, const void *v, uint16_t len) {
    t->b[t->n++] = type; t->b[t->n++] = len & 0xff; t->b[t->n++] = len >> 8;
    memcpy(t->b + t->n, v, len); t->n += len;
}

static int send_req(uint16_t msg, struct tlvbuf *t) {
    uint8_t m[600];
    m[0] = 0x00; m[1] = txn & 0xff; m[2] = txn >> 8; txn++;
    m[3] = msg & 0xff; m[4] = msg >> 8; m[5] = t->n & 0xff; m[6] = t->n >> 8;
    memcpy(m + 7, t->b, t->n);
    return sendto(fd, m, 7 + t->n, 0, (struct sockaddr *)&srv, sizeof(srv));
}

// Wait for message msg of QMI type want (2 = response, 4 = indication).
static int wait_msg(uint16_t msg, int want) {
    for (;;) {
        int n = recv(fd, rx, sizeof(rx), 0);
        if (n < 0) return -1;
        if (n >= 7 && (rx[3] | rx[4] << 8) == msg && rx[0] == want) return n;
    }
}

static const uint8_t *tlv(int n, uint8_t type, uint16_t *len) {
    for (int p = 7; p + 3 <= n;) {
        uint16_t l = rx[p + 1] | rx[p + 2] << 8;
        if (p + 3 + l > n) break;
        if (rx[p] == type) { *len = l; return rx + p + 3; }
        p += 3 + l;
    }
    return NULL;
}

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

// Send a request and wait for its response and indication. Returns the
// indication length, or -1.
static int call(uint16_t msg, struct tlvbuf *t, const char *what) {
    if (send_req(msg, t) < 0) { say(ANDROID_LOG_ERROR, "%s: send failed", what); return -1; }
    int n = wait_msg(msg, 2);
    if (n < 0) { say(ANDROID_LOG_ERROR, "%s: no response", what); return -1; }
    uint16_t l; const uint8_t *r = tlv(n, 0x02, &l);
    if (!r || l < 4 || (r[0] | r[1] << 8)) {
        say(ANDROID_LOG_ERROR, "%s: error %d", what, r && l >= 4 ? r[2] | r[3] << 8 : -1);
        return -1;
    }
    return wait_msg(msg, 4);
}

static int ind_error(int n) {
    uint16_t l; const uint8_t *p = tlv(n, 0x01, &l);
    return p && l >= 2 ? p[0] | p[1] << 8 : -1;
}

// Indication TLV 0x11 holds the active config id. 0x12 (pending) was seen
// holding the config name in ASCII after an activation; it is not used.
static int get_active(struct config *c) {
    struct tlvbuf t = {0}; uint32_t type = SW_CONFIG, tok = 1;
    put(&t, 0x01, &type, 4); put(&t, 0x10, &tok, 4);
    int n = call(PDC_GET_SELECTED, &t, "get_selected");
    if (n < 0) return -1;
    uint16_t l; const uint8_t *p = tlv(n, 0x11, &l);
    if (!p || !l || !p[0] || p[0] + 1 > l) return 0;  // indication error 16: none selected
    c->idlen = p[0]; memcpy(c->id, p + 1, p[0]);
    return 1;
}

static void get_info(struct config *c) {
    struct tlvbuf t = {0}; uint8_t v[5 + 255]; uint32_t type = SW_CONFIG, tok = 2;
    memcpy(v, &type, 4); v[4] = c->idlen; memcpy(v + 5, c->id, c->idlen);
    put(&t, 0x01, v, 5 + c->idlen); put(&t, 0x10, &tok, 4);
    c->desc[0] = 0; c->version = 0;
    int n = call(PDC_GET_INFO, &t, "get_info");
    if (n < 0) return;
    uint16_t l; const uint8_t *p;
    if ((p = tlv(n, 0x12, &l)) && l && p[0] + 1 <= l) { memcpy(c->desc, p + 1, p[0]); c->desc[p[0]] = 0; }
    if ((p = tlv(n, 0x13, &l)) && l >= 4) c->version = le32(p);
}

static int list_loaded(struct config *out, int max) {
    struct tlvbuf t = {0}; uint32_t type = SW_CONFIG, tok = 3;
    put(&t, 0x10, &tok, 4); put(&t, 0x11, &type, 4);
    int n = call(PDC_LIST, &t, "list");
    if (n < 0) return -1;
    uint16_t l; const uint8_t *p = tlv(n, 0x11, &l);
    if (!p || !l) return 0;
    uint8_t buf[sizeof(rx)]; memcpy(buf, p, l);  // get_info() reuses rx
    int cnt = 0;
    for (int q = 1, i = 0; i < buf[0] && cnt < max && q + 5 <= l; i++) {
        uint8_t il = buf[q + 4];
        if (q + 5 + il > l) break;
        out[cnt].idlen = il; memcpy(out[cnt].id, buf + q + 5, il);
        q += 5 + il; cnt++;
    }
    for (int i = 0; i < cnt; i++) get_info(&out[i]);
    return cnt;
}

static int simple(uint16_t msg, struct tlvbuf *t, const char *what) {
    int n = call(msg, t, what);
    if (n >= 0) say(ANDROID_LOG_INFO, "%s: indication error %d", what, ind_error(n));
    else say(ANDROID_LOG_INFO, "%s: no indication; the modem restarts to apply the change", what);
    return n < 0 || ind_error(n) == 0;
}

static int activate(const struct config *c) {
    struct tlvbuf t = {0}; uint8_t v[5 + 255]; uint32_t type = SW_CONFIG, tok = 4;
    memcpy(v, &type, 4); v[4] = c->idlen; memcpy(v + 5, c->id, c->idlen);
    put(&t, 0x01, v, 5 + c->idlen); put(&t, 0x10, &tok, 4);
    if (call(PDC_SET_SELECTED, &t, "set_selected") < 0) return 1;
    struct tlvbuf a = {0}; tok = 5;
    put(&a, 0x01, &type, 4); put(&a, 0x10, &tok, 4);
    return simple(PDC_ACTIVATE, &a, "activate") ? 0 : 1;
}

static int deactivate(void) {
    struct tlvbuf t = {0}; uint32_t type = SW_CONFIG, tok = 6;
    put(&t, 0x01, &type, 4); put(&t, 0x10, &tok, 4);
    return simple(PDC_DEACTIVATE, &t, "deactivate") ? 0 : 1;
}

static void hex(const uint8_t *p, int n) { for (int i = 0; i < n; i++) printf("%02x", p[i]); }

static int show(void) {
    struct config a, l[32];
    int r = get_active(&a);
    if (r < 0) return 1;
    if (r) { get_info(&a); printf("active: "); hex(a.id, a.idlen); printf(" \"%s\" 0x%08x\n", a.desc, a.version); }
    else printf("active: none\n");
    int n = list_loaded(l, 32);
    for (int i = 0; i < n; i++) { printf("loaded: "); hex(l[i].id, l[i].idlen); printf(" \"%s\" 0x%08x\n", l[i].desc, l[i].version); }
    return n < 0;
}

// Version (type 1) and description (type 3) from the MBN's MCFG_TRL trailer,
// the values the modem reports for a loaded config.
static int mbn_trailer(const char *path, struct config *c) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    static uint8_t b[1 << 20];
    size_t n = fread(b, 1, sizeof(b), f);
    fclose(f);
    if (n < 16) return -1;
    for (size_t i = n - 9; i-- > 0;) {
        if (memcmp(b + i, "MCFG_TRL", 8)) continue;
        for (size_t s = i + 8; s < i + 24 && s + 7 <= n; s++) {
            if (b[s] != 1 || b[s + 1] != 4 || b[s + 2] != 0) continue;  // type 1, length 4
            c->desc[0] = 0;
            for (size_t p = s; p + 3 <= n;) {
                uint16_t l = b[p + 1] | b[p + 2] << 8;
                if (p + 3 + l > n) break;
                if (b[p] == 1 && l == 4) c->version = le32(b + p + 3);
                if (b[p] == 3 && l < sizeof(c->desc)) { memcpy(c->desc, b + p + 3, l); c->desc[l] = 0; }
                p += 3 + l;
            }
            return c->desc[0] ? 0 : -1;
        }
    }
    return -1;
}

// Boot mode. <list> is LG's MBN list for the device SKU (mbn_sw.txt, chosen
// by init.qcom.sh). Stock LG RIL selects the MBN; the AOSP RIL does not, so a
// modem without an active MBN stays without IMS. When no software config is
// active and the list names one MBN that is loaded in the modem, activate it.
// An active config is never changed.
static int ensure(const char *list) {
    FILE *f = fopen(list, "r");
    if (!f) { say(ANDROID_LOG_INFO, "no MBN list for this device: nothing to do"); return 0; }
    char line[512], path[600]; int entries = 0;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0]) continue;
        if (!entries) snprintf(path, sizeof(path), MODEM_CONFIG_DIR "%s", line);
        entries++;
    }
    fclose(f);
    if (entries != 1) {
        // shortcut: lists with several MBNs need LG's per-SIM choice, which is not reproduced.
        say(ANDROID_LOG_INFO, "%d MBNs in %s: per-SIM selection is not implemented, nothing changed", entries, list);
        return 0;
    }
    struct config want;
    if (mbn_trailer(path, &want)) { say(ANDROID_LOG_ERROR, "cannot read the MBN trailer of %s", path); return 1; }

    struct config a, l[32];
    int r = get_active(&a);
    if (r < 0) return 1;
    if (r) {
        get_info(&a);
        say(ANDROID_LOG_INFO, "active config \"%s\" 0x%08x: nothing to do", a.desc, a.version);
        return 0;
    }
    int n = list_loaded(l, 32);
    for (int i = 0; i < n; i++) {
        if (l[i].version == want.version && !strcmp(l[i].desc, want.desc)) {
            say(ANDROID_LOG_INFO, "no active config: activating \"%s\" 0x%08x", want.desc, want.version);
            return activate(&l[i]);
        }
    }
    // shortcut: loading an MBN into the modem (PDC Load Config) is not implemented.
    say(ANDROID_LOG_WARN, "\"%s\" 0x%08x is not loaded in the modem: nothing changed", want.desc, want.version);
    return 0;
}

// Find the modem's PDC service through the QRTR name service. The lookup
// stays subscribed, so this blocks until the service appears.
static int find_pdc(int timeout_s) {
    int s = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
    if (s < 0) return -1;
    struct sockaddr_qrtr me; socklen_t sl = sizeof(me);
    if (getsockname(s, (struct sockaddr *)&me, &sl) < 0) { close(s); return -1; }
    struct timeval tv = {timeout_s, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct qrtr_ctrl_pkt pkt = {0};
    pkt.cmd = QRTR_TYPE_NEW_LOOKUP; pkt.server.service = PDC_SERVICE;
    me.sq_port = QRTR_PORT_CTRL;
    if (sendto(s, &pkt, sizeof(pkt), 0, (struct sockaddr *)&me, sizeof(me)) < 0) { close(s); return -1; }
    for (;;) {
        if (recv(s, &pkt, sizeof(pkt), 0) < 0) { close(s); return -1; }
        if (pkt.cmd == QRTR_TYPE_NEW_SERVER && pkt.server.service == PDC_SERVICE && pkt.server.port) break;
    }
    close(s);
    srv.sq_family = AF_QIPCRTR; srv.sq_node = pkt.server.node; srv.sq_port = pkt.server.port;
    return 0;
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "";
    int ok = argc == 1 || (argc == 2 && !strcmp(mode, "deactivate")) ||
             (argc == 3 && (!strcmp(mode, "activate") || !strcmp(mode, "ensure")));
    if (!ok) { fprintf(stderr, "usage: %s [activate <id_hex> | deactivate | ensure <list>]\n", argv[0]); return 2; }

    struct config c = {0};
    if (!strcmp(mode, "activate")) {
        size_t hl = strlen(argv[2]);
        if (!hl || hl % 2 || hl / 2 > sizeof(c.id)) return 2;
        for (size_t i = 0; i < hl / 2; i++) { unsigned v; if (sscanf(argv[2] + 2 * i, "%2x", &v) != 1) return 2; c.id[i] = v; }
        c.idlen = hl / 2;
    }

    if (find_pdc(120) < 0) { say(ANDROID_LOG_ERROR, "PDC service not found"); return 1; }
    fd = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
    if (fd < 0) { say(ANDROID_LOG_ERROR, "socket failed"); return 1; }
    struct timeval tv = {10, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct tlvbuf t = {0}; uint8_t on = 1;
    put(&t, 0x10, &on, 1);  // register for indications
    if (send_req(PDC_REGISTER, &t) < 0 || wait_msg(PDC_REGISTER, 2) < 0) { say(ANDROID_LOG_ERROR, "register failed"); return 1; }

    if (!strcmp(mode, "activate")) return activate(&c);
    if (!strcmp(mode, "deactivate")) return deactivate();
    if (!strcmp(mode, "ensure")) return ensure(argv[2]);
    return show();
}
