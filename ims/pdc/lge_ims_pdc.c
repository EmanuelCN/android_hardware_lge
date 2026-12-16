// lge_ims_pdc: QMI PDC (persistent device config) client over QRTR for LG
// modems, to see and set the active carrier config (software MBN).
//
//   lge_ims_pdc                    print active and loaded software configs
//   lge_ims_pdc activate <id_hex>  select and activate a loaded config
//   lge_ims_pdc deactivate         deactivate the active software config
//   lge_ims_pdc load <mbn>         load an MBN into the modem (not activated)
//   lge_ims_pdc delete <id_hex>    delete an inactive loaded config
//   lge_ims_pdc ensure <list>      boot and SIM change mode, see ensure()
//   lge_ims_pdc choose <dir> <list> <iccid|-> <mccmnc|->
//                                  print the MBN ensure would pick (no modem)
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
#include <sys/system_properties.h>
#include <sys/time.h>
#include <unistd.h>

#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif

#define UIM_SERVICE 11
#define PDC_SERVICE 36
#define SW_CONFIG 1
#define MODEM_CONFIG_DIR "/data/vendor/modem_config"
#define MAX_MBNS 32
#define MAX_IDS 64

enum { PDC_REGISTER = 0x20, PDC_GET_SELECTED = 0x22, PDC_SET_SELECTED = 0x23, PDC_LIST = 0x24,
       PDC_DELETE = 0x25, PDC_LOAD = 0x26, PDC_ACTIVATE = 0x27, PDC_GET_INFO = 0x28,
       PDC_DEACTIVATE = 0x2B };
enum { UIM_READ_TRANSPARENT = 0x20 };

struct qmi { int fd; struct sockaddr_qrtr srv; uint16_t txn; };
static struct qmi pdc, uim;
static uint8_t rx[8192];

static void say(int prio, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt); vprintf(fmt, ap); va_end(ap);
    printf("\n");
    va_start(ap, fmt); __android_log_vprint(prio, "lge_ims_pdc", fmt, ap); va_end(ap);
}

struct config { uint8_t id[255]; uint8_t idlen; char desc[256]; uint32_t version; };

// One entry of LG's MBN list, with the SIMs it is for (MCFG_TRL types 4 and 6).
struct mbn {
    char path[600];
    struct config c;
    uint32_t iin[MAX_IDS]; int niin;
    uint16_t mcc[MAX_IDS], mnc[MAX_IDS]; int nplmn;
    int row;  // default (rest of world) config: flag 1 in type 4 or 6
};

struct tlvbuf { uint8_t b[2048]; int n; };

static void put(struct tlvbuf *t, uint8_t type, const void *v, uint16_t len) {
    t->b[t->n++] = type; t->b[t->n++] = len & 0xff; t->b[t->n++] = len >> 8;
    memcpy(t->b + t->n, v, len); t->n += len;
}

static int send_req(struct qmi *q, uint16_t msg, struct tlvbuf *t) {
    uint8_t m[sizeof(t->b) + 7];
    m[0] = 0x00; m[1] = q->txn & 0xff; m[2] = q->txn >> 8; q->txn++;
    m[3] = msg & 0xff; m[4] = msg >> 8; m[5] = t->n & 0xff; m[6] = t->n >> 8;
    memcpy(m + 7, t->b, t->n);
    return sendto(q->fd, m, 7 + t->n, 0, (struct sockaddr *)&q->srv, sizeof(q->srv));
}

