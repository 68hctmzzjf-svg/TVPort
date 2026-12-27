// Wire protocols for remote phone controllers (TVPhonePad.m / pad_phone_mac.m):
// 1) Binary 56-byte "NXPD" packet (plus optional trailing UTF-8 device name on HELLO/STATE) used over raw UDP and WebSocket binary frames.
// 2) Lightweight JSON text fallback over WebSocket.
// 3) Pure-C RFC 6455 WebSocket handshake (SHA-1 + Base64) and frame parser/builder, with zero external dependencies.
#pragma once
#include <ctype.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DM_PHONE_PKT_SIZE 56
#define DM_PHONE_ACK_SIZE 16
#define DM_PHONE_VER      1

enum {
    DM_PHONE_TYPE_STATE = 1,
    DM_PHONE_TYPE_PING  = 2,
    DM_PHONE_TYPE_BYE   = 3,
    DM_PHONE_TYPE_HELLO = 4,
};

enum {
    DM_PHONE_FLAG_MOTION = 1u << 0,
    DM_PHONE_FLAG_SHAKE  = 1u << 1,
};

typedef struct {
    uint8_t  ver;
    uint8_t  type;
    uint8_t  flags;
    uint32_t client_id;
    uint32_t seq;
    uint64_t buttons;
    int32_t  lx, ly, rx, ry;
    float    acc[3];   // Switch frame, G: (0, 0, -1) flat face-up
    float    rot[3];   // Switch frame, rad/s
    char     name[48]; // Optional client display name
} dm_phone_pkt;

static inline uint16_t dm_phone_rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static inline uint32_t dm_phone_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint64_t dm_phone_rd64(const uint8_t *p) {
    return (uint64_t)dm_phone_rd32(p) | ((uint64_t)dm_phone_rd32(p + 4) << 32);
}
static inline float dm_phone_rdf32(const uint8_t *p) {
    uint32_t u = dm_phone_rd32(p);
    float f;
    memcpy(&f, &u, sizeof f);
    return f;
}
static inline void dm_phone_wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}
static inline void dm_phone_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}
static inline void dm_phone_wr64(uint8_t *p, uint64_t v) {
    dm_phone_wr32(p, (uint32_t)(v & 0xffffffffu));
    dm_phone_wr32(p + 4, (uint32_t)(v >> 32));
}
static inline void dm_phone_wrf32(uint8_t *p, float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    dm_phone_wr32(p, u);
}
static inline int32_t dm_phone_clamp_axis(int32_t v) {
    if (v < -32767) return -32767;
    if (v > 32767) return 32767;
    return v;
}

// Parse a 56-byte little-endian NXPD packet (plus optional trailing UTF-8 device name). Returns 1 on success, 0 if invalid.
static inline int dm_phone_parse_bin(const uint8_t *buf, size_t len, dm_phone_pkt *out) {
    if (!buf || !out || len < DM_PHONE_PKT_SIZE) return 0;
    if (buf[0] != 'N' || buf[1] != 'X' || buf[2] != 'P' || buf[3] != 'D') return 0;
    if (buf[4] != DM_PHONE_VER) return 0;
    memset(out, 0, sizeof *out);
    out->ver       = buf[4];
    out->type      = buf[5];
    out->flags     = buf[6];
    out->client_id = dm_phone_rd32(buf + 8);
    out->seq       = dm_phone_rd32(buf + 12);
    out->buttons   = dm_phone_rd64(buf + 16);
    out->lx        = dm_phone_clamp_axis((int16_t)dm_phone_rd16(buf + 24));
    out->ly        = dm_phone_clamp_axis((int16_t)dm_phone_rd16(buf + 26));
    out->rx        = dm_phone_clamp_axis((int16_t)dm_phone_rd16(buf + 28));
    out->ry        = dm_phone_clamp_axis((int16_t)dm_phone_rd16(buf + 30));
    for (int i = 0; i < 3; i++) {
        out->acc[i] = dm_phone_rdf32(buf + 32 + i * 4);
        out->rot[i] = dm_phone_rdf32(buf + 44 + i * 4);
        if (!isfinite(out->acc[i]) || !isfinite(out->rot[i])) {
            out->flags &= (uint8_t)~DM_PHONE_FLAG_MOTION;
            out->acc[0] = out->acc[1] = out->acc[2] = 0;
            out->rot[0] = out->rot[1] = out->rot[2] = 0;
            break;
        }
    }
    if (len > DM_PHONE_PKT_SIZE) {
        size_t o = 0;
        for (size_t i = DM_PHONE_PKT_SIZE; i < len && o + 1 < sizeof out->name; i++) {
            uint8_t c = buf[i];
            if (c == 0) break;
            if (c >= 0x20 && c != 0x7f) out->name[o++] = (char)c;
        }
        out->name[o] = 0;
    }
    return 1;
}

