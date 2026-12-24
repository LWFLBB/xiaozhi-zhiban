#ifndef ZHIBAN_LICENSE_H
#define ZHIBAN_LICENSE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>

/* 店主 Ed25519 公钥（32字节，只用于验签，反编译也无法推导出私钥） */
static const uint8_t ZB_ED25519_PUBKEY[32] = {
    0x22, 0x0f, 0xf7, 0xf9, 0xb7, 0xa5, 0xf4, 0x15,
    0xc3, 0xaf, 0xe5, 0xf8, 0xdb, 0x69, 0x40, 0x33,
    0x9e, 0x1d, 0x79, 0xe4, 0x8e, 0x9e, 0x48, 0xd7,
    0xec, 0x78, 0x69, 0xc7, 0x75, 0x49, 0xea, 0x94
};

#define ZB_LICENSE_FILE "/var/upgrade/pro_license.key"

/* ==================== 紧凑 SHA-512 & TweetNaCl Ed25519 验签 ==================== */
typedef int64_t zb_gf[16];
typedef uint8_t zb_u8;
typedef uint32_t zb_u32;
typedef uint64_t zb_u64;

static const zb_gf ZB_GF0 = {0};
static const zb_gf ZB_GF1 = {1};
static const zb_gf ZB_D   = {0x78a3,0x1359,0x4dca,0x75eb,0xd8ab,0x4141,0x0a4d,0x0070,0xe898,0x7779,0x4079,0x8cc7,0xfe73,0x2b6f,0x6cee,0x5203};
static const zb_gf ZB_X   = {0xd51a,0x8f25,0x2d60,0xc956,0xa7b2,0x9525,0xc760,0x692c,0xdc5c,0xfdd6,0xe231,0xc0a4,0x53fe,0xcd6e,0x36d3,0x2169};
static const zb_gf ZB_Y   = {0x6658,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666,0x6666};

static zb_u64 zb_ror64(zb_u64 x, int c) { return (x >> c) | (x << (64 - c)); }

static zb_u64 zb_dl64(const zb_u8 *x) {
    zb_u64 u = 0;
    for (int i = 0; i < 8; i++) u = (u << 8) | x[i];
    return u;
}

static void zb_ts64(zb_u8 *x, zb_u64 u) {
    for (int i = 7; i >= 0; --i) { x[i] = (zb_u8)(u & 0xff); u >>= 8; }
}

