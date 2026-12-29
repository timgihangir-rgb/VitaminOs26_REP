/* P-256 (secp256r1) ECDH для TLS 1.3 клиента браузера.
 *
 * Поле p = 2^256 - 2^224 + 2^192 + 2^96 - 1, арифметика в форме
 * Монтгомери (R = 2^256). Точки — в якобиевых координатах.
 * Только ECDH: подписи не проверяются (как и в TLS-клиенте).
 */

#include "tls_p256.h"

typedef struct {
    uint64_t v[4];
} fe;

typedef struct {
    fe x, y, z;
    int inf;
} pt;

static const fe P = {{0xffffffffffffffffULL, 0x00000000ffffffffULL,
                      0x0000000000000000ULL, 0xffffffff00000001ULL}};
static const fe MONT_ONE = {{0x0000000000000001ULL, 0xffffffff00000000ULL,
                             0xffffffffffffffffULL, 0x00000000fffffffeULL}};
static const fe MONT_R2 = {{0x0000000000000003ULL, 0xfffffffbffffffffULL,
                            0xfffffffffffffffeULL, 0x00000004fffffffdULL}};
static const fe MONT_B = {{0xd89cdf6229c4bddfULL, 0xacf005cd78843090ULL,
                           0xe5a220abf7212ed6ULL, 0xdc30061d04874834ULL}};
static const uint64_t P_MINUS_2[4] = {0xfffffffffffffffdULL, 0x00000000ffffffffULL,
                                      0x0000000000000000ULL, 0xffffffff00000001ULL};

static int fe_cmp(const fe *a, const fe *b) {
    for (int i = 3; i >= 0; i--) {
        if (a->v[i] < b->v[i]) return -1;
        if (a->v[i] > b->v[i]) return 1;
    }
    return 0;
}

static int fe_is_zero(const fe *a) {
    return (a->v[0] | a->v[1] | a->v[2] | a->v[3]) == 0;
}

static void fe_sub_p(fe *r) {
    uint64_t borrow = 0;
    for (int i = 0; i < 4; i++) {
        unsigned __int128 ai = r->v[i];
        unsigned __int128 bi = (unsigned __int128)P.v[i] + borrow;
        r->v[i] = (uint64_t)(ai - bi);
        borrow = (ai < bi) ? 1 : 0;
    }
}

static void fe_add(fe *r, const fe *a, const fe *b) {
    uint64_t carry = 0;
    fe t;
    for (int i = 0; i < 4; i++) {
        unsigned __int128 s = (unsigned __int128)a->v[i] + b->v[i] + carry;
        t.v[i] = (uint64_t)s;
        carry = (uint64_t)(s >> 64);
    }
    if (carry || fe_cmp(&t, &P) >= 0) fe_sub_p(&t);
    *r = t;
}

static void fe_sub(fe *r, const fe *a, const fe *b) {
    uint64_t borrow = 0;
    fe t;
    for (int i = 0; i < 4; i++) {
        unsigned __int128 ai = a->v[i];
        unsigned __int128 bi = (unsigned __int128)b->v[i] + borrow;
        t.v[i] = (uint64_t)(ai - bi);
        borrow = (ai < bi) ? 1 : 0;
    }
    if (borrow) {
        uint64_t carry = 0;
        for (int i = 0; i < 4; i++) {
            unsigned __int128 s = (unsigned __int128)t.v[i] + P.v[i] + carry;
            t.v[i] = (uint64_t)s;
            carry = (uint64_t)(s >> 64);
        }
    }
    *r = t;
}

/* Монтгомери: r = a * b * R^-1 mod p. */
static void fe_mul(fe *r, const fe *a, const fe *b) {
    uint64_t t[10] = {0};
    for (int i = 0; i < 4; i++) {
        uint64_t carry = 0;
        for (int j = 0; j < 4; j++) {
            unsigned __int128 s = (unsigned __int128)a->v[i] * b->v[j] +
                                  t[i + j] + carry;
            t[i + j] = (uint64_t)s;
            carry = (uint64_t)(s >> 64);
        }
        int k = i + 4;
        while (carry) {
            unsigned __int128 s = (unsigned __int128)t[k] + carry;
            t[k] = (uint64_t)s;
            carry = (uint64_t)(s >> 64);
            k++;
        }
    }
    for (int i = 0; i < 4; i++) {
        /* n0inv = -p^-1 mod 2^64 = 1, поэтому m = t[i]. */
        uint64_t m = t[i];
        uint64_t carry = 0;
        for (int j = 0; j < 4; j++) {
            unsigned __int128 s = (unsigned __int128)m * P.v[j] +
                                  t[i + j] + carry;
            t[i + j] = (uint64_t)s;
            carry = (uint64_t)(s >> 64);
        }
        int k = i + 4;
        while (carry) {
            unsigned __int128 s = (unsigned __int128)t[k] + carry;
            t[k] = (uint64_t)s;
            carry = (uint64_t)(s >> 64);
            k++;
        }
    }
    fe out;
    for (int i = 0; i < 4; i++) out.v[i] = t[4 + i];
    if (t[8] || fe_cmp(&out, &P) >= 0) fe_sub_p(&out);
    *r = out;
}