static inline void dm_phone_encode_bin(const dm_phone_pkt *in, uint8_t out[DM_PHONE_PKT_SIZE]) {
    memset(out, 0, DM_PHONE_PKT_SIZE);
    out[0] = 'N'; out[1] = 'X'; out[2] = 'P'; out[3] = 'D';
    out[4] = DM_PHONE_VER;
    out[5] = in->type;
    out[6] = in->flags;
    dm_phone_wr32(out + 8, in->client_id);
    dm_phone_wr32(out + 12, in->seq);
    dm_phone_wr64(out + 16, in->buttons);
    dm_phone_wr16(out + 24, (uint16_t)(int16_t)dm_phone_clamp_axis(in->lx));
    dm_phone_wr16(out + 26, (uint16_t)(int16_t)dm_phone_clamp_axis(in->ly));
    dm_phone_wr16(out + 28, (uint16_t)(int16_t)dm_phone_clamp_axis(in->rx));
    dm_phone_wr16(out + 30, (uint16_t)(int16_t)dm_phone_clamp_axis(in->ry));
    for (int i = 0; i < 3; i++) {
        dm_phone_wrf32(out + 32 + i * 4, in->acc[i]);
        dm_phone_wrf32(out + 44 + i * 4, in->rot[i]);
    }
}

static inline void dm_phone_encode_ack(uint8_t out[DM_PHONE_ACK_SIZE], uint8_t player_1based, uint8_t flags,
                                       uint32_t client_id, float rumble_lo, float rumble_hi) {
    memset(out, 0, DM_PHONE_ACK_SIZE);
    out[0] = 'N'; out[1] = 'X'; out[2] = 'P'; out[3] = 'A';
    out[4] = DM_PHONE_VER;
    out[5] = player_1based;
    out[6] = flags;
    dm_phone_wr32(out + 8, client_id);
    if (rumble_lo < 0.f) rumble_lo = 0.f;
    if (rumble_lo > 1.f) rumble_lo = 1.f;
    if (rumble_hi < 0.f) rumble_hi = 0.f;
    if (rumble_hi > 1.f) rumble_hi = 1.f;
    dm_phone_wr16(out + 12, (uint16_t)(rumble_lo * 65535.f + 0.5f));
    dm_phone_wr16(out + 14, (uint16_t)(rumble_hi * 65535.f + 0.5f));
}

// Helper for tiny flat JSON messages sent by the web controller:
// {"b":1,"lx":0,"ly":0,"rx":0,"ry":0,"sh":0,"m":[ax,ay,az,gx,gy,gz],"name":"iPhone"}
static inline const char *dm_phone_json_find(const char *s, const char *end, const char *key) {
    size_t klen = strlen(key);
    for (const char *p = s; p + klen + 3 <= end; p++) {
        if (*p == '"' && memcmp(p + 1, key, klen) == 0 && p[1 + klen] == '"') {
            const char *q = p + 2 + klen;
            while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) q++;
            if (q < end && *q == ':') {
                q++;
                while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) q++;
                return q;
            }
        }
    }
    return NULL;
}