static void zb_sha512_blocks(zb_u8 *h, const zb_u8 *m, size_t n) {
    static const zb_u64 K[80] = {
        0x428a2f98d728ae22ULL,0x7137449123ef65cdULL,0xb5c0fbcfec4d3b2fULL,0xe9b5dba58189dbbcULL,
        0x3956c25bf348b538ULL,0x59f111f1b605d019ULL,0x923f82a4af194f9bULL,0xab1c5ed5da6d8118ULL,
        0xd807aa98a3030242ULL,0x12835b0145706fbeULL,0x243185be4ee4b28cULL,0x550c7dc3d5ffb4e2ULL,
        0x72be5d74f27b896fULL,0x80deb1fe3b1696b1ULL,0x9bdc06a725c71235ULL,0xc19bf174cf692694ULL,
        0xe49b69c19ef14ad2ULL,0xefbe4786384f25e3ULL,0x0fc19dc68b8cd5b5ULL,0x240ca1cc77ac9c65ULL,
        0x2de92c6f592b0275ULL,0x4a7484aa6ea6e483ULL,0x5cb0a9dcbd41fbd4ULL,0x76f988da831153b5ULL,
        0x983e5152ee66dfabULL,0xa831c66d2db43210ULL,0xb00327c898fb213fULL,0xbf597fc7beef0ee4ULL,
        0xc6e00bf33da88fc2ULL,0xd5a79147930aa725ULL,0x06ca6351e003826fULL,0x142929670a0e6e70ULL,
        0x27b70a8546d22ffcULL,0x2e1b21385c26c926ULL,0x4d2c6dfc5ac42aedULL,0x53380d139d95b3dfULL,
        0x650a73548baf63deULL,0x766a0abb3c77b2a8ULL,0x81c2c92e47edaee6ULL,0x92722c851482353bULL,
        0xa2bfe8a14cf10364ULL,0xa81a664bbc423001ULL,0xc24b8b70d0f89791ULL,0xc76c51a30654be30ULL,
        0xd192e819d6ef5218ULL,0xd69906245565a910ULL,0xf40e35855771202aULL,0x106aa07032bbd1b8ULL,
        0x19a4c116b8d2d0c8ULL,0x1e376c085141ab53ULL,0x2748774cdf8eeb99ULL,0x34b0bcb5e19b48a8ULL,
        0x391c0cb3c5c95a63ULL,0x4ed8aa4ae3418acbULL,0x5b9cca4f7763e373ULL,0x682e6ff3d6b2b8a3ULL,
        0x748f82ee5defb2fcULL,0x78a5636f43172f60ULL,0x84c87814a1f0ab72ULL,0x8cc702081a6439ecULL,
        0x90befffa23631e28ULL,0xa4506cebde82bde9ULL,0xbef9a3f7b2c67915ULL,0xc67178f2e372532bULL,
        0xca273eceea26619cULL,0xd186b8c721c0c207ULL,0xeada7dd6cde0eb1eULL,0xf57d4f7fee6ed178ULL,
        0x06f067aa72176fbaULL,0x0a637dc5a2c898a6ULL,0x113f9804bef90daeULL,0x1b710b35131c471bULL,
        0x28db77f523047d84ULL,0x32caab7b40c72493ULL,0x3c9ebe0a15c9bebcULL,0x431d67c49c100d4cULL,
        0x4cc5d4becb3e42b6ULL,0x597f299cfc657e2aULL,0x5fcb6fab3ad6faecULL,0x6c44198c4a475817ULL
    };
    zb_u64 z[8], a[8], w[16], t1, t2;
    for (int i = 0; i < 8; i++) z[i] = a[i] = zb_dl64(h + 8 * i);
    while (n >= 128) {
        for (int i = 0; i < 16; i++) w[i] = zb_dl64(m + 8 * i);
        for (int i = 0; i < 80; i++) {
            zb_u64 b[8];
            for (int j = 0; j < 8; j++) b[j] = a[j];
            t1 = a[7] + (zb_ror64(a[4], 14) ^ zb_ror64(a[4], 18) ^ zb_ror64(a[4], 41))
                 + ((a[4] & a[5]) ^ ((~a[4]) & a[6])) + K[i] + w[i % 16];
            t2 = (zb_ror64(a[0], 28) ^ zb_ror64(a[0], 34) ^ zb_ror64(a[0], 39))
                 + ((a[0] & a[1]) ^ (a[0] & a[2]) ^ (a[1] & a[2]));
            b[7] = t1 + t2;
            zb_u64 b4 = a[3] + t1;
            for (int j = 7; j > 0; j--) a[j] = a[j - 1];
            a[0] = b[7];
            a[4] = b4;
            if ((i % 16) == 15) {
                for (int j = 0; j < 16; j++) {
                    zb_u64 s0 = w[(j + 1) % 16];
                    s0 = zb_ror64(s0, 1) ^ zb_ror64(s0, 8) ^ (s0 >> 7);
                    zb_u64 s1 = w[(j + 14) % 16];
                    s1 = zb_ror64(s1, 19) ^ zb_ror64(s1, 61) ^ (s1 >> 6);
                    w[j] += w[(j + 9) % 16] + s0 + s1;
                }
            }
        }
        for (int i = 0; i < 8; i++) z[i] = (a[i] += z[i]);
        m += 128; n -= 128;
    }
    for (int i = 0; i < 8; i++) zb_ts64(h + 8 * i, z[i]);
}