static void fe_sqr(fe *r, const fe *a) { fe_mul(r, a, a); }

static void fe_from_normal(fe *r, const uint64_t in[4]) {
    fe n;
    for (int i = 0; i < 4; i++) n.v[i] = in[i];
    fe_mul(r, &n, &MONT_R2);
}

static int fe_from_bytes_mod(fe *r, const uint8_t b[32]) {
    uint64_t n[4];
    fe raw;
    for (int i = 0; i < 4; i++) {
        uint64_t w = 0;
        for (int k = 0; k < 8; k++)
            w = (w << 8) | b[(3 - i) * 8 + k];
        n[i] = w;
    }
    for (int i = 0; i < 4; i++) raw.v[i] = n[i];
    if (fe_cmp(&raw, &P) >= 0) return -1;
    fe_from_normal(r, n);
    return 0;
}

static void fe_to_bytes(const fe *a, uint8_t b[32]) {
    fe n, one;
    for (int i = 0; i < 4; i++) one.v[i] = (i == 0) ? 1 : 0;
    fe_mul(&n, a, &one);
    for (int i = 0; i < 4; i++) {
        uint64_t w = n.v[3 - i];
        for (int k = 0; k < 8; k++)
            b[i * 8 + k] = (uint8_t)(w >> (56 - k * 8));
    }
}

static void fe_inv(fe *r, const fe *a) {
    fe res = MONT_ONE;
    for (int i = 255; i >= 0; i--) {
        fe_sqr(&res, &res);
        if ((P_MINUS_2[i / 64] >> (i % 64)) & 1) fe_mul(&res, &res, a);
    }
    *r = res;
}

static void pt_inf(pt *p) {
    p->inf = 1;
    p->x.v[0] = p->x.v[1] = p->x.v[2] = p->x.v[3] = 0;
    p->y = p->x;
    p->z = p->x;
}

static void pt_double(pt *r, const pt *p) {
    fe z2, xm, xp, m, t, y2, xy2, s, x3, y3, z3, y4;
    if (p->inf || fe_is_zero(&p->y)) { pt_inf(r); return; }
    fe_sqr(&z2, &p->z);
    fe_sub(&xm, &p->x, &z2);
    fe_add(&xp, &p->x, &z2);
    fe_mul(&m, &xm, &xp);
    fe_add(&t, &m, &m);
    fe_add(&m, &m, &t); /* 3*xm*xp */
    fe_sqr(&y2, &p->y);
    fe_mul(&xy2, &p->x, &y2);
    fe_add(&t, &xy2, &xy2);
    fe_add(&s, &t, &t); /* 4*X*Y^2 */
    fe_sqr(&x3, &m);
    fe_add(&t, &s, &s);
    fe_sub(&x3, &x3, &t); /* M^2 - 2S */
    fe_sqr(&y4, &y2);
    fe_add(&t, &y4, &y4);
    fe_add(&t, &t, &t);
    fe_add(&t, &t, &t); /* 8*Y^4 */
    fe_sub(&y3, &s, &x3);
    fe_mul(&y3, &m, &y3);
    fe_sub(&y3, &y3, &t);
    fe_mul(&z3, &p->y, &p->z);
    fe_add(&z3, &z3, &z3);
    r->x = x3;
    r->y = y3;
    r->z = z3;
    r->inf = 0;
}

static void pt_add(pt *r, const pt *p, const pt *q) {
    fe z1z1, z2z2, u1, u2, s1, s2, h, i2, j, rr, v, t, x3, y3, z3;
    if (p->inf) { *r = *q; return; }
    if (q->inf) { *r = *p; return; }
    fe_sqr(&z1z1, &p->z);
    fe_sqr(&z2z2, &q->z);
    fe_mul(&u1, &p->x, &z2z2);
    fe_mul(&u2, &q->x, &z1z1);
    fe_mul(&t, &q->z, &z2z2);
    fe_mul(&s1, &p->y, &t);
    fe_mul(&t, &p->z, &z1z1);
    fe_mul(&s2, &q->y, &t);
    if (fe_cmp(&u1, &u2) == 0) {
        if (fe_cmp(&s1, &s2) == 0) {
            pt_double(r, p);
        } else {
            pt_inf(r);
        }
        return;
    }
    fe_sub(&h, &u2, &u1);
    fe_add(&t, &h, &h);
    fe_sqr(&i2, &t); /* (2H)^2 */
    fe_mul(&j, &h, &i2);
    fe_sub(&t, &s2, &s1);
    fe_add(&rr, &t, &t); /* 2*(S2-S1) */
    fe_mul(&v, &u1, &i2);
    fe_sqr(&x3, &rr);
    fe_sub(&x3, &x3, &j);
    fe_add(&t, &v, &v);
    fe_sub(&x3, &x3, &t);
    fe_sub(&t, &v, &x3);
    fe_mul(&y3, &rr, &t);
    fe_mul(&t, &s1, &j);
    fe_add(&t, &t, &t);
    fe_sub(&y3, &y3, &t);
    fe_add(&t, &p->z, &q->z);
    fe_sqr(&z3, &t);
    fe_sub(&z3, &z3, &z1z1);
    fe_sub(&z3, &z3, &z2z2);
    fe_mul(&z3, &z3, &h);
    r->x = x3;
    r->y = y3;
    r->z = z3;
    r->inf = 0;
}