// Wait for message msg of QMI type want (2 = response, 4 = indication).
static int wait_msg(struct qmi *q, uint16_t msg, int want) {
    for (;;) {
        int n = recv(q->fd, rx, sizeof(rx), 0);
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

static int response_ok(int n, const char *what) {
    uint16_t l; const uint8_t *r = tlv(n, 0x02, &l);
    if (r && l >= 4 && !(r[0] | r[1] << 8)) return 1;
    say(ANDROID_LOG_ERROR, "%s: error %d", what, r && l >= 4 ? r[2] | r[3] << 8 : -1);
    return 0;
}

// Send a PDC request and wait for its response and indication. Returns the
// indication length, or -1.
static int call(uint16_t msg, struct tlvbuf *t, const char *what) {
    if (send_req(&pdc, msg, t) < 0) { say(ANDROID_LOG_ERROR, "%s: send failed", what); return -1; }
    int n = wait_msg(&pdc, msg, 2);
    if (n < 0) { say(ANDROID_LOG_ERROR, "%s: no response", what); return -1; }
    if (!response_ok(n, what)) return -1;
    return wait_msg(&pdc, msg, 4);
}

static int ind_error(int n) {
    uint16_t l; const uint8_t *p = tlv(n, 0x01, &l);
    return p && l >= 2 ? p[0] | p[1] << 8 : -1;
}

static void put_id(struct tlvbuf *t, uint8_t type, const struct config *c) {
    uint8_t v[5 + 255]; uint32_t ty = SW_CONFIG;
    memcpy(v, &ty, 4); v[4] = c->idlen; memcpy(v + 5, c->id, c->idlen);
    put(t, type, v, 5 + c->idlen);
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
    struct tlvbuf t = {0}; uint32_t tok = 2;
    put_id(&t, 0x01, c); put(&t, 0x10, &tok, 4);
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
    struct tlvbuf t = {0}; uint32_t type = SW_CONFIG, tok = 4;
    put_id(&t, 0x01, c); put(&t, 0x10, &tok, 4);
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

static int delete_config(const struct config *c) {
    struct tlvbuf t = {0}; uint32_t type = SW_CONFIG, tok = 7; uint8_t v[256];
    put(&t, 0x01, &type, 4); put(&t, 0x10, &tok, 4);
    v[0] = c->idlen; memcpy(v + 1, c->id, c->idlen); put(&t, 0x11, v, 1 + c->idlen);
    int n = call(PDC_DELETE, &t, "delete");
    if (n < 0 || ind_error(n)) { say(ANDROID_LOG_ERROR, "delete: indication error %d", n < 0 ? -1 : ind_error(n)); return 1; }
    say(ANDROID_LOG_INFO, "delete: done");
    return 0;
}

static uint8_t *read_file(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t *b = NULL; size_t n = 0, cap = 0;
    for (;;) {
        if (n == cap && !(b = realloc(b, cap = cap ? 2 * cap : 65536))) { fclose(f); return NULL; }
        size_t r = fread(b + n, 1, cap - n, f);
        if (!r) break;
        n += r;
    }
    fclose(f);
    *size = n;
    return b;
}

// Load an MBN into the modem in 1 KiB frames. Its id is "<description>_<version>".
static int load_config(const char *path, const struct config *want) {
    size_t size; uint8_t *b = read_file(path, &size);
    if (!b) { say(ANDROID_LOG_ERROR, "load: cannot read %s", path); return 1; }
    char id[128]; uint32_t type = SW_CONFIG, total = size, tok = 8;
    int il = snprintf(id, sizeof(id), "%.110s_%08x", want->desc, want->version);
    if (il >= (int)sizeof(id)) il = sizeof(id) - 1;
    for (size_t off = 0; off < size;) {
        uint16_t len = size - off > 1024 ? 1024 : size - off;
        uint8_t v[4 + 1 + 128 + 4 + 2 + 1024]; int k = 0;
        memcpy(v, &type, 4); k = 4; v[k++] = il; memcpy(v + k, id, il); k += il;
        memcpy(v + k, &total, 4); k += 4; v[k++] = len & 0xff; v[k++] = len >> 8;
        memcpy(v + k, b + off, len); k += len;
        struct tlvbuf t = {0};
        put(&t, 0x01, v, k); put(&t, 0x10, &tok, 4);
        int n = call(PDC_LOAD, &t, "load");
        if (n < 0 || ind_error(n)) {
            say(ANDROID_LOG_ERROR, "load: failed at %zu of %zu (indication error %d)", off, size, n < 0 ? -1 : ind_error(n));
            free(b); return 1;
        }
        off += len;
    }
    free(b);
    say(ANDROID_LOG_INFO, "load: \"%s\" 0x%08x loaded (%zu bytes)", want->desc, want->version, size);
    return 0;
}

static void hex(const uint8_t *p, int n) { for (int i = 0; i < n; i++) printf("%02x", p[i]); }

static int show(void) {
    struct config a, l[MAX_MBNS];
    int r = get_active(&a);
    if (r < 0) return 1;
    if (r) { get_info(&a); printf("active: "); hex(a.id, a.idlen); printf(" \"%s\" 0x%08x\n", a.desc, a.version); }
    else printf("active: none\n");
    int n = list_loaded(l, MAX_MBNS);
    for (int i = 0; i < n; i++) { printf("loaded: "); hex(l[i].id, l[i].idlen); printf(" \"%s\" 0x%08x\n", l[i].desc, l[i].version); }
    return n < 0;
}

// Parse the MBN's MCFG_TRL trailer: version (type 1), description (type 3),
// ICCID prefixes (type 4: flag, count, u32 each) and MCC/MNC pairs (type 6:
// flag, count, u16 MCC + u16 MNC each). Flag 1 marks the default config.
static int parse_mbn(const char *path, struct mbn *m) {
    size_t n; uint8_t *b = read_file(path, &n);
    if (!b) return -1;
    memset(m, 0, sizeof(*m));
    snprintf(m->path, sizeof(m->path), "%s", path);
    int ok = -1;
    for (size_t i = n >= 9 ? n - 9 : 0; ok && i-- > 0;) {
        if (memcmp(b + i, "MCFG_TRL", 8)) continue;
        for (size_t s = i + 8; s < i + 24 && s + 7 <= n; s++) {
            if (b[s] != 1 || b[s + 1] != 4 || b[s + 2] != 0) continue;  // type 1, length 4
            for (size_t p = s; p + 3 <= n;) {
                uint16_t l = b[p + 1] | b[p + 2] << 8;
                const uint8_t *v = b + p + 3;
                if (p + 3 + l > n) break;
                if (b[p] == 1 && l == 4) m->c.version = le32(v);
                if (b[p] == 3 && l < sizeof(m->c.desc)) { memcpy(m->c.desc, v, l); m->c.desc[l] = 0; }
                if (b[p] == 4 && l >= 2) {
                    m->row |= v[0] == 1;
                    for (int k = 0; k < v[1] && 2 + 4 * k + 4 <= l && m->niin < MAX_IDS; k++) m->iin[m->niin++] = le32(v + 2 + 4 * k);
                }
                if (b[p] == 6 && l >= 2) {
                    m->row |= v[0] == 1;
                    for (int k = 0; k < v[1] && 2 + 4 * k + 4 <= l && m->nplmn < MAX_IDS; k++) {
                        m->mcc[m->nplmn] = v[2 + 4 * k] | v[3 + 4 * k] << 8;
                        m->mnc[m->nplmn++] = v[4 + 4 * k] | v[5 + 4 * k] << 8;
                    }
                }
                p += 3 + l;
            }
            ok = m->c.desc[0] ? 0 : -1;
            break;
        }
    }
    free(b);
    return ok;
}

static int read_list(const char *dir, const char *list, struct mbn *m) {
    FILE *f = fopen(list, "r");
    if (!f) return -1;
    char line[512], path[600]; int n = 0;
    while (n < MAX_MBNS && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0]) continue;
        snprintf(path, sizeof(path), "%s/%s", dir, line);
        if (parse_mbn(path, &m[n])) { say(ANDROID_LOG_WARN, "skipping %s: no MCFG trailer", path); continue; }
        n++;
    }
    fclose(f);
    return n;
}

// The MBN for a SIM, as the QTI MBN selection matches it: the longest ICCID
// prefix, then MCC/MNC, then the list's default config.
static int choose(const struct mbn *m, int n, const char *iccid, int mcc, int mnc) {
    int best = -1; size_t bestlen = 0;
    for (int i = 0; iccid[0] && i < n; i++) {
        if (m[i].row) continue;
        for (int k = 0; k < m[i].niin; k++) {
            char s[16]; size_t l = snprintf(s, sizeof(s), "%u", m[i].iin[k]);
            if (l > bestlen && !strncmp(iccid, s, l)) { best = i; bestlen = l; }
        }
    }
    for (int i = 0; best < 0 && mcc >= 0 && i < n; i++) {
        if (m[i].row) continue;
        for (int k = 0; k < m[i].nplmn; k++)
            if (m[i].mcc[k] == mcc && m[i].mnc[k] == mnc) { best = i; break; }
    }
    for (int i = 0; best < 0 && i < n; i++)
        if (m[i].row) best = i;
    return best;
}

static void parse_plmn(const char *s, int *mcc, int *mnc) {
    *mcc = *mnc = -1;
    size_t l = strcspn(s, ",");  // first SIM slot
    if (l < 5 || l > 6) return;
    char b[8]; memcpy(b, s, l); b[l] = 0;
    for (size_t i = 0; i < l; i++) if (b[i] < '0' || b[i] > '9') return;
    *mnc = atoi(b + 3); b[3] = 0; *mcc = atoi(b);
}

// Find a modem service through the QRTR name service. The lookup stays
// subscribed, so this blocks until the service appears or the timeout.
static int qmi_open(struct qmi *q, uint32_t service, int timeout_s) {
    int s = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
    if (s < 0) return -1;
    struct sockaddr_qrtr me; socklen_t sl = sizeof(me);
    if (getsockname(s, (struct sockaddr *)&me, &sl) < 0) { close(s); return -1; }
    struct timeval tv = {timeout_s, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct qrtr_ctrl_pkt pkt = {0};
    pkt.cmd = QRTR_TYPE_NEW_LOOKUP; pkt.server.service = service;
    me.sq_port = QRTR_PORT_CTRL;
    if (sendto(s, &pkt, sizeof(pkt), 0, (struct sockaddr *)&me, sizeof(me)) < 0) { close(s); return -1; }
    for (;;) {
        if (recv(s, &pkt, sizeof(pkt), 0) < 0) { close(s); return -1; }
        if (pkt.cmd == QRTR_TYPE_NEW_SERVER && pkt.server.service == service && pkt.server.port) break;
    }
    close(s);
    q->srv.sq_family = AF_QIPCRTR; q->srv.sq_node = pkt.server.node; q->srv.sq_port = pkt.server.port;
    q->txn = 1;
    if ((q->fd = socket(AF_QIPCRTR, SOCK_DGRAM, 0)) < 0) return -1;
    struct timeval rt = {10, 0};
    setsockopt(q->fd, SOL_SOCKET, SO_RCVTIMEO, &rt, sizeof(rt));
    return 0;
}

// ICCID (EF 2FE2 under MF) of the card in slot 1, through QMI UIM.
static void read_iccid(char *out, size_t size) {
    out[0] = 0;
    if (qmi_open(&uim, UIM_SERVICE, 5) < 0) return;
    struct tlvbuf t = {0};
    uint8_t session[2] = {6, 0};                     // card on slot 1, no AID
    uint8_t file[5] = {0xE2, 0x2F, 2, 0x00, 0x3F};  // EF 2FE2, path 3F00
    uint8_t rd[4] = {0, 0, 0, 0};                    // whole file
    put(&t, 0x01, session, 2); put(&t, 0x02, file, 5); put(&t, 0x03, rd, 4);
    int n;
    if (send_req(&uim, UIM_READ_TRANSPARENT, &t) < 0 || (n = wait_msg(&uim, UIM_READ_TRANSPARENT, 2)) < 0 ||
        !response_ok(n, "read_iccid")) goto out;
    uint16_t l; const uint8_t *p = tlv(n, 0x11, &l);
    if (!p || l < 2) goto out;
    size_t dl = p[0] | p[1] << 8, k = 0;
    for (size_t i = 0; i < dl && 2 + i < l && k + 2 < size; i++) {  // BCD, low nibble first
        uint8_t lo = p[2 + i] & 0xf, hi = p[2 + i] >> 4;
        if (lo > 9) break;
        out[k++] = '0' + lo;
        if (hi > 9) break;
        out[k++] = '0' + hi;
    }
    out[k] = 0;
out:
    close(uim.fd);
}

static int same(const struct config *a, const struct config *b) {
    return a->version == b->version && !strcmp(a->desc, b->desc);
}

// Boot and SIM change mode. <list> is LG's MBN list for the device SKU
// (mbn_sw.txt, chosen by init.qcom.sh). Stock LG RIL keeps an MBN from that
// list active for the SIM; the AOSP RIL does not, and without an active MBN
// the modem has no IMS. Pick the MBN for the SIM (choose()), load it if the
// modem does not have it, and activate it. A config that is not from the
// list is never replaced. Without SIM data, only an empty selection is
// filled, with the list's default config.
static int ensure_once(const char *list, const char *plmn) {
    static struct mbn m[MAX_MBNS];
    int n = read_list(MODEM_CONFIG_DIR, list, m);
    if (n <= 0) { say(ANDROID_LOG_INFO, "no MBN list for this device: nothing to do"); return 0; }

    char iccid[24]; int mcc, mnc;
    read_iccid(iccid, sizeof(iccid));
    parse_plmn(plmn, &mcc, &mnc);
    int have_sim = iccid[0] || mcc >= 0;

    struct config a;
    int r = get_active(&a);
    if (r < 0) return 1;
    int cur = -1;
    if (r) {
        get_info(&a);
        for (int i = 0; i < n; i++) if (same(&a, &m[i].c)) cur = i;
        if (cur < 0) { say(ANDROID_LOG_INFO, "active config \"%s\" 0x%08x is not from LG's list: nothing to do", a.desc, a.version); return 0; }
        if (!have_sim) { say(ANDROID_LOG_INFO, "active config \"%s\", no SIM data: nothing to do", a.desc); return 0; }
    }
    int want = choose(m, n, have_sim ? iccid : "", have_sim ? mcc : -1, mnc);
    if (want < 0) { say(ANDROID_LOG_INFO, "no MBN in the list for this SIM: nothing to do"); return 0; }
    if (want == cur) { say(ANDROID_LOG_INFO, "active config \"%s\" 0x%08x is right for the SIM: nothing to do", a.desc, a.version); return 0; }

    struct config l[MAX_MBNS];
    int nl = list_loaded(l, MAX_MBNS), hit = -1;
    for (int i = 0; i < nl; i++) if (same(&l[i], &m[want].c)) hit = i;
    if (hit < 0) {
        if (load_config(m[want].path, &m[want].c)) return 1;
        nl = list_loaded(l, MAX_MBNS);
        for (int i = 0; i < nl; i++) if (same(&l[i], &m[want].c)) hit = i;
        if (hit < 0) { say(ANDROID_LOG_ERROR, "\"%s\" not listed after loading", m[want].c.desc); return 1; }
    }
    say(ANDROID_LOG_INFO, "activating \"%s\" 0x%08x (was %s; SIM %.7s %d/%d)", m[want].c.desc, m[want].c.version,
        cur >= 0 ? a.desc : "none", iccid, mcc, mnc);
    return activate(&l[hit]) ? 1 : 2;
}

static int ensure(const char *list) {
    // A SIM change during a run does not start the service again: recheck.
    for (int round = 0; round < 3; round++) {
        char before[PROP_VALUE_MAX] = "", after[PROP_VALUE_MAX] = "";
        __system_property_get("gsm.sim.operator.numeric", before);
        int r = ensure_once(list, before);
        if (r) return r == 2 ? 0 : r;  // 2: activated, the modem restarts
        __system_property_get("gsm.sim.operator.numeric", after);
        if (!strcmp(before, after)) return 0;
    }
    return 0;
}

static int choose_cmd(const char *dir, const char *list, const char *iccid, const char *plmn) {
    static struct mbn m[MAX_MBNS];
    int n = read_list(dir, list, m), mcc, mnc;
    if (n <= 0) { printf("no list\n"); return 1; }
    parse_plmn(strcmp(plmn, "-") ? plmn : "", &mcc, &mnc);
    int w = choose(m, n, strcmp(iccid, "-") ? iccid : "", mcc, mnc);
    printf("%s\n", w < 0 ? "none" : m[w].path + strlen(dir) + 1);
    return 0;
}

static int parse_id(const char *s, struct config *c) {
    size_t hl = strlen(s);
    if (!hl || hl % 2 || hl / 2 > sizeof(c->id)) return -1;
    for (size_t i = 0; i < hl / 2; i++) { unsigned v; if (sscanf(s + 2 * i, "%2x", &v) != 1) return -1; c->id[i] = v; }
    c->idlen = hl / 2;
    return 0;
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "";
    if (argc == 6 && !strcmp(mode, "choose")) return choose_cmd(argv[2], argv[3], argv[4], argv[5]);
    int ok = argc == 1 || (argc == 2 && !strcmp(mode, "deactivate")) ||
             (argc == 3 && (!strcmp(mode, "activate") || !strcmp(mode, "delete") ||
                            !strcmp(mode, "load") || !strcmp(mode, "ensure")));
    if (!ok) {
        fprintf(stderr, "usage: %s [activate <id_hex> | deactivate | load <mbn> | delete <id_hex> | ensure <list> |\n"
                        "        choose <dir> <list> <iccid|-> <mccmnc|->]\n", argv[0]);
        return 2;
    }
    struct config c = {0};
    if ((!strcmp(mode, "activate") || !strcmp(mode, "delete")) && parse_id(argv[2], &c)) return 2;

    if (qmi_open(&pdc, PDC_SERVICE, 120) < 0) { say(ANDROID_LOG_ERROR, "PDC service not found"); return 1; }
    struct tlvbuf t = {0}; uint8_t on = 1;
    put(&t, 0x10, &on, 1);  // register for indications
    int n;
    if (send_req(&pdc, PDC_REGISTER, &t) < 0 || (n = wait_msg(&pdc, PDC_REGISTER, 2)) < 0 || !response_ok(n, "register"))
        return 1;

    if (!strcmp(mode, "activate")) return activate(&c);
    if (!strcmp(mode, "deactivate")) return deactivate();
    if (!strcmp(mode, "delete")) return delete_config(&c);
    if (!strcmp(mode, "ensure")) return ensure(argv[2]);
    if (!strcmp(mode, "load")) {
        struct mbn m;
        if (parse_mbn(argv[2], &m)) { say(ANDROID_LOG_ERROR, "no MCFG trailer in %s", argv[2]); return 1; }
        return load_config(argv[2], &m.c);
    }
    return show();
}