static void zb_sha512(zb_u8 *out, const zb_u8 *m, size_t n) {
    static const zb_u8 iv[64] = {
        0x6a,0x09,0xe6,0x67,0xf3,0xbc,0xc9,0x08, 0xbb,0x67,0xae,0x85,0x84,0xca,0xa7,0x3b,
        0x3c,0x6e,0xf3,0x72,0xfe,0x94,0xf8,0x2b, 0xa5,0x4f,0xf5,0x3a,0x5f,0x1d,0x36,0xf1,
        0x51,0x0e,0x52,0x7f,0xad,0xe6,0x82,0xd1, 0x9b,0x05,0x68,0x8c,0x2b,0x3e,0x6c,0x1f,
        0x1f,0x83,0xd9,0xab,0xfb,0x41,0xbd,0x6b, 0x5b,0xe0,0xcd,0x19,0x13,0x7e,0x21,0x79
    };
    zb_u8 h[64];
    memcpy(h, iv, 64);
    size_t full = n & ~(size_t)127;
    if (full) zb_sha512_blocks(h, m, full);
    zb_u8 x[256];
    memset(x, 0, sizeof(x));
    size_t rem = n - full;
    if (rem) memcpy(x, m + full, rem);
    x[rem] = 0x80;
    size_t pad = (rem < 112) ? 128 : 256;
    zb_ts64(x + pad - 8, (zb_u64)n * 8ULL);
    zb_sha512_blocks(h, x, pad);
    memcpy(out, h, 64);
}

static void zb_car25519(zb_gf o) {
    for (int i = 0; i < 16; i++) {
        o[i] += (1LL << 16);
        int64_t c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
        o[i] -= c * 65536LL;
    }
}

static void zb_sel25519(zb_gf p, zb_gf q, int b) {
    int64_t c = ~(b - 1);
    for (int i = 0; i < 16; i++) {
        int64_t t = c & (p[i] ^ q[i]);
        p[i] ^= t; q[i] ^= t;
    }
}

static void zb_pack25519(zb_u8 *o, const zb_gf n) {
    zb_gf m, t;
    for (int i = 0; i < 16; i++) t[i] = n[i];
    zb_car25519(t); zb_car25519(t); zb_car25519(t);
    for (int j = 0; j < 2; j++) {
        m[0] = t[0] - 0xffed;
        for (int i = 1; i < 15; i++) {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        int b = (int)((m[15] >> 16) & 1);
        m[14] &= 0xffff;
        zb_sel25519(t, m, 1 - b);
    }
    for (int i = 0; i < 16; i++) {
        o[2 * i] = (zb_u8)(t[i] & 0xff);
        o[2 * i + 1] = (zb_u8)(t[i] >> 8);
    }
}

static int zb_neq25519(const zb_gf a, const zb_gf b) {
    zb_u8 c[32], d[32];
    zb_pack25519(c, a); zb_pack25519(d, b);
    zb_u32 r = 0;
    for (int i = 0; i < 32; i++) r |= (zb_u32)(c[i] ^ d[i]);
    return (1 & ((r - 1) >> 8)) - 1;
}

static zb_u8 zb_par25519(const zb_gf a) {
    zb_u8 d[32]; zb_pack25519(d, a); return d[0] & 1;
}

static void zb_unpack25519(zb_gf o, const zb_u8 *n) {
    for (int i = 0; i < 16; i++) o[i] = n[2 * i] + ((int64_t)n[2 * i + 1] << 8);
    o[15] &= 0x7fff;
}

static void zb_A(zb_gf o, const zb_gf a, const zb_gf b) { for (int i = 0; i < 16; i++) o[i] = a[i] + b[i]; }
static void zb_Z(zb_gf o, const zb_gf a, const zb_gf b) { for (int i = 0; i < 16; i++) o[i] = a[i] - b[i]; }

static void zb_M(zb_gf o, const zb_gf a, const zb_gf b) {
    int64_t t[31] = {0};
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 16; j++)
            t[i + j] += a[i] * b[j];
    for (int i = 0; i < 15; i++) t[i] += 38 * t[i + 16];
    for (int i = 0; i < 16; i++) o[i] = t[i];
    zb_car25519(o); zb_car25519(o);
}

static void zb_S(zb_gf o, const zb_gf a) { zb_M(o, a, a); }