static void pt_mul(pt *r, const uint8_t scalar[32], const pt *base) {
    pt acc, b;
    pt_inf(&acc);
    b = *base;
    for (int i = 0; i < 256; i++) {
        int bit = (scalar[i / 8] >> (7 - (i % 8))) & 1;
        pt_double(&acc, &acc);
        if (bit) pt_add(&acc, &acc, &b);
    }
    *r = acc;
}

static void pt_to_affine(const pt *p, fe *x, fe *y) {
    fe zi, z2, z3;
    fe_inv(&zi, &p->z);
    fe_sqr(&z2, &zi);
    fe_mul(x, &p->x, &z2);
    if (y) {
        fe_mul(&z3, &z2, &zi);
        fe_mul(y, &p->y, &z3);
    }
}

static void gen_base(pt *g) {
    uint64_t gx_raw[4] = {0xf4a13945d898c296ULL, 0x77037d812deb33a0ULL,
                          0xf8bce6e563a440f2ULL, 0x6b17d1f2e12c4247ULL};
    uint64_t gy_raw[4] = {0xcbb6406837bf51f5ULL, 0x2bce33576b315eceULL,
                          0x8ee7eb4a7c0f9e16ULL, 0x4fe342e2fe1a7f9bULL};
    fe_from_normal(&g->x, gx_raw);
    fe_from_normal(&g->y, gy_raw);
    g->z = MONT_ONE;
    g->inf = 0;
}

static int scalar_ok(const uint8_t s[32]) {
    static const uint8_t n[32] = {
        0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xbc, 0xe6, 0xfa, 0xad, 0xa7, 0x17, 0x9e, 0x84,
        0xf3, 0xb9, 0xca, 0xc2, 0xfc, 0x63, 0x25, 0x51
    };
    int nz = 0, cmp = 0;
    for (int i = 0; i < 32; i++) {
        if (s[i]) nz = 1;
        if (!cmp) {
            if (s[i] < n[i]) cmp = -1;
            else if (s[i] > n[i]) cmp = 1;
        }
    }
    return nz && cmp < 0;
}

int p256_public(uint8_t out[65], const uint8_t priv[32]) {
    pt g, r;
    fe x, y;
    if (!scalar_ok(priv)) return -1;
    gen_base(&g);
    pt_mul(&r, priv, &g);
    if (r.inf) return -1;
    pt_to_affine(&r, &x, &y);
    out[0] = 0x04;
    fe_to_bytes(&x, out + 1);
    fe_to_bytes(&y, out + 33);
    return 0;
}

static int point_valid(const uint8_t peer[65], fe *x, fe *y) {
    fe lhs, rhs, x3, three_x, three;
    uint64_t three_raw[4] = {3, 0, 0, 0};
    if (peer[0] != 0x04) return 0;
    if (fe_from_bytes_mod(x, peer + 1) < 0) return 0;
    if (fe_from_bytes_mod(y, peer + 33) < 0) return 0;
    fe_sqr(&lhs, y);
    fe_sqr(&x3, x);
    fe_mul(&x3, &x3, x);
    /* 3*x */
    fe_from_normal(&three, three_raw);
    fe_mul(&three_x, x, &three);
    fe_sub(&rhs, &x3, &three_x);
    fe_add(&rhs, &rhs, &MONT_B);
    return fe_cmp(&lhs, &rhs) == 0;
}

int p256_shared(uint8_t out[32], const uint8_t priv[32], const uint8_t peer[65]) {
    fe px, py, x;
    pt q, r;
    if (!scalar_ok(priv)) return -1;
    if (!point_valid(peer, &px, &py)) return -1;
    q.x = px;
    q.y = py;
    q.z = MONT_ONE;
    q.inf = 0;
    pt_mul(&r, priv, &q);
    if (r.inf) return -1;
    pt_to_affine(&r, &x, 0);
    fe_to_bytes(&x, out);
    return 0;
}