static inline int dm_phone_parse_json(const char *txt, size_t len, dm_phone_pkt *out) {
    if (!txt || !out || len < 2) return 0;
    const char *end = txt + len;
    memset(out, 0, sizeof *out);
    out->ver = DM_PHONE_VER;
    out->type = DM_PHONE_TYPE_STATE;
    int got_any = 0;

    const char *p;
    if ((p = dm_phone_json_find(txt, end, "t")) != NULL) {
        if (p + 4 <= end && strncmp(p, "\"bye\"", 5) == 0) { out->type = DM_PHONE_TYPE_BYE; return 1; }
        if (p + 5 <= end && strncmp(p, "\"ping\"", 6) == 0) { out->type = DM_PHONE_TYPE_PING; return 1; }
        if (p + 6 <= end && strncmp(p, "\"hello\"", 7) == 0) { out->type = DM_PHONE_TYPE_HELLO; got_any = 1; }
    }
    if ((p = dm_phone_json_find(txt, end, "b")) != NULL) {
        char buf[32]; size_t n = (size_t)(end - p); if (n >= sizeof buf) n = sizeof buf - 1;
        memcpy(buf, p, n); buf[n] = 0;
        out->buttons = (uint64_t)strtoull(buf, NULL, 10);
        got_any = 1;
    }
    const char *akeys[4] = {"lx", "ly", "rx", "ry"};
    int32_t *aptrs[4] = {&out->lx, &out->ly, &out->rx, &out->ry};
    for (int i = 0; i < 4; i++) {
        if ((p = dm_phone_json_find(txt, end, akeys[i])) != NULL) {
            char buf[24]; size_t n = (size_t)(end - p); if (n >= sizeof buf) n = sizeof buf - 1;
            memcpy(buf, p, n); buf[n] = 0;
            *aptrs[i] = dm_phone_clamp_axis((int32_t)strtol(buf, NULL, 10));
            got_any = 1;
        }
    }
    if ((p = dm_phone_json_find(txt, end, "sh")) != NULL && *p == '1') {
        out->flags |= DM_PHONE_FLAG_SHAKE;
        got_any = 1;
    }
    if ((p = dm_phone_json_find(txt, end, "m")) != NULL && *p == '[') {
        p++;
        float vals[6]; int ok = 1;
        for (int i = 0; i < 6; i++) {
            while (p < end && (*p == ' ' || *p == ',' || *p == '\t')) p++;
            if (p >= end) { ok = 0; break; }
            char buf[32]; size_t n = (size_t)(end - p); if (n >= sizeof buf) n = sizeof buf - 1;
            memcpy(buf, p, n); buf[n] = 0;
            char *ep = NULL;
            vals[i] = strtof(buf, &ep);
            if (!ep || ep == buf || !isfinite(vals[i])) { ok = 0; break; }
            p += (size_t)(ep - buf);
        }
        if (ok) {
            out->acc[0] = vals[0]; out->acc[1] = vals[1]; out->acc[2] = vals[2];
            out->rot[0] = vals[3]; out->rot[1] = vals[4]; out->rot[2] = vals[5];
            out->flags |= DM_PHONE_FLAG_MOTION;
            got_any = 1;
        }
    }
    if ((p = dm_phone_json_find(txt, end, "name")) != NULL && *p == '"') {
        p++;
        size_t o = 0;
        while (p < end && *p != '"' && o + 1 < sizeof out->name) {
            unsigned char c = (unsigned char)*p++;
            if (c >= 0x20 && c < 0x7f) out->name[o++] = (char)c;
        }
        out->name[o] = 0;
        got_any = 1;
    }
    return got_any;
}

// ---- Pure-C SHA-1 + Base64 for RFC 6455 Sec-WebSocket-Accept ----
static inline uint32_t dm_phone_rol32(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

static inline void dm_phone_sha1(const uint8_t *data, size_t len, uint8_t digest[20]) {
    uint32_t h0 = 0x67452301u, h1 = 0xEFCDAB89u, h2 = 0x98BADCFEu, h3 = 0x10325476u, h4 = 0xC3D2E1F0u;
    size_t ml = len + 1;
    size_t padded = ((ml + 8 + 63) / 64) * 64;
    uint8_t stack_buf[256];
    uint8_t *msg = padded <= sizeof stack_buf ? stack_buf : (uint8_t *)malloc(padded);
    if (!msg) { memset(digest, 0, 20); return; }
    memset(msg, 0, padded);
    memcpy(msg, data, len);
    msg[len] = 0x80u;
    uint64_t bits = (uint64_t)len * 8u;
    for (int i = 0; i < 8; i++) msg[padded - 1 - i] = (uint8_t)((bits >> (i * 8)) & 0xffu);

    for (size_t off = 0; off < padded; off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++) {
            const uint8_t *b = msg + off + i * 4;
            w[i] = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
        }
        for (int i = 16; i < 80; i++) w[i] = dm_phone_rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d;            k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
            else             { f = b ^ c ^ d;            k = 0xCA62C1D6u; }
            uint32_t tmp = dm_phone_rol32(a, 5) + f + e + k + w[i];
            e = d; d = c; c = dm_phone_rol32(b, 30); b = a; a = tmp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }
    if (msg != stack_buf) free(msg);
    uint32_t hs[5] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; i++) {
        digest[i * 4 + 0] = (uint8_t)(hs[i] >> 24);
        digest[i * 4 + 1] = (uint8_t)(hs[i] >> 16);
        digest[i * 4 + 2] = (uint8_t)(hs[i] >> 8);
        digest[i * 4 + 3] = (uint8_t)(hs[i] & 0xffu);
    }
}