static void zb_inv25519(zb_gf o, const zb_gf i) {
    zb_gf c;
    for (int a = 0; a < 16; a++) c[a] = i[a];
    for (int a = 253; a >= 0; a--) {
        zb_S(c, c);
        if (a != 2 && a != 4) zb_M(c, c, i);
    }
    for (int a = 0; a < 16; a++) o[a] = c[a];
}

static void zb_pow2523(zb_gf o, const zb_gf i) {
    zb_gf c;
    for (int a = 0; a < 16; a++) c[a] = i[a];
    for (int a = 250; a >= 0; a--) {
        zb_S(c, c);
        if (a != 1) zb_M(c, c, i);
    }
    for (int a = 0; a < 16; a++) o[a] = c[a];
}

static void zb_set25519(zb_gf r, const zb_gf a) { for (int i = 0; i < 16; i++) r[i] = a[i]; }

static void zb_add(zb_gf p[4], zb_gf q[4]) {
    zb_gf a, b, c, d, t, e, f, g, h;
    zb_Z(a, p[1], p[0]); zb_Z(t, q[1], q[0]); zb_M(a, a, t);
    zb_A(b, p[0], p[1]); zb_A(t, q[0], q[1]); zb_M(b, b, t);
    zb_M(c, p[3], q[3]); zb_M(c, c, ZB_D); zb_A(c, c, c);
    zb_M(d, p[2], q[2]); zb_A(d, d, d);
    zb_Z(e, b, a); zb_Z(f, d, c); zb_A(g, d, c); zb_A(h, b, a);
    zb_M(p[0], e, f); zb_M(p[1], h, g); zb_M(p[2], g, f); zb_M(p[3], e, h);
}

static void zb_cswap(zb_gf p[4], zb_gf q[4], zb_u8 b) {
    for (int i = 0; i < 4; i++) zb_sel25519(p[i], q[i], b);
}

static void zb_pack_pt(zb_u8 *r, zb_gf p[4]) {
    zb_gf tx, ty, zi;
    zb_inv25519(zi, p[2]);
    zb_M(tx, p[0], zi); zb_M(ty, p[1], zi);
    zb_pack25519(r, ty);
    r[31] ^= (zb_u8)(zb_par25519(tx) << 7);
}

static void zb_scalarmult(zb_gf p[4], zb_gf q[4], const zb_u8 *s) {
    zb_set25519(p[0], ZB_GF0); zb_set25519(p[1], ZB_GF1);
    zb_set25519(p[2], ZB_GF1); zb_set25519(p[3], ZB_GF0);
    for (int i = 255; i >= 0; --i) {
        zb_u8 b = (s[i / 8] >> (i & 7)) & 1;
        zb_cswap(p, q, b);
        zb_add(q, p);
        zb_add(p, p);
        zb_cswap(p, q, b);
    }
}

static void zb_scalarbase(zb_gf p[4], const zb_u8 *s) {
    zb_gf q[4];
    zb_set25519(q[0], ZB_X); zb_set25519(q[1], ZB_Y);
    zb_set25519(q[2], ZB_GF1); zb_M(q[3], ZB_X, ZB_Y);
    zb_scalarmult(p, q, s);
}

static int zb_unpackneg(zb_gf r[4], const zb_u8 p[32]) {
    zb_gf t, chk, num, den, den2, den4, den6;
    zb_set25519(r[2], ZB_GF1);
    zb_unpack25519(r[1], p);
    zb_S(num, r[1]); zb_M(den, num, ZB_D);
    zb_Z(num, num, r[2]); zb_A(den, r[2], den);
    zb_S(den2, den); zb_S(den4, den2); zb_M(den6, den4, den2);
    zb_M(t, den6, num); zb_M(t, t, den);
    zb_pow2523(t, t); zb_M(t, t, num); zb_M(t, t, den);
    zb_M(t, t, den); zb_M(r[0], t, den);
    zb_S(chk, r[0]); zb_M(chk, chk, den);
    if (zb_neq25519(chk, num)) {
        static const zb_gf ZB_I = {0xa0b0,0x4a0e,0x1b27,0xc4ee,0xe478,0xad2f,0x1806,0x2f43,0xd7a7,0x3dfb,0x0099,0x2b4d,0xdf0b,0x4fc1,0x2480,0x2b83};
        zb_M(r[0], r[0], ZB_I);
    }
    zb_S(chk, r[0]); zb_M(chk, chk, den);
    if (zb_neq25519(chk, num)) return -1;
    if (zb_par25519(r[0]) == (p[31] >> 7)) zb_Z(r[0], ZB_GF0, r[0]);
    zb_M(r[3], r[0], r[1]);
    return 0;
}

