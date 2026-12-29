/* programs/common/image.h — загрузка изображений BMP/PNG/JPEG для
 * пользовательских программ VitaminOS26.
 *
 * Декодер (stb_image, public domain/MIT) адаптирован под freestanding C:
 * без stdio/float/SIMD, память выделяется через mmap. Публичный API отдаёт
 * пиксели в исходных каналах (1/2/3/4) и применяет EXIF orientation при
 * чтении пикселя, поэтому вызывающему не нужно поворачивать буфер.
 *
 * Использование в одном .c программы:
 *   #define VITA_IMAGE_IMPLEMENTATION
 *   #include "../common/image.h"
 */

#ifndef VITA_IMAGE_H
#define VITA_IMAGE_H

#define VITA_IMAGE_MAX_PIXELS (16 * 1024 * 1024)

struct vimage {
    int width, height;      /* логические размеры с учётом EXIF orientation */
    int src_w, src_h;       /* размеры декодированного буфера */
    int comp;               /* каналов на пиксель: 1, 2, 3 или 4 */
    int orientation;        /* EXIF orientation 1..8 */
    unsigned char *pixels;  /* буфер stb_image (освобождать image_free) */
    char format[8];         /* "BMP", "PNG", "JPEG" или "IMAGE" */
};

int image_load_memory(const unsigned char *data, int len,
                      struct vimage *out, char *err, int errcap);
void image_free(struct vimage *img);
void image_get_rgb(const struct vimage *img, int x, int y,
                   unsigned char *r, unsigned char *g,
                   unsigned char *b, unsigned char *a);

#ifdef VITA_IMAGE_IMPLEMENTATION
#ifndef VITA_IMAGE_IMPLEMENTED
#define VITA_IMAGE_IMPLEMENTED

#include "vitauser.h"

/* ─── Аллокатор поверх mmap ─────────────────────────────────────────────── */

#define VIMG_HDR 16u

static void *vimg_alloc(unsigned long sz) {
    unsigned long pages;
    unsigned long *h;
    unsigned char *base;
    if (sz == 0)
        sz = 1;
    pages = (sz + VIMG_HDR + 4095u) / 4096u;
    if (pages == 0 || pages > 32768u)
        return 0;
    base = (unsigned char *)abi_mmap(pages);
    if (!base || (long)base < 0)
        return 0;
    h = (unsigned long *)base;
    h[0] = pages;
    h[1] = sz;
    return base + VIMG_HDR;
}

static void vimg_free(void *p) {
    unsigned char *base;
    unsigned long pages;
    if (!p)
        return;
    base = (unsigned char *)p - VIMG_HDR;
    pages = ((unsigned long *)base)[0];
    abi_munmap(base, pages);
}

static void *vimg_realloc(void *p, unsigned long newsz) {
    unsigned char *base, *np;
    unsigned long oldsz, pages, i;
    if (!p)
        return vimg_alloc(newsz);
    if (newsz == 0) {
        vimg_free(p);
        return 0;
    }
    base = (unsigned char *)p - VIMG_HDR;
    oldsz = ((unsigned long *)base)[1];
    if (newsz <= oldsz)
        return p;
    np = (unsigned char *)vimg_alloc(newsz);
    if (!np)
        return 0;
    for (i = 0; i < oldsz; i++)
        np[i] = ((unsigned char *)p)[i];
    vimg_free(p);
    return np;
}

static void *vimg_copy(void *dst, const void *src, unsigned long n) {
    void *ret = dst;
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    unsigned long c = n;
    __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(c) : : "memory");
    return ret;
}

static void *vimg_set(void *dst, int val, unsigned long n) {
    unsigned char *d = (unsigned char *)dst;
    unsigned long c = n;
    unsigned char v = (unsigned char)val;
    __asm__ volatile("rep stosb" : "+D"(d), "+c"(c) : "a"(v) : "memory");
    return dst;
}

/* stb_image и gcc-оптимизатор могут ссылаться на стандартные имена. */
#ifndef VITA_IMAGE_NO_MEM_FUNCS
void *memcpy(void *dst, const void *src, unsigned long n) {
    return vimg_copy(dst, src, n);
}

void *memset(void *dst, int val, unsigned long n) {
    return vimg_set(dst, val, n);
}
#endif

/* ─── Декодер ───────────────────────────────────────────────────────────── */