static inline void dm_phone_b64_20(const uint8_t in[20], char out[29]) {
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < 20; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((i + 1 < 20 ? (uint32_t)in[i + 1] : 0u) << 8) | (i + 2 < 20 ? (uint32_t)in[i + 2] : 0u);
        out[o++] = T[(v >> 18) & 63u];
        out[o++] = T[(v >> 12) & 63u];
        out[o++] = (i + 1 < 20) ? T[(v >> 6) & 63u] : '=';
        out[o++] = (i + 2 < 20) ? T[v & 63u] : '=';
    }
    out[o] = 0;
}

static inline int dm_phone_ws_accept_key(const char *sec_key, char out[29]) {
    if (!sec_key) return 0;
    while (*sec_key == ' ' || *sec_key == '\t') sec_key++;
    size_t klen = strlen(sec_key);
    while (klen > 0 && (sec_key[klen - 1] == ' ' || sec_key[klen - 1] == '\t' || sec_key[klen - 1] == '\r' || sec_key[klen - 1] == '\n')) klen--;
    if (klen == 0 || klen > 96) return 0;
    static const char GUID[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    char cat[160];
    memcpy(cat, sec_key, klen);
    memcpy(cat + klen, GUID, sizeof(GUID) - 1);
    uint8_t digest[20];
    dm_phone_sha1((const uint8_t *)cat, klen + sizeof(GUID) - 1, digest);
    dm_phone_b64_20(digest, out);
    return 1;
}

// ---- RFC 6455 WebSocket Frame Decoder / Encoder ----
typedef struct {
    uint8_t  opcode;
    uint8_t  fin;
    size_t   header_len;
    size_t   payload_len;
    uint8_t  masked;
    uint8_t  mask[4];
} dm_ws_frame;

static inline int dm_phone_ws_peek(const uint8_t *buf, size_t len, dm_ws_frame *f) {
    if (len < 2) return 0;
    memset(f, 0, sizeof *f);
    f->fin = (uint8_t)((buf[0] >> 7) & 1u);
    f->opcode = (uint8_t)(buf[0] & 0x0fu);
    f->masked = (uint8_t)((buf[1] >> 7) & 1u);
    uint64_t plen = (uint64_t)(buf[1] & 0x7fu);
    size_t hdr = 2;
    if (plen == 126) {
        if (len < 4) return 0;
        plen = ((uint64_t)buf[2] << 8) | buf[3];
        hdr = 4;
    } else if (plen == 127) {
        if (len < 10) return 0;
        plen = 0;
        for (int i = 0; i < 8; i++) plen = (plen << 8) | buf[2 + i];
        hdr = 10;
    }
    if (plen > 65536) return -1;
    if (f->masked) {
        if (len < hdr + 4) return 0;
        memcpy(f->mask, buf + hdr, 4);
        hdr += 4;
    }
    if (len < hdr + (size_t)plen) return 0;
    f->header_len = hdr;
    f->payload_len = (size_t)plen;
    return 1;
}

static inline void dm_phone_ws_unmask(const dm_ws_frame *f, const uint8_t *src, uint8_t *dst) {
    for (size_t i = 0; i < f->payload_len; i++) {
        dst[i] = f->masked ? (uint8_t)(src[i] ^ f->mask[i & 3u]) : src[i];
    }
}

static inline size_t dm_phone_ws_build(uint8_t opcode, const uint8_t *payload, size_t plen, uint8_t *out, size_t cap) {
    size_t hdr = (plen < 126) ? 2 : 4;
    if (plen > 65535 || hdr + plen > cap) return 0;
    out[0] = (uint8_t)(0x80u | (opcode & 0x0fu));
    if (plen < 126) {
        out[1] = (uint8_t)plen;
    } else {
        out[1] = 126;
        out[2] = (uint8_t)((plen >> 8) & 0xffu);
        out[3] = (uint8_t)(plen & 0xffu);
    }
    if (plen && payload) memcpy(out + hdr, payload, plen);
    return hdr + plen;
}