static void zb_reduce(zb_u8 *r) {
    static const zb_u64 L[32] = {
        0xed,0xd3,0xf5,0x5c,0x1a,0x63,0x12,0x58,0xd6,0x9c,0xf7,0xa2,0xde,0xf9,0xde,0x14,
        0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0x10
    };
    int64_t x[64];
    for (int i = 0; i < 64; i++) x[i] = r[i];
    for (int i = 63; i >= 32; --i) {
        int64_t carry = 0;
        for (int j = i - 32, k = i - 12; j < k; ++j) {
            x[j] += carry - 16 * x[i] * (int64_t)L[j - (i - 32)];
            carry = (x[j] + 128) >> 8;
            x[j] -= carry * 256LL;
        }
        x[i - 12] += carry;
        x[i] = 0;
    }
    int64_t carry = 0;
    for (int j = 0; j < 32; j++) {
        x[j] += carry - (x[31] >> 4) * (int64_t)L[j];
        carry = x[j] >> 8;
        x[j] &= 255;
    }
    for (int j = 0; j < 32; j++) x[j] -= carry * (int64_t)L[j];
    for (int i = 0; i < 32; i++) { x[i + 1] += x[i] >> 8; r[i] = (zb_u8)(x[i] & 255); }
}

static bool zb_ed25519_verify(const zb_u8 sig[64], const zb_u8 *msg, size_t mlen, const zb_u8 pk[32]) {
    zb_gf p[4], q[4];
    if (zb_unpackneg(q, pk) != 0) return false;

    zb_u8 buf[256];
    if (64 + mlen > sizeof(buf)) return false;
    memcpy(buf, sig, 32);
    memcpy(buf + 32, pk, 32);
    memcpy(buf + 64, msg, mlen);

    zb_u8 hfull[64];
    zb_sha512(hfull, buf, 64 + mlen);
    zb_reduce(hfull);

    zb_scalarmult(p, q, hfull);
    zb_scalarbase(q, sig + 32);
    zb_add(p, q);
    zb_u8 t[32];
    zb_pack_pt(t, p);

    zb_u32 diff = 0;
    for (int i = 0; i < 32; i++) diff |= (zb_u32)(t[i] ^ sig[i]);
    return diff == 0;
}

/* ==================== 设备机器码与本地授权校验 ==================== */
static bool zb_read_valid_mac(char clean[13]) {
    memcpy(clean, "000000000000", 13);
    const char *paths[2] = { "/sys/class/net/wlan0/address", "/sys/class/net/eth0/address" };
    for (int p = 0; p < 2; p++) {
        FILE *f = fopen(paths[p], "r");
        if (!f) continue;
        char raw[64] = {0};
        if (fgets(raw, sizeof(raw), f)) {
            char tmp[13] = {0};
            int j = 0;
            for (int i = 0; raw[i] && j < 12; i++) {
                char c = raw[i];
                if (c >= 'A' && c <= 'F') c = (char)(c - 'A' + 'a');
                if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')) tmp[j++] = c;
            }
            if (j == 12 && strcmp(tmp, "000000000000") != 0) {
                memcpy(clean, tmp, 13);
                fclose(f);
                return true;
            }
        }
        fclose(f);
    }
    return false;
}

