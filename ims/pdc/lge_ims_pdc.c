// lge_ims_pdc: read-only QMI PDC (persistent device config) query over QRTR.
// Prints the selected (active/pending) MBN for software and hardware configs,
// the loaded configs, and each config's description. Sends only
// Register / Get Selected Config / List Configs / Get Config Info.
// usage: lge_ims_pdc <pdc_node> <pdc_port>   (from `qrtr-lookup`, service 36)
//        lge_ims_pdc <pdc_node> <pdc_port> activate <sw_config_id_hex>
//   The activate form (Set Selected Config + Activate Config, software type)
//   is the only write; the modem restarts to apply the config.
#include <linux/qrtr.h>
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

static int fd;
static struct sockaddr_qrtr srv;
static uint16_t txn = 1;
static uint8_t rx[8192];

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

// Wait for a message with this id whose header type matches want (2 = response, 4 = indication).
static int wait_msg(uint16_t msg, int want) {
    for (;;) {
        int n = recv(fd, rx, sizeof(rx), 0);
        if (n < 0) return -1;
        if (n < 7) continue;
        uint16_t id = rx[3] | rx[4] << 8;
        if (id == msg && rx[0] == want) return n;
    }
}

static const uint8_t *tlv(int n, uint8_t type, uint16_t *len) {
    int p = 7;
    while (p + 3 <= n) {
        uint8_t t = rx[p]; uint16_t l = rx[p + 1] | rx[p + 2] << 8;
        if (t == type) { *len = l; return rx + p + 3; }
        p += 3 + l;
    }
    return NULL;
}

static int result_ok(int n, const char *what) {
    uint16_t l; const uint8_t *r = tlv(n, 0x02, &l);
    if (!r || l < 4) { printf("%s: no result tlv\n", what); return 0; }
    uint16_t res = r[0] | r[1] << 8, err = r[2] | r[3] << 8;
    if (res) printf("%s: result %u error %u\n", what, res, err);
    return res == 0;
}

static void hex(const uint8_t *p, int n) { for (int i = 0; i < n; i++) printf("%02x", p[i]); }

static void config_info(uint32_t type, const uint8_t *id, uint8_t idlen) {
    struct tlvbuf t = {0}; uint8_t v[300]; uint32_t tok = 7;
    memcpy(v, &type, 4); v[4] = idlen; memcpy(v + 5, id, idlen);
    put(&t, 0x01, v, 5 + idlen); put(&t, 0x10, &tok, 4);
    if (send_req(0x0028, &t) < 0 || wait_msg(0x0028, 2) < 0) return;
    int n = wait_msg(0x0028, 4); if (n < 0) { printf("    (no info indication)\n"); return; }
    uint16_t l; const uint8_t *p;
    if ((p = tlv(n, 0x12, &l)) && l) printf("    desc=\"%.*s\"", p[0], (const char *)p + 1);
    if ((p = tlv(n, 0x13, &l)) && l >= 4) printf(" version=0x%08x", p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24);
    if ((p = tlv(n, 0x11, &l)) && l >= 4) printf(" size=%u", p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24);
    printf("\n");
}

static void selected(uint32_t type) {
    struct tlvbuf t = {0}; uint32_t tok = 3;
    put(&t, 0x01, &type, 4); put(&t, 0x10, &tok, 4);
    if (send_req(0x0022, &t) < 0) { perror("send"); return; }
    int n = wait_msg(0x0022, 2); if (n < 0 || !result_ok(n, "get_selected")) return;
    n = wait_msg(0x0022, 4); if (n < 0) { printf("type %u: no indication\n", type); return; }
    uint16_t l; const uint8_t *p;
    if ((p = tlv(n, 0x01, &l)) && l >= 2 && (p[0] | p[1] << 8))
        printf("type %u: indication error %u (16 = none selected)\n", type, p[0] | p[1] << 8);
    // TLV 0x11 = active id. After an activation the modem was seen putting the
    // config name (ASCII) in 0x12; its exact meaning is not confirmed.
    const char *names[] = {"active", "pending"};
    for (int k = 0; k < 2; k++) {
        if ((p = tlv(n, 0x11 + k, &l)) && l && p[0]) {
            printf("type %u %s id=", type, names[k]); hex(p + 1, p[0]); printf("\n");
            config_info(type, p + 1, p[0]);
        } else printf("type %u %s: none\n", type, names[k]);
    }
}