#define STBI_NO_THREAD_LOCALS
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_ONLY_BMP
#define STBI_NO_SIMD
#define STBI_MAX_DIMENSIONS 8192
#define STBI_ASSERT(x) ((void)0)
#define STBI_MALLOC(sz) vimg_alloc((unsigned long)(sz))
#define STBI_FREE(p) vimg_free(p)
#define STBI_REALLOC(p, sz) vimg_realloc((p), (unsigned long)(sz))
#define STBI_REALLOC_SIZED(p, oldsz, sz) \
    ((void)(oldsz), vimg_realloc((p), (unsigned long)(sz)))

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

static void vimg_err(char *err, int cap, const char *msg) {
    int i = 0;
    if (!err || cap <= 0)
        return;
    if (!msg)
        msg = "Cannot decode image";
    while (msg[i] && i < cap - 1) {
        err[i] = msg[i];
        i++;
    }
    err[i] = 0;
}

static void vimg_copy_name(char *dst, const char *src, int cap) {
    int i = 0;
    if (!dst || cap <= 0)
        return;
    while (src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

/* ─── EXIF orientation (только JPEG APP1) ───────────────────────────────── */

static unsigned int vimg_rd16(const unsigned char *p, int le) {
    if (le)
        return (unsigned int)p[0] | ((unsigned int)p[1] << 8);
    return ((unsigned int)p[0] << 8) | (unsigned int)p[1];
}

static unsigned long vimg_rd32(const unsigned char *p, int le) {
    if (le)
        return (unsigned long)p[0] | ((unsigned long)p[1] << 8) |
               ((unsigned long)p[2] << 16) | ((unsigned long)p[3] << 24);
    return ((unsigned long)p[0] << 24) | ((unsigned long)p[1] << 16) |
           ((unsigned long)p[2] << 8) | (unsigned long)p[3];
}

static int vimg_parse_tiff(const unsigned char *t, int len) {
    int le;
    unsigned long ifd, count, i;
    if (len < 8)
        return 1;
    if (t[0] == 'I' && t[1] == 'I')
        le = 1;
    else if (t[0] == 'M' && t[1] == 'M')
        le = 0;
    else
        return 1;
    if (vimg_rd16(t + 2, le) != 42)
        return 1;
    ifd = vimg_rd32(t + 4, le);
    if (ifd > (unsigned long)len - 2)
        return 1;
    count = vimg_rd16(t + ifd, le);
    for (i = 0; i < count; i++) {
        unsigned long e = ifd + 2 + i * 12;
        unsigned int tag, type, cnt;
        unsigned long val;
        if (e + 12 > (unsigned long)len)
            break;
        tag = vimg_rd16(t + e, le);
        if (tag != 0x0112)
            continue;
        type = vimg_rd16(t + e + 2, le);
        cnt = (unsigned int)vimg_rd32(t + e + 4, le);
        if (cnt < 1)
            return 1;
        if (type == 3)
            val = vimg_rd16(t + e + 8, le);
        else if (type == 4)
            val = vimg_rd32(t + e + 8, le);
        else
            return 1;
        if (val >= 1 && val <= 8)
            return (int)val;
        return 1;
    }
    return 1;
}

static int vimg_jpeg_orientation(const unsigned char *d, int len) {
    int i;
    if (len < 4 || d[0] != 0xFF || d[1] != 0xD8)
        return 1;
    i = 2;
    while (i + 2 <= len) {
        int marker, seglen;
        if (d[i] != 0xFF) {
            i++;
            continue;
        }
        while (i < len && d[i] == 0xFF)
            i++;
        if (i >= len)
            break;
        marker = d[i++];
        if (marker == 0xD8 || marker == 0xD9 || marker == 0x01 ||
            (marker >= 0xD0 && marker <= 0xD7))
            continue;
        if (marker == 0xDA)
            break;
        if (i + 2 > len)
            break;
        seglen = ((int)d[i] << 8) | (int)d[i + 1];
        if (seglen < 2 || i + seglen > len)
            break;
        if (marker == 0xE1 && seglen >= 8 &&
            d[i + 2] == 'E' && d[i + 3] == 'x' && d[i + 4] == 'i' &&
            d[i + 5] == 'f' && d[i + 6] == 0 && d[i + 7] == 0) {
            return vimg_parse_tiff(d + i + 8, seglen - 8);
        }
        i += seglen;
    }
    return 1;
}

/* ─── Публичный API ─────────────────────────────────────────────────────── */

int image_load_memory(const unsigned char *data, int len,
                      struct vimage *out, char *err, int errcap) {
    int w = 0, h = 0, comp = 0, orientation;
    unsigned char *px;
    if (!out) {
        vimg_err(err, errcap, "Invalid image buffer");
        return 0;
    }
    vimg_set(out, 0, sizeof(*out));
    if (!data || len <= 0) {
        vimg_err(err, errcap, "Empty file");
        return 0;
    }
    if (!stbi_info_from_memory(data, len, &w, &h, &comp)) {
        vimg_err(err, errcap, stbi_failure_reason());
        return 0;
    }
    if (w <= 0 || h <= 0 ||
        (long long)w * (long long)h > (long long)VITA_IMAGE_MAX_PIXELS) {
        vimg_err(err, errcap, "Image too large (max 16 MP)");
        return 0;
    }
    orientation = vimg_jpeg_orientation(data, len);
    px = stbi_load_from_memory(data, len, &w, &h, &comp, 0);
    if (!px) {
        vimg_err(err, errcap, stbi_failure_reason());
        return 0;
    }
    if (w <= 0 || h <= 0 || comp < 1 || comp > 4) {
        stbi_image_free(px);
        vimg_err(err, errcap, "Unsupported image layout");
        return 0;
    }
    out->src_w = w;
    out->src_h = h;
    out->comp = comp;
    out->orientation = orientation;
    out->pixels = px;
    if (orientation >= 5 && orientation <= 8) {
        out->width = h;
        out->height = w;
    } else {
        out->width = w;
        out->height = h;
    }
    if (len >= 8 && data[0] == 0x89 && data[1] == 'P' &&
        data[2] == 'N' && data[3] == 'G')
        vimg_copy_name(out->format, "PNG", sizeof(out->format));
    else if (len >= 3 && data[0] == 0xFF && data[1] == 0xD8)
        vimg_copy_name(out->format, "JPEG", sizeof(out->format));
    else if (len >= 2 && data[0] == 'B' && data[1] == 'M')
        vimg_copy_name(out->format, "BMP", sizeof(out->format));
    else
        vimg_copy_name(out->format, "IMAGE", sizeof(out->format));
    return 1;
}

void image_free(struct vimage *img) {
    if (!img)
        return;
    if (img->pixels)
        stbi_image_free(img->pixels);
    vimg_set(img, 0, sizeof(*img));
}

void image_get_rgb(const struct vimage *img, int x, int y,
                   unsigned char *r, unsigned char *g,
                   unsigned char *b, unsigned char *a) {
    int sx = x, sy = y, W, H;
    const unsigned char *p;
    if (!img || !img->pixels || img->comp < 1 || img->comp > 4) {
        *r = *g = *b = 0;
        *a = 255;
        return;
    }
    W = img->src_w;
    H = img->src_h;
    switch (img->orientation) {
    case 2: sx = W - 1 - x; break;
    case 3: sx = W - 1 - x; sy = H - 1 - y; break;
    case 4: sy = H - 1 - y; break;
    case 5: sx = y; sy = x; break;
    case 6: sx = y; sy = H - 1 - x; break;
    case 7: sx = W - 1 - y; sy = H - 1 - x; break;
    case 8: sx = W - 1 - y; sy = x; break;
    default: break;
    }
    if (sx < 0 || sy < 0 || sx >= W || sy >= H) {
        *r = *g = *b = 0;
        *a = 255;
        return;
    }
    p = img->pixels + ((long long)sy * W + sx) * img->comp;
    switch (img->comp) {
    case 1:
        *r = *g = *b = p[0];
        *a = 255;
        break;
    case 2:
        *r = *g = *b = p[0];
        *a = p[1];
        break;
    case 3:
        *r = p[0]; *g = p[1]; *b = p[2];
        *a = 255;
        break;
    default:
        *r = p[0]; *g = p[1]; *b = p[2]; *a = p[3];
        break;
    }
}

#endif /* VITA_IMAGE_IMPLEMENTED */
#endif /* VITA_IMAGE_IMPLEMENTATION */

#endif /* VITA_IMAGE_H */