static bool zb_read_hw_serial(char serial[32]) {
    memcpy(serial, "00000000", 9);
    FILE *f = fopen("/proc/cmdline", "r");
    if (!f) return false;
    char cmd[1024] = {0};
    size_t n = fread(cmd, 1, sizeof(cmd) - 1, f);
    fclose(f);
    cmd[n] = '\0';
    const char *p = strstr(cmd, "androidboot.serialno=");
    if (!p) return false;
    p += 21;
    char tmp[32] = {0};
    int j = 0;
    bool non_zero = false;
    for (int i = 0; p[i] && p[i] != ' ' && p[i] != '\t' && p[i] != '\r' && p[i] != '\n' && j < 30; i++) {
        char c = p[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z')) {
            if (c != '0') non_zero = true;
            tmp[j++] = c;
        }
    }
    tmp[j] = '\0';
    if (j > 0 && non_zero) {
        memcpy(serial, tmp, (size_t)j + 1);
        return true;
    }
    return false;
}

static void zb_get_machine_id_v1(char *out, size_t out_sz) {
    char clean[13];
    zb_read_valid_mac(clean);
    uint32_t h = 2166136261u;
    for (int i = 0; i < 12; i++) {
        h ^= (uint8_t)clean[i];
        h *= 16777619u;
    }
    snprintf(out, out_sz, "ZB-%08X", h);
}

static void zb_get_machine_id(char *out, size_t out_sz) {
    char clean[13];
    char serial[32];
    zb_read_valid_mac(clean);
    zb_read_hw_serial(serial);
    uint32_t h = 2166136261u;
    for (int i = 0; serial[i]; i++) {
        h ^= (uint8_t)serial[i];
        h *= 16777619u;
    }
    h ^= (uint8_t)':';
    h *= 16777619u;
    for (int i = 0; i < 12; i++) {
        h ^= (uint8_t)clean[i];
        h *= 16777619u;
    }
    snprintf(out, out_sz, "ZB2-%08X", h);
}

static int zb_b64url_val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '-' || c == '+') return 62;
    if (c == '_' || c == '/') return 63;
    return -1;
}

static bool zb_verify_license_token(const char *token, const char *machine_id) {
    if (!token || !machine_id || !machine_id[0]) return false;
    while (*token == ' ' || *token == '\t' || *token == '\r' || *token == '\n') token++;
    if (strncmp(token, "ZBPRO-", 6) != 0) return false;
    const char *b64 = token + 6;
    char clean_b64[128];
    int blen = 0;
    for (int i = 0; b64[i] && blen < 120; i++) {
        char c = b64[i];
        if (c == '=' || c == ' ' || c == '\t' || c == '\r' || c == '\n') break;
        if (zb_b64url_val(c) < 0) return false;
        clean_b64[blen++] = c;
    }
    if (blen < 85 || blen > 88) return false;

    uint8_t sig[68];
    int out_len = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (int i = 0; i < blen; i++) {
        int v = zb_b64url_val(clean_b64[i]);
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (out_len < (int)sizeof(sig)) sig[out_len++] = (uint8_t)((acc >> bits) & 0xff);
        }
    }
    if (out_len != 64) return false;

    char msg[64];
    int mlen = snprintf(msg, sizeof(msg), "ZBPRO:%s", machine_id);
    if (mlen <= 6 || mlen >= (int)sizeof(msg)) return false;
    return zb_ed25519_verify(sig, (const uint8_t *)msg, (size_t)mlen, ZB_ED25519_PUBKEY);
}

static bool zb_is_pro_activated(void) {
    static time_t last_mtime = 0;
    static ino_t last_ino = 0;
    static char last_mid[32] = {0};
    static bool cached_ok = false;
    struct stat st;
    if (stat(ZB_LICENSE_FILE, &st) != 0) {
        last_mtime = 0; last_ino = 0; last_mid[0] = '\0'; cached_ok = false;
        return false;
    }

    char clean[13];
    bool mac_ready = zb_read_valid_mac(clean);
    char mid[32];
    zb_get_machine_id(mid, sizeof(mid));
    if (mac_ready &&
        st.st_mtime == last_mtime &&
        st.st_ino == last_ino &&
        last_mid[0] != '\0' &&
        strcmp(mid, last_mid) == 0) {
        return cached_ok;
    }

    FILE *f = fopen(ZB_LICENSE_FILE, "r");
    if (!f) return false;
    char buf[192] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';

    bool ok = zb_verify_license_token(buf, mid);
    if (!ok) {
        char mid_v1[32];
        zb_get_machine_id_v1(mid_v1, sizeof(mid_v1));
        ok = zb_verify_license_token(buf, mid_v1);
    }
    if (mac_ready || ok) {
        last_mtime = st.st_mtime;
        last_ino = st.st_ino;
        snprintf(last_mid, sizeof(last_mid), "%s", mid);
        cached_ok = ok;
    }
    return ok;
}