static void list(uint32_t type) {
    struct tlvbuf t = {0}; uint32_t tok = 5;
    put(&t, 0x10, &tok, 4); put(&t, 0x11, &type, 4);
    if (send_req(0x0024, &t) < 0) return;
    int n = wait_msg(0x0024, 2); if (n < 0 || !result_ok(n, "list")) return;
    n = wait_msg(0x0024, 4); if (n < 0) { printf("list: no indication\n"); return; }
    uint16_t l; const uint8_t *p = tlv(n, 0x11, &l);
    if (!p || !l) { printf("type %u loaded: none\n", type); return; }
    uint8_t buf[sizeof(rx)];  // config_info() reuses rx
    memcpy(buf, p, l);
    int cnt = buf[0], q = 1;
    printf("type %u loaded configs: %d\n", type, cnt);
    for (int i = 0; i < cnt && q + 5 <= l; i++) {
        uint32_t ty = buf[q] | buf[q + 1] << 8 | buf[q + 2] << 16 | (uint32_t)buf[q + 3] << 24;
        uint8_t il = buf[q + 4];
        if (q + 5 + il > l) break;
        printf("  [%d] type %u id=", i, ty); hex(buf + q + 5, il); printf("\n");
        config_info(ty, buf + q + 5, il);
        q += 5 + il;
    }
}

static int simple(uint16_t msg, struct tlvbuf *t, const char *what) {
    if (send_req(msg, t) < 0) { perror(what); return 0; }
    int n = wait_msg(msg, 2); if (n < 0 || !result_ok(n, what)) return 0;
    n = wait_msg(msg, 4); if (n < 0) { printf("%s: no indication\n", what); return 0; }
    uint16_t l; const uint8_t *p = tlv(n, 0x01, &l);
    int err = (p && l >= 2) ? (p[0] | p[1] << 8) : -1;
    printf("%s: indication error=%d\n", what, err);
    return err == 0;
}

static int activate(const char *idhex) {
    uint8_t id[64]; int il = strlen(idhex) / 2;
    if (il <= 0 || il > 64) return 2;
    for (int i = 0; i < il; i++) { unsigned v; if (sscanf(idhex + 2 * i, "%2x", &v) != 1) return 2; id[i] = v; }
    uint32_t type = 1, tok = 11; uint8_t v[80];
    struct tlvbuf t = {0};
    memcpy(v, &type, 4); v[4] = il; memcpy(v + 5, id, il);
    put(&t, 0x01, v, 5 + il); put(&t, 0x10, &tok, 4);
    if (!simple(0x0023, &t, "set_selected")) return 1;
    struct tlvbuf a = {0}; tok = 12;
    put(&a, 0x01, &type, 4); put(&a, 0x10, &tok, 4);
    if (simple(0x0027, &a, "activate")) return 0;
    printf("activate: no indication is expected when the modem restarts to apply the config\n");
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 3 && !(argc == 5 && !strcmp(argv[3], "activate"))) {
        fprintf(stderr, "usage: %s <node> <port> [activate <id_hex>]\n", argv[0]); return 2;
    }
    fd = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
    if (fd < 0) { perror("socket"); return 1; }
    struct timeval tv = {5, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    srv.sq_family = AF_QIPCRTR; srv.sq_node = atoi(argv[1]); srv.sq_port = atoi(argv[2]);

    struct tlvbuf t = {0}; uint8_t on = 1;
    put(&t, 0x10, &on, 1);
    if (send_req(0x0020, &t) < 0) { perror("register"); return 1; }
    int n = wait_msg(0x0020, 2); if (n < 0 || !result_ok(n, "register")) return 1;

    if (argc == 5) return activate(argv[4]);
    selected(1);  // software (carrier) config
    selected(0);  // hardware (platform) config
    list(1);
    return 0;
}