/* ==================== 首次联网 24 小时全功能 Pro 试用（sair / xwebd / launcher 共用） ==================== */
#define ZB_TRIAL_TS_PATH      "/var/upgrade/.sys_ts"
#define ZB_TRIAL_DURATION_SEC 86400
#define ZB_TIME_VALID_MIN     1700000000L

static void zb_trial_touch(void) {
    if (zb_is_pro_activated()) return;
    time_t now = time(NULL);
    if (now < ZB_TIME_VALID_MIN) return;

    char mid[32] = {0};
    zb_get_machine_id(mid, sizeof(mid));
    if (!mid[0]) return;

    FILE *f = fopen(ZB_TRIAL_TS_PATH, "r");
    if (f) {
        char fmid[32] = {0};
        long fts = 0;
        char line[96];
        while (fgets(line, sizeof(line), f)) {
            char *nl = strpbrk(line, "\r\n");
            if (nl) *nl = '\0';
            if (strncmp(line, "mid=", 4) == 0) snprintf(fmid, sizeof(fmid), "%s", line + 4);
            else if (strncmp(line, "ts=", 3) == 0) fts = atol(line + 3);
        }
        fclose(f);
        if (fts >= ZB_TIME_VALID_MIN && strcmp(fmid, mid) == 0) return;
    }

    FILE *wf = fopen(ZB_TRIAL_TS_PATH ".tmp", "w");
    if (wf) {
        fprintf(wf, "mid=%s\nts=%ld\n", mid, (long)now);
        fclose(wf);
        rename(ZB_TRIAL_TS_PATH ".tmp", ZB_TRIAL_TS_PATH);
    }
}

/* 返回 24 小时试用剩余秒数；已激活 Pro、未联网校时或已到期均返回 0 */
static int zb_trial_rem_sec(void) {
    if (zb_is_pro_activated()) return 0;
    zb_trial_touch();
    time_t now = time(NULL);
    if (now < ZB_TIME_VALID_MIN) return 0;

    FILE *f = fopen(ZB_TRIAL_TS_PATH, "r");
    if (!f) return 0;
    char fmid[32] = {0};
    long fts = 0;
    char line[96];
    while (fgets(line, sizeof(line), f)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = '\0';
        if (strncmp(line, "mid=", 4) == 0) snprintf(fmid, sizeof(fmid), "%s", line + 4);
        else if (strncmp(line, "ts=", 3) == 0) fts = atol(line + 3);
    }
    fclose(f);

    char mid[32] = {0};
    zb_get_machine_id(mid, sizeof(mid));
    if (fts < ZB_TIME_VALID_MIN || !fmid[0] || strcmp(fmid, mid) != 0) return 0;
    if (now < fts) return 0;
    long elapsed = (long)(now - fts);
    if (elapsed >= ZB_TRIAL_DURATION_SEC) return 0;
    return (int)(ZB_TRIAL_DURATION_SEC - elapsed);
}

static bool zb_is_trial_active(void) {
    return (!zb_is_pro_activated() && zb_trial_rem_sec() > 0);
}

static bool zb_has_pro_access(void) {
    return (zb_is_pro_activated() || zb_is_trial_active());
}

/* 兼容旧调用：试用期内或已激活 Pro 返回 99，否则返回 0 */
static int zb_trial_left(void) {
    return zb_has_pro_access() ? 99 : 0;
}

#endif /* ZHIBAN_LICENSE_H */
