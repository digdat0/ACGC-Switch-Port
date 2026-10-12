/* pc_gx_texture.c - GC texture format decoders + 2048-entry texture cache */
#include "pc_gx_internal.h"
#include "pc_texture_pack.h"
#include "pc_profiler.h"
#include "pc_settings.h"
#include <dolphin/gx/GXEnum.h>
#include <stdlib.h>

static int pc_gx_tlut_force_be(void);
static void decode_rgb5a3_entry(u16 val, u8* r, u8* g, u8* b, u8* a);
static u32 tlut_content_hash(const void* data, int tlut_fmt, int n_entries, int is_be);
#ifdef TARGET_SWITCH
static void compact_tables_init(void);
#endif

/* --- TLUT stale-data detection ---
 * On GC, gsDPLoadTLUT_Dolphin always re-DMA'd palette data from memory.
 * emu64 optimizes by skipping reload when the TLUT address hasn't changed.
 * On PC, the game reuses memory buffers — same address can hold different
 * palette data (e.g., different NPC clothing). We track the first u16 of
 * each TLUT slot to detect content changes and force reloads. */
u16 s_tlut_first_word[16];

/* --- texture cache --- */
#define TEX_CACHE_SIZE 2048

typedef struct {
    uintptr_t data_ptr;
    u16 width;
    u16 height;
    u32 format;
    u32 tlut_name;   /* TLUT slot for CI4/CI8, 0xFFFFFFFF for non-indexed */
    uintptr_t tlut_ptr;
    u32 tlut_hash;   /* FNV-1a of TLUT data + metadata */
    u32 data_hash;   /* FNV-1a of first N bytes */
    GLuint gl_tex;
    u32 wrap_s;
    u32 wrap_t;
    u32 min_filter;
    u8 external;     /* owned by texture pack, don't delete on eviction */
    u8 mips;         /* has a generated mip chain (Switch) */
    u8 live;         /* slot in use */
    u8 pending;      /* texture still being decoded on the worker thread (Switch) */
    s16 next;        /* next entry in the same hash bucket, -1 = end */
    u32 last_use;    /* tex_cache_tick at the last lookup that hit it (LRU) */
} TexCacheEntry;

/* GL min filter for a GX filter mode (0 = nearest, else linear), with or without mips */
static GLenum pc_gx_gl_min_filter(u32 filter_mode, int mips) {
    if (!mips) return filter_mode ? GL_LINEAR : GL_NEAREST;
    /* bilinear within the nearest mip level: trilinear reads two levels (half-rate on Maxwell) */
    return filter_mode ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
}

/* Bits-per-pixel for each GC texture format (8 for unknown as safe default) */
static int gc_format_bpp(u32 format) {
    switch (format) {
        case GX_TF_I4: case GX_TF_C4: case GX_TF_CMPR: return 4;
        case GX_TF_I8: case GX_TF_IA4: case GX_TF_C8: return 8;
        case GX_TF_IA8: case GX_TF_RGB565: case GX_TF_RGB5A3: return 16;
        case GX_TF_RGBA8: return 32;
        default: return 8;
    }
}

/* FNV-1a hash of texture data to detect buffer reuse with different content.
 * Hashes first 256 + last 256 bytes (or all if <= 512). */
static u32 tex_content_hash(const void* data, int width, int height, u32 format) {
    if (!data) return 0;
    int bpp = gc_format_bpp(format);
    int data_size = (width * height * bpp) / 8;
    const u8* p = (const u8*)data;
#ifdef TARGET_SWITCH
    /* Same bytes, 8 at a time: this runs on every texture bind (hundreds per frame), and the
     * byte-wise loop cost ~1 us per bind on the A57. */
    if (data_size >= 8) {
        u64 h64 = 0xcbf29ce484222325ull ^ (u64)data_size;
        int head = data_size <= 512 ? data_size : 256;
        int i;
        for (i = 0; i + 8 <= head; i += 8) {
            u64 v; memcpy(&v, p + i, 8);
            h64 = (h64 ^ v) * 0x100000001b3ull;
            h64 ^= h64 >> 29;
        }
        if (data_size > 512) {
            for (i = data_size - 256; i + 8 <= data_size; i += 8) {
                u64 v; memcpy(&v, p + i, 8);
                h64 = (h64 ^ v) * 0x100000001b3ull;
                h64 ^= h64 >> 29;
            }
        } else {
            for (; i < data_size; i++) h64 = (h64 ^ p[i]) * 0x100000001b3ull;
        }
        return (u32)(h64 ^ (h64 >> 32));
    }
#endif
    u32 h = 0x811c9dc5u;
    if (data_size <= 512) {
        /* small texture: hash everything */
        for (int i = 0; i < data_size; i++) {
            h ^= p[i];
            h *= 0x01000193u;
        }
    } else {
        /* large texture: sample head + tail */
        for (int i = 0; i < 256; i++) {
            h ^= p[i];
            h *= 0x01000193u;
        }
        for (int i = data_size - 256; i < data_size; i++) {
            h ^= p[i];
            h *= 0x01000193u;
        }
    }
    return h;
}

/* FNV-1a hash of TLUT data + metadata. CI textures need palette identity
 * in the cache key since the same image is often reused with different TLUTs. */
static u32 tlut_content_hash(const void* data, int tlut_fmt, int n_entries, int is_be) {
    if (!data || n_entries <= 0) return 0;
    int bytes = n_entries * 2;
    if (bytes > 512) bytes = 512;
    const u8* p = (const u8*)data;
    u32 h = 0x811c9dc5u;
    for (int i = 0; i < bytes; i++) {
        h ^= p[i];
        h *= 0x01000193u;
    }
    /* mix in metadata to distinguish different TLUT modes */
    h ^= (u32)(tlut_fmt & 0xFF); h *= 0x01000193u;
    h ^= (u32)(n_entries & 0xFFFF); h *= 0x01000193u;
    h ^= (u32)(is_be & 1); h *= 0x01000193u;
    return h;
}

/* Entries live in fixed slots chained into hash buckets keyed by the data pointer. The game binds
 * a few hundred textures a frame; the old linear scan over up to 2048 entries cost milliseconds of
 * CPU per frame (growing the longer you played), and when it filled up it dropped the oldest half
 * at once, so everything still in use had to be decoded again in one go. Now a full cache evicts
 * only the least recently used entry. */
#define TEX_HASH_SIZE 4096 /* power of two, 2x the entry count */
static TexCacheEntry tex_cache[TEX_CACHE_SIZE];
static s16 tex_hash_head[TEX_HASH_SIZE];
static int tex_cache_count = 0; /* live entries */
static u32 tex_cache_tick = 0;
static int tex_cache_hits = 0;
static int tex_cache_misses = 0;

static u32 tex_ptr_bucket(uintptr_t p) {
    u64 x = (u64)p >> 5; /* GX texture data is 32-byte aligned */
    x *= 0x9E3779B97F4A7C15ull;
    return (u32)(x >> 52) & (TEX_HASH_SIZE - 1);
}

static TexCacheEntry* tex_cache_find(uintptr_t data_ptr, int w, int h, u32 fmt, u32 tlut_name,
                                     uintptr_t tlut_ptr, u32 tlut_hash, u32 data_hash) {
    for (int i = tex_hash_head[tex_ptr_bucket(data_ptr)]; i >= 0; i = tex_cache[i].next) {
        TexCacheEntry* e = &tex_cache[i];
        if (e->data_ptr == data_ptr && e->width == w && e->height == h &&
            e->format == fmt && e->tlut_name == tlut_name && e->tlut_ptr == tlut_ptr &&
            e->tlut_hash == tlut_hash && e->data_hash == data_hash) {
            e->last_use = ++tex_cache_tick;
            return e;
        }
    }
    return NULL;
}

static void tex_cache_evict(int i) {
    TexCacheEntry* e = &tex_cache[i];
    s16* link = &tex_hash_head[tex_ptr_bucket(e->data_ptr)];
    while (*link >= 0 && *link != i) link = &tex_cache[*link].next;
    if (*link == i) *link = e->next;
    if (e->gl_tex) {
        for (int s = 0; s < 8; s++) {
            if (g_gx.gl_textures[s] == e->gl_tex)
                g_gx.gl_textures[s] = 0;
        }
        if (!e->external)
            glDeleteTextures(1, &e->gl_tex);
    }
    e->live = 0;
    tex_cache_count--;
}

static TexCacheEntry* tex_cache_insert(uintptr_t data_ptr, int w, int h, u32 fmt, u32 tlut_name,
                                       uintptr_t tlut_ptr, u32 tlut_hash, u32 data_hash, GLuint gl_tex) {
    int slot = -1;
    if (tex_cache_count >= TEX_CACHE_SIZE) {
        u32 oldest = 0xFFFFFFFFu;
        for (int i = 0; i < TEX_CACHE_SIZE; i++) {
            u32 age = tex_cache[i].last_use;
            if (age <= oldest && !tex_cache[i].pending) { oldest = age; slot = i; }
        }
        tex_cache_evict(slot);
    } else {
        for (int i = 0; i < TEX_CACHE_SIZE; i++) {
            if (!tex_cache[i].live) { slot = i; break; }
        }
    }
    TexCacheEntry* e = &tex_cache[slot];
    tex_cache_count++;
    e->live = 1;
    e->pending = 0;
    e->last_use = ++tex_cache_tick;
    {
        u32 b = tex_ptr_bucket(data_ptr);
        e->next = tex_hash_head[b];
        tex_hash_head[b] = (s16)slot;
    }
    e->data_ptr = data_ptr;
    e->width = (u16)w;
    e->height = (u16)h;
    e->format = fmt;
    e->tlut_name = tlut_name;
    e->tlut_ptr = tlut_ptr;
    e->tlut_hash = tlut_hash;
    e->data_hash = data_hash;
    e->gl_tex = gl_tex;
    e->wrap_s = 0xFFFFFFFF;
    e->wrap_t = 0xFFFFFFFF;
    e->min_filter = 0xFFFFFFFF;
    e->external = 0;
    e->mips = 0;
    return e;
}

void pc_gx_texture_cache_invalidate(void) {
    for (int i = 0; i < TEX_CACHE_SIZE; i++) {
        if (tex_cache[i].live && tex_cache[i].gl_tex && !tex_cache[i].external) {
            glDeleteTextures(1, &tex_cache[i].gl_tex);
        }
        tex_cache[i].live = 0;
    }
    memset(tex_hash_head, 0xFF, sizeof(tex_hash_head)); /* all -1 */
    tex_cache_count = 0;
}

void pc_gx_texture_init(void) {
#ifdef TARGET_SWITCH
    compact_tables_init();
#endif
    memset(tex_cache, 0, sizeof(tex_cache));
    memset(tex_hash_head, 0xFF, sizeof(tex_hash_head));
    tex_cache_count = 0;
    tex_cache_hits = 0;
    tex_cache_misses = 0;
    (void)pc_gx_tlut_force_be();
}

void pc_gx_texture_shutdown(void) {
    pc_gx_texture_cache_invalidate();
    memset(g_gx.gl_textures, 0, sizeof(g_gx.gl_textures));
}

/* --- texture object API --- */

#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
/* PC-side texture object — replaces the u32[] array approach so pointers
 * survive on both 32-bit and 64-bit platforms. */
typedef struct {
    void*  image_ptr;
    u32    width;
    u32    height;
    u32    format;
    u32    wrap_s;
    u32    wrap_t;
    u32    mipmap;
    u32    min_filter;
    u32    mag_filter;
    f32    min_lod;
    f32    max_lod;
    f32    lod_bias;
    u32    bias_clamp;
    u32    edge_lod;
    u32    max_aniso;
    GLuint gl_tex;
    u32    ci_format;
    u32    tlut_name;
} PCTexObj;
#else
/* GXTexObj layout for PC: 22 u32s (88 bytes) */
#define TEXOBJ_IMAGE_PTR   0
#define TEXOBJ_WIDTH       1
#define TEXOBJ_HEIGHT      2
#define TEXOBJ_FORMAT      3
#define TEXOBJ_WRAP_S      4
#define TEXOBJ_WRAP_T      5
#define TEXOBJ_MIPMAP      6
#define TEXOBJ_MIN_FILTER  7
#define TEXOBJ_MAG_FILTER  8
#define TEXOBJ_MIN_LOD     9
#define TEXOBJ_MAX_LOD     10
#define TEXOBJ_LOD_BIAS    11
#define TEXOBJ_BIAS_CLAMP  12
#define TEXOBJ_EDGE_LOD    13
#define TEXOBJ_MAX_ANISO   14
#define TEXOBJ_GL_TEX      15
#define TEXOBJ_CI_FORMAT   16
#define TEXOBJ_TLUT_NAME   17
#define TEXOBJ_SIZE        22  /* total u32 count */
#endif

#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
typedef struct {
    void*  data;
    u32    format;
    u32    n_entries;
} PCTlutObj;
#else
/* GXTlutObj layout (4 u32s) */
#define TLUTOBJ_DATA       0
#define TLUTOBJ_FORMAT     1
#define TLUTOBJ_N_ENTRIES  2
#endif

void GXInitTexObj(void* obj, void* image_ptr, u16 width, u16 height, u32 format,
                  u32 wrap_s, u32 wrap_t, u8 mipmap) {
#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
    PCTexObj* o = (PCTexObj*)obj;
    memset(o, 0, sizeof(PCTexObj));
    o->image_ptr = image_ptr;
    o->width = width;
    o->height = height;
    o->format = format;
    o->wrap_s = wrap_s;
    o->wrap_t = wrap_t;
    o->mipmap = mipmap;
    o->min_filter = 1; /* GX_LINEAR */
    o->mag_filter = 1; /* GX_LINEAR */
#else
    u32* o = (u32*)obj;
    memset(o, 0, TEXOBJ_SIZE * sizeof(u32));
    o[TEXOBJ_IMAGE_PTR] = (u32)(uintptr_t)image_ptr;
    o[TEXOBJ_WIDTH] = width;
    o[TEXOBJ_HEIGHT] = height;
    o[TEXOBJ_FORMAT] = format;
    o[TEXOBJ_WRAP_S] = wrap_s;
    o[TEXOBJ_WRAP_T] = wrap_t;
    o[TEXOBJ_MIPMAP] = mipmap;
    o[TEXOBJ_MIN_FILTER] = 1; /* GX_LINEAR */
    o[TEXOBJ_MAG_FILTER] = 1; /* GX_LINEAR */
#endif
}

void GXInitTexObjCI(void* obj, void* image_ptr, u16 width, u16 height, u32 format,
                    u32 wrap_s, u32 wrap_t, u8 mipmap, u32 tlut_name) {
    GXInitTexObj(obj, image_ptr, width, height, format, wrap_s, wrap_t, mipmap);
#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
    PCTexObj* o = (PCTexObj*)obj;
    o->ci_format = format;
    o->tlut_name = tlut_name;
#else
    u32* o = (u32*)obj;
    o[TEXOBJ_CI_FORMAT] = format;
    o[TEXOBJ_TLUT_NAME] = tlut_name;
#endif
}

void GXInitTexObjData(void* obj, void* image_ptr) {
#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
    PCTexObj* o = (PCTexObj*)obj;
    o->image_ptr = image_ptr;
#else
    u32* o = (u32*)obj;
    o[TEXOBJ_IMAGE_PTR] = (u32)(uintptr_t)image_ptr;
#endif
}

void GXInitTexObjLOD(void* obj, u32 min_filt, u32 mag_filt, f32 min_lod, f32 max_lod,
                     f32 lod_bias, GXBool bias_clamp, GXBool edge_lod, u32 max_aniso) {
#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
    PCTexObj* o = (PCTexObj*)obj;
    o->min_filter = min_filt;
    o->mag_filter = mag_filt;
    o->min_lod = min_lod;
    o->max_lod = max_lod;
    o->lod_bias = lod_bias;
    o->bias_clamp = bias_clamp;
    o->edge_lod = edge_lod;
    o->max_aniso = max_aniso;
#else
    u32* o = (u32*)obj;
    o[TEXOBJ_MIN_FILTER] = min_filt;
    o[TEXOBJ_MAG_FILTER] = mag_filt;
    /* store floats as bits */
    memcpy(&o[TEXOBJ_MIN_LOD], &min_lod, sizeof(f32));
    memcpy(&o[TEXOBJ_MAX_LOD], &max_lod, sizeof(f32));
    memcpy(&o[TEXOBJ_LOD_BIAS], &lod_bias, sizeof(f32));
    o[TEXOBJ_BIAS_CLAMP] = bias_clamp;
    o[TEXOBJ_EDGE_LOD] = edge_lod;
    o[TEXOBJ_MAX_ANISO] = max_aniso;
#endif
}

void GXInitTexObjWrapMode(void* obj, u32 s, u32 t) {
#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
    PCTexObj* o = (PCTexObj*)obj;
    o->wrap_s = s;
    o->wrap_t = t;
#else
    u32* o = (u32*)obj;
    o[TEXOBJ_WRAP_S] = s;
    o[TEXOBJ_WRAP_T] = t;
#endif
}

/* --- GC texture format decoders (tile layout -> linear RGBA8) --- */

/* Read a big-endian u16 (GC textures store 16-bit pixels in BE order) */
static inline u16 read_be16(const u8* p) {
    return (u16)((p[0] << 8) | p[1]);
}

/* I4: 8x8 blocks, 4bpp, each byte = 2 pixels */
static void decode_I4(const u8* src, u8* dst, int w, int h) {
    int bw = (w + 7) / 8, bh = (h + 7) / 8;
    for (int by = 0; by < bh; by++) {
        for (int bx = 0; bx < bw; bx++) {
            for (int y = 0; y < 8; y++) {
                for (int x = 0; x < 8; x += 2) {
                    u8 val = *src++;
                    int px0 = bx * 8 + x, py = by * 8 + y;
                    int px1 = px0 + 1;
                    u8 i0 = (val >> 4) | (val & 0xF0);
                    u8 i1 = (val & 0x0F) | ((val & 0x0F) << 4);
                    if (px0 < w && py < h) {
                        int idx = (py * w + px0) * 4;
                        dst[idx] = dst[idx+1] = dst[idx+2] = i0;
                        dst[idx+3] = i0;
                    }
                    if (px1 < w && py < h) {
                        int idx = (py * w + px1) * 4;
                        dst[idx] = dst[idx+1] = dst[idx+2] = i1;
                        dst[idx+3] = i1;
                    }
                }
            }
        }
    }
}

/* I8: 8x4 blocks, 8bpp */
static void decode_I8(const u8* src, u8* dst, int w, int h) {
    int bw = (w + 7) / 8, bh = (h + 3) / 4;
    for (int by = 0; by < bh; by++) {
        for (int bx = 0; bx < bw; bx++) {
            for (int y = 0; y < 4; y++) {
                for (int x = 0; x < 8; x++) {
                    u8 val = *src++;
                    int px = bx * 8 + x, py = by * 4 + y;
                    if (px < w && py < h) {
                        int idx = (py * w + px) * 4;
                        dst[idx] = dst[idx+1] = dst[idx+2] = val;
                        dst[idx+3] = val;
                    }
                }
            }
        }
    }
}

/* IA4: 8x4 blocks, high nibble = alpha, low nibble = intensity */
static void decode_IA4(const u8* src, u8* dst, int w, int h) {
    int bw = (w + 7) / 8, bh = (h + 3) / 4;
    for (int by = 0; by < bh; by++) {
        for (int bx = 0; bx < bw; bx++) {
            for (int y = 0; y < 4; y++) {
                for (int x = 0; x < 8; x++) {
                    u8 val = *src++;
                    int px = bx * 8 + x, py = by * 4 + y;
                    if (px < w && py < h) {
                        u8 a = (val >> 4) | (val & 0xF0);
                        u8 i = (val & 0x0F) | ((val & 0x0F) << 4);
                        int idx = (py * w + px) * 4;
                        dst[idx] = dst[idx+1] = dst[idx+2] = i; dst[idx+3] = a;
                    }
                }
            }
        }
    }
}

/* IA8: 4x4 blocks, 16bpp, alpha byte + intensity byte per pixel */
static void decode_IA8(const u8* src, u8* dst, int w, int h) {
    int bw = (w + 3) / 4, bh = (h + 3) / 4;
    for (int by = 0; by < bh; by++) {
        for (int bx = 0; bx < bw; bx++) {
            for (int y = 0; y < 4; y++) {
                for (int x = 0; x < 4; x++) {
                    u8 a = *src++;
                    u8 i = *src++;
                    int px = bx * 4 + x, py = by * 4 + y;
                    if (px < w && py < h) {
                        int idx = (py * w + px) * 4;
                        dst[idx] = dst[idx+1] = dst[idx+2] = i; dst[idx+3] = a;
                    }
                }
            }
        }
    }
}

/* RGB565: 4x4 blocks, 16bpp */
static void decode_RGB565(const u8* src, u8* dst, int w, int h) {
    int bw = (w + 3) / 4, bh = (h + 3) / 4;
    for (int by = 0; by < bh; by++) {
        for (int bx = 0; bx < bw; bx++) {
            for (int y = 0; y < 4; y++) {
                for (int x = 0; x < 4; x++) {
                    u16 val = (src[0] << 8) | src[1]; src += 2;
                    int px = bx * 4 + x, py = by * 4 + y;
                    if (px < w && py < h) {
                        u8 r = ((val >> 11) & 0x1F) * 255 / 31;
                        u8 g = ((val >> 5) & 0x3F) * 255 / 63;
                        u8 b = (val & 0x1F) * 255 / 31;
                        int idx = (py * w + px) * 4;
                        dst[idx] = r; dst[idx+1] = g; dst[idx+2] = b; dst[idx+3] = 255;
                    }
                }
            }
        }
    }
}

/* RGB5A3: 4x4 blocks, 16bpp. Bit 15=1: RGB555 opaque, bit 15=0: ARGB3444 */
static void decode_RGB5A3(const u8* src, u8* dst, int w, int h) {
    int bw = (w + 3) / 4, bh = (h + 3) / 4;
    for (int by = 0; by < bh; by++) {
        for (int bx = 0; bx < bw; bx++) {
            for (int y = 0; y < 4; y++) {
                for (int x = 0; x < 4; x++) {
                    u16 val = (src[0] << 8) | src[1]; src += 2;
                    int px = bx * 4 + x, py = by * 4 + y;
                    if (px < w && py < h) {
                        int idx = (py * w + px) * 4;
                        decode_rgb5a3_entry(val, &dst[idx], &dst[idx+1], &dst[idx+2], &dst[idx+3]);
                    }
                }
            }
        }
    }
}

/* RGBA8: 4x4 blocks, 32bpp. Two passes per block: AR then GB (64 bytes total) */
static void decode_RGBA8(const u8* src, u8* dst, int w, int h) {
    int bw = (w + 3) / 4, bh = (h + 3) / 4;
    for (int by = 0; by < bh; by++) {
        for (int bx = 0; bx < bw; bx++) {
            u8 ar[16][2]; /* AR pass */
            for (int i = 0; i < 16; i++) {
                ar[i][0] = *src++;
                ar[i][1] = *src++;
            }
            for (int i = 0; i < 16; i++) { /* GB pass */
                int x = i % 4, y = i / 4;
                int px = bx * 4 + x, py = by * 4 + y;
                u8 g = *src++;
                u8 b = *src++;
                if (px < w && py < h) {
                    int idx = (py * w + px) * 4;
                    dst[idx] = ar[i][1];
                    dst[idx+1] = g;
                    dst[idx+2] = b;
                    dst[idx+3] = ar[i][0];
                }
            }
        }
    }
}

/* CMPR (S3TC/DXT1): 8x8 super-blocks of 2x2 sub-blocks, each sub is 4x4 DXT1 */
static void decode_CMPR(const u8* src, u8* dst, int w, int h) {
    int bw = (w + 7) / 8, bh = (h + 7) / 8;
    for (int by = 0; by < bh; by++) {
        for (int bx = 0; bx < bw; bx++) {
            for (int sub = 0; sub < 4; sub++) {
                int sx = (sub & 1) * 4, sy = (sub >> 1) * 4;
                u16 c0 = (src[0] << 8) | src[1]; /* DXT1 block (BE) */
                u16 c1 = (src[2] << 8) | src[3];
                src += 4;
                u8 palette[4][4];
                palette[0][0] = ((c0 >> 11) & 0x1F) * 255 / 31;
                palette[0][1] = ((c0 >> 5) & 0x3F) * 255 / 63;
                palette[0][2] = (c0 & 0x1F) * 255 / 31;
                palette[0][3] = 255;
                palette[1][0] = ((c1 >> 11) & 0x1F) * 255 / 31;
                palette[1][1] = ((c1 >> 5) & 0x3F) * 255 / 63;
                palette[1][2] = (c1 & 0x1F) * 255 / 31;
                palette[1][3] = 255;
                /* interpolated colors */
                if (c0 > c1) {
                    for (int c = 0; c < 3; c++) {
                        palette[2][c] = (2 * palette[0][c] + palette[1][c]) / 3;
                        palette[3][c] = (palette[0][c] + 2 * palette[1][c]) / 3;
                    }
                    palette[2][3] = palette[3][3] = 255;
                } else {
                    for (int c = 0; c < 3; c++)
                        palette[2][c] = (palette[0][c] + palette[1][c]) / 2;
                    palette[2][3] = 255;
                    palette[3][0] = palette[3][1] = palette[3][2] = 0;
                    palette[3][3] = 0;
                }
                for (int y = 0; y < 4; y++) {
                    u8 row = *src++;
                    for (int x = 0; x < 4; x++) {
                        int ci = (row >> (6 - x * 2)) & 3;
                        int px = bx * 8 + sx + x, py = by * 8 + sy + y;
                        if (px < w && py < h) {
                            int idx = (py * w + px) * 4;
                            dst[idx] = palette[ci][0];
                            dst[idx+1] = palette[ci][1];
                            dst[idx+2] = palette[ci][2];
                            dst[idx+3] = palette[ci][3];
                        }
                    }
                }
            }
        }
    }
}

/* Decode a single RGB5A3 value to RGBA8 */
static void decode_rgb5a3_entry(u16 val, u8* r, u8* g, u8* b, u8* a) {
    if (val & 0x8000) { /* RGB555 opaque */
        *r = ((val >> 10) & 0x1F) * 255 / 31;
        *g = ((val >> 5) & 0x1F) * 255 / 31;
        *b = (val & 0x1F) * 255 / 31;
        *a = 255;
    } else { /* ARGB3444 */
        *a = ((val >> 12) & 0x07) * 255 / 7;
        *r = ((val >> 8) & 0x0F) * 255 / 15;
        *g = ((val >> 4) & 0x0F) * 255 / 15;
        *b = (val & 0x0F) * 255 / 15;
    }
}

/* Decode a single RGB565 value to RGBA8 (always opaque) */
static void decode_rgb565_entry(u16 val, u8* r, u8* g, u8* b, u8* a) {
    *r = (u8)(((val >> 11) & 0x1F) * 255 / 31);
    *g = (u8)(((val >> 5) & 0x3F) * 255 / 63);
    *b = (u8)((val & 0x1F) * 255 / 31);
    *a = 255;
}

/* Build a 256-entry RGBA8 palette from TLUT data.
 * is_be=1 for ROM/JSystem data (BE), 0 for emu64 tlutconv output (native LE). */
static void build_palette(const void* tlut_data, int tlut_fmt, int n_entries,
                          u8 palette[256][4], int is_be) {
    /* default: grayscale ramp for missing palette */
    for (int i = 0; i < 256; i++) {
        palette[i][0] = palette[i][1] = palette[i][2] = (u8)i;
        palette[i][3] = 255;
    }
    if (!tlut_data || n_entries <= 0) return;
    if (n_entries > 256) n_entries = 256;

    const u16* pal16 = (const u16*)tlut_data;
    const u8* pal_bytes = (const u8*)tlut_data;
    for (int i = 0; i < n_entries; i++) {
        u16 val;
        if (is_be) {
            val = read_be16(pal_bytes + i * 2);
        } else {
            val = pal16[i];
        }
        if (tlut_fmt == GX_TL_RGB5A3) {
            decode_rgb5a3_entry(val, &palette[i][0], &palette[i][1],
                               &palette[i][2], &palette[i][3]);
        } else if (tlut_fmt == GX_TL_RGB565) {
            decode_rgb565_entry(val, &palette[i][0], &palette[i][1],
                                &palette[i][2], &palette[i][3]);
        } else { /* GX_TL_IA8: high byte = intensity, low byte = alpha */
            if (is_be) {
                palette[i][0] = palette[i][1] = palette[i][2] = (u8)(val >> 8);
                palette[i][3] = (u8)(val & 0xFF);
            } else {
                /* LE read of BE bytes [I,A] swaps them */
                palette[i][0] = palette[i][1] = palette[i][2] = (u8)(val & 0xFF);
                palette[i][3] = (u8)(val >> 8);
            }
        }
    }
}

/* CI4: 8x8 blocks, 4bpp indexed */
static void decode_CI4(const u8* src, u8* dst, int w, int h, const u8 palette[256][4]) {
    int bw = (w + 7) / 8, bh = (h + 7) / 8;
    for (int by = 0; by < bh; by++) {
        for (int bx = 0; bx < bw; bx++) {
            for (int y = 0; y < 8; y++) {
                for (int x = 0; x < 8; x += 2) {
                    u8 val = *src++;
                    int px0 = bx * 8 + x, py = by * 8 + y;
                    int px1 = px0 + 1;
                    int ci0 = (val >> 4) & 0xF;
                    int ci1 = val & 0xF;
                    if (px0 < w && py < h) {
                        int idx = (py * w + px0) * 4;
                        dst[idx] = palette[ci0][0]; dst[idx+1] = palette[ci0][1];
                        dst[idx+2] = palette[ci0][2]; dst[idx+3] = palette[ci0][3];
                    }
                    if (px1 < w && py < h) {
                        int idx = (py * w + px1) * 4;
                        dst[idx] = palette[ci1][0]; dst[idx+1] = palette[ci1][1];
                        dst[idx+2] = palette[ci1][2]; dst[idx+3] = palette[ci1][3];
                    }
                }
            }
        }
    }
}

/* CI8: 8x4 blocks, 8bpp indexed */
static void decode_CI8(const u8* src, u8* dst, int w, int h, const u8 palette[256][4]) {
    int bw = (w + 7) / 8, bh = (h + 3) / 4;
    for (int by = 0; by < bh; by++) {
        for (int bx = 0; bx < bw; bx++) {
            for (int y = 0; y < 4; y++) {
                for (int x = 0; x < 8; x++) {
                    u8 val = *src++;
                    int px = bx * 8 + x, py = by * 4 + y;
                    if (px < w && py < h) {
                        int idx = (py * w + px) * 4;
                        dst[idx] = palette[val][0]; dst[idx+1] = palette[val][1];
                        dst[idx+2] = palette[val][2]; dst[idx+3] = palette[val][3];
                    }
                }
            }
        }
    }
}

static void decode_gc_texture(const void* src, u8* dst_rgba, int w, int h, u32 fmt,
                              const u8 palette[256][4]) {
    /* transparent fallback for unhandled formats */
    memset(dst_rgba, 0, w * h * 4);

    switch (fmt) {
        case GX_TF_I4:     decode_I4((const u8*)src, dst_rgba, w, h); break;
        case GX_TF_I8:     decode_I8((const u8*)src, dst_rgba, w, h); break;
        case GX_TF_IA4:    decode_IA4((const u8*)src, dst_rgba, w, h); break;
        case GX_TF_IA8:    decode_IA8((const u8*)src, dst_rgba, w, h); break;
        case GX_TF_RGB565: decode_RGB565((const u8*)src, dst_rgba, w, h); break;
        case GX_TF_RGB5A3: decode_RGB5A3((const u8*)src, dst_rgba, w, h); break;
        case GX_TF_RGBA8:  decode_RGBA8((const u8*)src, dst_rgba, w, h); break;
        case GX_TF_C4:     decode_CI4((const u8*)src, dst_rgba, w, h, palette); break;
        case GX_TF_C8:     decode_CI8((const u8*)src, dst_rgba, w, h, palette); break;
        case GX_TF_CMPR:   decode_CMPR((const u8*)src, dst_rgba, w, h); break;
        default:
            break;
    }
}

#ifdef TARGET_SWITCH
/* Upload a decoded texture in the smallest GPU format that gives the same texels, as the GameCube
 * keeps them: its I4/I8/IA4/IA8, RGB565, RGB5A3 and palette textures are 4-16 bits per texel, the
 * decoder makes 32. Greyscale -> R8 (+alpha: RG8) with a swizzle; 5/6-bit colour -> RGB565 or
 * RGB5_A1; 4-bit -> RGBA4; anything else (CMPR blends, 3-bit alpha, RGBA8) stays RGBA8. The decoder
 * expands n-bit channels as floor(v*255/max): re-quantising gives v back, and the GPU then returns
 * v/max, the GameCube's own value. Fewer bytes per texel = less of the memory bandwidth the GPU is
 * short of. Packs in place (rgba is reused). */
unsigned g_ac_switch_tex_fmt_count[7]; /* R8, RG8, 565, 5551, 4444, RGBA8, total KB saved */

static int fits_bits(int c, int max) { /* c round-trips through `max` levels within 1 */
    int v = (c * max + 127) / 255;
    int back = v * 255 / max;
    return back - c <= 1 && c - back <= 1;
}

static u8 ok4[256], ok5[256], ok6[256];

static void compact_tables_init(void) {
    for (int c = 0; c < 256; c++) {
        ok4[c] = (u8)fits_bits(c, 15);
        ok5[c] = (u8)fits_bits(c, 31);
        ok6[c] = (u8)fits_bits(c, 63);
    }
}

/* CPU half (no GL; also runs on the decode thread): pick the format and pack in place.
 * Returns the kind (index into g_ac_switch_tex_fmt_count); *a_is_i_out for R8's alpha swizzle. */
static int compact_pack(u8* rgba, int w, int h, int* a_is_i_out, int* opaque_out) {
    const int n = w * h;
    int gray = 1, a_is_i = 1, opaque = 1, a_binary = 1, f565 = 1, f5551 = 1, f4444 = 1;
    for (int i = 0; i < n; i++) {
        const u8* p = rgba + i * 4;
        int r = p[0], g = p[1], b = p[2], a = p[3];
        if (r != g || g != b) gray = 0;
        if (a != r) a_is_i = 0;
        if (a != 255) opaque = 0;
        if (a != 0 && a != 255) a_binary = 0;
        if (!ok5[r] || !ok6[g] || !ok5[b]) f565 = 0;
        if (!ok5[r] || !ok5[g] || !ok5[b]) f5551 = 0;
        if (!ok4[r] || !ok4[g] || !ok4[b] || !ok4[a]) f4444 = 0;
    }
    int kind;
    if (gray && (a_is_i || opaque)) kind = 0;
    else if (gray) kind = 1;
    else if (opaque && f565) kind = 2;
    else if (a_binary && f5551) kind = 3;
    else if (f4444) kind = 4;
    else kind = 5;

    u16* p16 = (u16*)rgba;
    switch (kind) {
    case 0: /* R8: intensity; alpha = intensity (I4/I8) or 1 */
        for (int i = 0; i < n; i++) rgba[i] = rgba[i * 4];
        break;
    case 1: /* RG8: intensity + alpha (IA4/IA8) */
        for (int i = 0; i < n; i++) {
            u8 r = rgba[i * 4], a = rgba[i * 4 + 3];
            rgba[i * 2] = r;
            rgba[i * 2 + 1] = a;
        }
        break;
    case 2:
        for (int i = 0; i < n; i++) {
            const u8* p = rgba + i * 4;
            u16 v = (u16)((((p[0] * 31 + 127) / 255) << 11) | (((p[1] * 63 + 127) / 255) << 5) | ((p[2] * 31 + 127) / 255));
            p16[i] = v;
        }
        break;
    case 3:
        for (int i = 0; i < n; i++) {
            const u8* p = rgba + i * 4;
            u16 v = (u16)((((p[0] * 31 + 127) / 255) << 11) | (((p[1] * 31 + 127) / 255) << 6) |
                          (((p[2] * 31 + 127) / 255) << 1) | (p[3] ? 1 : 0));
            p16[i] = v;
        }
        break;
    case 4:
        for (int i = 0; i < n; i++) {
            const u8* p = rgba + i * 4;
            u16 v = (u16)((((p[0] * 15 + 127) / 255) << 12) | (((p[1] * 15 + 127) / 255) << 8) |
                          (((p[2] * 15 + 127) / 255) << 4) | ((p[3] * 15 + 127) / 255));
            p16[i] = v;
        }
        break;
    default:
        break;
    }
    *a_is_i_out = a_is_i;
    *opaque_out = opaque;
    return kind;
}

/* GL half: upload data packed by compact_pack into the bound texture */
static void compact_upload(int kind, int a_is_i, const u8* data, int w, int h) {
    const int n = w * h;
    switch (kind) {
    case 0:
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, w, h, 0, GL_RED, GL_UNSIGNED_BYTE, data);
        break;
    case 1:
        glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8, w, h, 0, GL_RG, GL_UNSIGNED_BYTE, data);
        break;
    case 2:
        glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB565, w, h, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, data);
        break;
    case 3:
        glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB5_A1, w, h, 0, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, data);
        break;
    case 4:
        glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA4, w, h, 0, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4, data);
        break;
    default:
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);
        break;
    }
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    if (kind <= 1) {
        /* intensity in R; alpha = intensity (I4/I8), 1, or G (IA4/IA8) */
        GLint a = kind == 1 ? GL_GREEN : a_is_i ? GL_RED : GL_ONE;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_RED);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, GL_RED);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_RED);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, a);
    }
    g_ac_switch_tex_fmt_count[kind]++;
    g_ac_switch_tex_fmt_count[6] += (unsigned)(n * (4 - (kind == 0 ? 1 : kind == 5 ? 4 : 2)) / 1024);
}

/* Returns 1 if every texel is opaque */
static int upload_compact_rgba(u8* rgba, int w, int h) {
    int a_is_i, opaque;
    int kind = compact_pack(rgba, w, h, &a_is_i, &opaque);
    compact_upload(kind, a_is_i, rgba, w, h);
    return opaque;
}

/* --- Background texture decoding (Switch) ---
 * Entering an area or opening a dialog creates dozens of textures in one frame, and decoding each
 * from GX tiles to RGBA and packing it took the main thread tens of milliseconds: the jump you
 * feel. Each frame now decodes on the main thread only until a small time budget is used; past it,
 * new textures are copied (source + palette) and handed to a thread on core 2, which is otherwise
 * idle. The GL texture name exists at once and goes into the cache marked pending; draws that
 * sample a pending texture are skipped (the object appears a frame or two later, during what is
 * usually a fade) instead of drawing untextured. Finished jobs are uploaded at the next frame start
 * or texture miss. */
#define TEX_ASYNC_JOBS 64
#define TEX_SYNC_BUDGET_US 2500

typedef struct {
    volatile int state; /* 0 free, 1 queued, 4 being decoded (worker), 2 decoded (main owns) */
    u32 frame;          /* s_tex_frame when queued */
    GLuint tex;
    int w, h, mips, kind, a_is_i, opaque; /* mips: 1 always, 2 only if opaque (see the miss path) */
    u32 fmt;
    u8* src;
    u8* rgba;
    u8 palette[256][4];
} TexAsyncJob;

static TexAsyncJob s_jobs[TEX_ASYNC_JOBS];
static SDL_sem* s_job_sem;
static SDL_Thread* s_job_thread;
static int s_job_next;          /* main: next slot to try */
static int s_jobs_pending;      /* main: jobs not yet uploaded */
static u64 s_sync_ticks;        /* main: decode time spent this frame */
static u32 s_tex_frame;         /* main: frames seen (pc_gx_texture_frame_start) */
unsigned g_ac_switch_tex_async; /* textures handed to the thread (for the log) */
unsigned g_ac_switch_tex_rescued; /* jobs the main thread finished itself (thread too slow) */

static void tex_job_decode(TexAsyncJob* j) {
    decode_gc_texture(j->src, j->rgba, j->w, j->h, j->fmt, (const u8 (*)[4])j->palette);
    j->kind = compact_pack(j->rgba, j->w, j->h, &j->a_is_i, &j->opaque);
    free(j->src);
    j->src = NULL;
    __atomic_store_n(&j->state, 2, __ATOMIC_RELEASE);
}

static int tex_job_worker(void* arg) {
    (void)arg;
    extern u32 svcSetThreadCoreMask(u32 handle, s32 core, u32 mask);
    svcSetThreadCoreMask(0xFFFF8000 /* CUR_THREAD_HANDLE */, 2, 1u << 2);
    for (;;) {
        SDL_SemWait(s_job_sem);
        for (int i = 0; i < TEX_ASYNC_JOBS; i++) {
            TexAsyncJob* j = &s_jobs[i];
            int queued = 1;
            /* claim it (the main thread may claim a job that waited too long) */
            if (!__atomic_compare_exchange_n(&j->state, &queued, 4, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                continue;
            tex_job_decode(j);
        }
    }
    return 0;
}

/* Bytes a GX texture occupies, including the padding up to whole tiles the decoders read */
static size_t gc_tex_bytes(int w, int h, u32 fmt) {
    int bw, bh, bpp = gc_format_bpp(fmt);
    switch (fmt) {
    case GX_TF_I4: case GX_TF_C4: case GX_TF_CMPR: bw = 8; bh = 8; break;
    case GX_TF_I8: case GX_TF_IA4: case GX_TF_C8: bw = 8; bh = 4; break;
    default: bw = 4; bh = 4; break;
    }
    return (size_t)((w + bw - 1) / bw * bw) * (size_t)((h + bh - 1) / bh * bh) * bpp / 8;
}

static int tex_async_is_pending(GLuint tex) {
    if (!s_jobs_pending || !tex) return 0;
    for (int i = 0; i < TEX_ASYNC_JOBS; i++) {
        if (s_jobs[i].state != 0 && s_jobs[i].tex == tex) return 1;
    }
    return 0;
}

static void tex_cache_clear_pending(GLuint tex) {
    for (int i = 0; i < TEX_CACHE_SIZE; i++) {
        if (tex_cache[i].live && tex_cache[i].gl_tex == tex) tex_cache[i].pending = 0;
    }
}

static void tex_cache_clear_mips(GLuint tex) {
    for (int i = 0; i < TEX_CACHE_SIZE; i++) {
        if (tex_cache[i].live && tex_cache[i].gl_tex == tex) tex_cache[i].mips = 0;
    }
}

/* Upload finished jobs (main thread, GL current, nothing deferred) */
static void tex_async_collect(void) {
    if (!s_jobs_pending) return;
    int done = 0;
    for (int i = 0; i < TEX_ASYNC_JOBS; i++) {
        TexAsyncJob* j = &s_jobs[i];
        if (__atomic_load_n(&j->state, __ATOMIC_ACQUIRE) != 2) continue;
        if (!done) pc_gx_draw_pending();
        glBindTexture(GL_TEXTURE_2D, j->tex);
        compact_upload(j->kind, j->a_is_i, j->rgba, j->w, j->h);
        if (j->mips == 1 || (j->mips == 2 && j->opaque)) {
            glGenerateMipmap(GL_TEXTURE_2D);
        } else if (j->mips == 2) {
            /* clamped with transparency: no mip chain after all (see the miss path) */
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            tex_cache_clear_mips(j->tex);
        }
        free(j->rgba);
        j->rgba = NULL;
        tex_cache_clear_pending(j->tex);
        j->state = 0;
        s_jobs_pending--;
        done++;
    }
    if (done) {
        pc_profiler_add_count_texture_bind();
        pc_gx_texture_bind_cache_invalidate();
        DIRTY(PC_GX_DIRTY_TEXTURES); /* re-evaluate which draws may sample */
    }
}

/* Main thread, once per frame. A texture may be missing for at most one frame: anything queued
 * before this frame and not finished is finished now, by this thread if the decode thread has not
 * started it, otherwise by waiting for it (it is mid-decode, a few ms at most). */
void pc_gx_texture_frame_start(void) {
    s_sync_ticks = 0;
    s_tex_frame++;
    if (s_jobs_pending) {
        for (int i = 0; i < TEX_ASYNC_JOBS; i++) {
            TexAsyncJob* j = &s_jobs[i];
            int st = __atomic_load_n(&j->state, __ATOMIC_ACQUIRE);
            if ((st != 1 && st != 4) || j->frame == s_tex_frame) continue;
            int queued = 1;
            if (__atomic_compare_exchange_n(&j->state, &queued, 4, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                tex_job_decode(j);
                g_ac_switch_tex_rescued++;
            } else {
                extern void svcSleepThread(s64 nano);
                u64 t0 = SDL_GetPerformanceCounter(), freq = SDL_GetPerformanceFrequency();
                while (__atomic_load_n(&j->state, __ATOMIC_ACQUIRE) == 4) {
                    if (SDL_GetPerformanceCounter() - t0 > freq / 2) {
                        printf("[TEX] decode thread stuck on a %dx%d texture for 500 ms\n", j->w, j->h);
                        break;
                    }
                    svcSleepThread(100000); /* 0.1 ms */
                }
            }
        }
    }
    tex_async_collect();
}

int pc_gx_texture_jobs_pending(void) { return s_jobs_pending; }

/* Any texture bound on a TEV/indirect stage still decoding? (draws are skipped while so) */
int pc_gx_texture_pending(GLuint tex) {
    return tex_async_is_pending(tex);
}

/* Hand a texture to the decode thread when this frame's main-thread budget is spent.
 * Returns 1 if queued (tex has no storage yet). */
static int tex_async_try(GLuint tex, const void* image_ptr, int w, int h, u32 fmt,
                         const u8 palette[256][4], int mips) {
    u64 budget = SDL_GetPerformanceFrequency() / 1000000 * TEX_SYNC_BUDGET_US;
    if (s_sync_ticks < budget) return 0;
    static int s_job_failed;
    if (!s_job_thread && !s_job_failed) {
        s_job_sem = SDL_CreateSemaphore(0);
        if (s_job_sem) s_job_thread = SDL_CreateThread(tex_job_worker, "TexDecode", NULL);
        if (s_job_thread) printf("[TEX] decode thread started on core 2\n");
        else { printf("[TEX] decode thread failed; decoding inline\n"); s_job_failed = 1; }
    }
    if (!s_job_thread) return 0;
    int slot = -1;
    for (int k = 0; k < TEX_ASYNC_JOBS; k++) {
        int i = (s_job_next + k) % TEX_ASYNC_JOBS;
        if (s_jobs[i].state == 0) { slot = i; break; }
    }
    if (slot < 0) return 0;
    TexAsyncJob* j = &s_jobs[slot];
    size_t bytes = gc_tex_bytes(w, h, fmt);
    j->src = (u8*)malloc(bytes);
    j->rgba = (u8*)malloc((size_t)w * h * 4);
    if (!j->src || !j->rgba) {
        free(j->src); free(j->rgba); j->src = j->rgba = NULL;
        return 0;
    }
    memcpy(j->src, image_ptr, bytes);
    memcpy(j->palette, palette, sizeof(j->palette));
    j->tex = tex; j->w = w; j->h = h; j->fmt = fmt; j->mips = mips; j->frame = s_tex_frame;
    s_job_next = slot + 1;
    s_jobs_pending++;
    g_ac_switch_tex_async++;
    __atomic_store_n(&j->state, 1, __ATOMIC_RELEASE);
    SDL_SemPost(s_job_sem);
    return 1;
}
#endif

static void pc_gx_load_tex_obj_impl(void* obj, u32 id) {
    pc_gx_flush_if_begin_complete();

    if (id >= 8 && id != 0xFF && id < 0x100) return;
    if (id >= 8) return;

#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
    PCTexObj* o = (PCTexObj*)obj;

#ifdef TARGET_PC
    {
        static int tex_diag_frame = 0;
        static int tex_diag_count = 0;
        tex_diag_count++;
        if (0 && tex_diag_frame < 3 && tex_diag_count <= 30) { /* disabled */
            fprintf(stderr, "[TEX] id=%d fmt=0x%x %dx%d ptr=%p tlut=%d",
                    id, o->format, o->width, o->height, o->image_ptr, o->tlut_name);
            if (o->image_ptr) {
                u8* d = (u8*)o->image_ptr;
                fprintf(stderr, " data=[%02x%02x%02x%02x]", d[0], d[1], d[2], d[3]);
            }
            if ((o->format == 8 || o->format == 9) && o->tlut_name >= 0 && o->tlut_name < 16) {
                fprintf(stderr, " tlut_data=%p entries=%d is_be=%d",
                        g_gx.tlut[o->tlut_name].data,
                        g_gx.tlut[o->tlut_name].n_entries,
                        g_gx.tlut[o->tlut_name].is_be);
                if (g_gx.tlut[o->tlut_name].data) {
                    u16* pal = (u16*)g_gx.tlut[o->tlut_name].data;
                    fprintf(stderr, " pal=[%04x %04x %04x %04x]", pal[0], pal[1], pal[2], pal[3]);
                }
            }
            fprintf(stderr, "\n");
        }
        if (tex_diag_count > 100) { tex_diag_count = 0; tex_diag_frame++; }
    }
#endif
    void* image_ptr = o->image_ptr;
    int width = (int)o->width;
    int height = (int)o->height;
    u32 format = o->format;
    u32 wrap_s = o->wrap_s, wrap_t = o->wrap_t;
    u32 tlut_key = (format == GX_TF_C4 || format == GX_TF_C8) ? o->tlut_name : 0xFFFFFFFF;
    uintptr_t tlut_ptr_key = 0;
#else
    u32* o = (u32*)obj;
    void* image_ptr = (void*)(uintptr_t)o[TEXOBJ_IMAGE_PTR];
    int width = (int)o[TEXOBJ_WIDTH];
    int height = (int)o[TEXOBJ_HEIGHT];
    u32 format = o[TEXOBJ_FORMAT];
    u32 wrap_s = o[TEXOBJ_WRAP_S], wrap_t = o[TEXOBJ_WRAP_T];
    u32 tlut_key = (format == GX_TF_C4 || format == GX_TF_C8) ? o[TEXOBJ_TLUT_NAME] : 0xFFFFFFFF;
    u32 tlut_ptr_key = 0;
#endif
    u32 tlut_hash_key = 0;
    /* The setting is a PC sampler override: enabled preserves the GX
     * request, while disabled forces nearest-neighbor for every game texture. */
#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
    u32 filter_mode = g_pc_settings.texture_filtering ? o->min_filter : GX_NEAR;
#else
    u32 filter_mode = g_pc_settings.texture_filtering ? o[TEXOBJ_MIN_FILTER] : GX_NEAR;
#endif

    if (format == GX_TF_C4 || format == GX_TF_C8) {
#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
        int tlut_name = (int)o->tlut_name;
#else
        int tlut_name = (int)o[TEXOBJ_TLUT_NAME];
#endif
        if (tlut_name >= 0 && tlut_name < 16 && g_gx.tlut[tlut_name].data) {
            tlut_ptr_key = (uintptr_t)g_gx.tlut[tlut_name].data;
            tlut_hash_key = tlut_content_hash(g_gx.tlut[tlut_name].data,
                                              g_gx.tlut[tlut_name].format,
                                              g_gx.tlut[tlut_name].n_entries,
                                              g_gx.tlut[tlut_name].is_be);
        }
    }

#ifdef PC_GX_EFB_CAPTURE
    /* EFB capture bypass: use full-res FBO texture instead of re-decoding */
    {
#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
        GLuint efb_tex = pc_gx_efb_capture_find((uintptr_t)image_ptr);
#else
        GLuint efb_tex = pc_gx_efb_capture_find(o[TEXOBJ_IMAGE_PTR]);
#endif
        if (efb_tex) {
            pc_gx_draw_pending();
            glBindTexture(GL_TEXTURE_2D, efb_tex);
            pc_profiler_add_count_texture_bind();
            pc_gx_texture_bind_cache_invalidate();
            GLenum gl_filter = filter_mode ? GL_LINEAR : GL_NEAREST;
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, gl_filter);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, gl_filter);
#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
            o->gl_tex = efb_tex;
#else
            o[TEXOBJ_GL_TEX] = efb_tex;
#endif
            g_gx.gl_textures[id] = efb_tex;
            g_gx.tex_obj_w[id] = width;
            g_gx.tex_obj_h[id] = height;
            g_gx.tex_obj_fmt[id] = (int)format;
            DIRTY(PC_GX_DIRTY_TEXTURES);
            return;
        }
    }
#endif

    /* detect when emu64 reuses the same buffer with different data */
    u32 hash = tex_content_hash(image_ptr, width, height, format);

    /* cache lookup */
#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
    uintptr_t data_ptr_key = (uintptr_t)image_ptr;
    TexCacheEntry* cached = tex_cache_find(data_ptr_key, width, height, format, tlut_key,
#else
    TexCacheEntry* cached = tex_cache_find(o[TEXOBJ_IMAGE_PTR], width, height, format, tlut_key,
#endif
                                           tlut_ptr_key, tlut_hash_key, hash);
    if (cached) {
        tex_cache_hits++;
        GLuint tex = cached->gl_tex;
        int slot_changed = g_gx.gl_textures[id] != tex ||
            g_gx.tex_obj_w[id] != width ||
            g_gx.tex_obj_h[id] != height ||
            g_gx.tex_obj_fmt[id] != (int)format;
        int params_changed = cached->wrap_s != wrap_s || cached->wrap_t != wrap_t ||
            cached->min_filter != filter_mode;

        /* update wrap/filter if changed */
        if (params_changed) {
            pc_gx_draw_pending();
            glBindTexture(GL_TEXTURE_2D, tex);
            pc_profiler_add_count_texture_bind();
            pc_gx_texture_bind_cache_invalidate();
        }
        if (cached->wrap_s != wrap_s || cached->wrap_t != wrap_t) {
            GLenum gl_ws = (wrap_s == 2) ? GL_MIRRORED_REPEAT :
                           (wrap_s == 0) ? GL_CLAMP_TO_EDGE : GL_REPEAT;
            GLenum gl_wt = (wrap_t == 2) ? GL_MIRRORED_REPEAT :
                           (wrap_t == 0) ? GL_CLAMP_TO_EDGE : GL_REPEAT;
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, gl_ws);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, gl_wt);
            cached->wrap_s = wrap_s;
            cached->wrap_t = wrap_t;
        }
        if (cached->min_filter != filter_mode) {
            GLenum gl_filter = filter_mode ? GL_LINEAR : GL_NEAREST;
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                            cached->external ? pc_texture_pack_min_filter(filter_mode)
                                             : pc_gx_gl_min_filter(filter_mode, cached->mips));
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, gl_filter);
            cached->min_filter = filter_mode;
        }

#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
        o->gl_tex = tex;
#else
        o[TEXOBJ_GL_TEX] = tex;
#endif
        g_gx.gl_textures[id] = tex;
        g_gx.tex_obj_w[id] = width;
        g_gx.tex_obj_h[id] = height;
        g_gx.tex_obj_fmt[id] = (int)format;
        if (slot_changed || params_changed) DIRTY(PC_GX_DIRTY_TEXTURES);
        return;
    }

    /* cache miss */
    tex_cache_misses++;
    pc_gx_draw_pending();
#ifdef TARGET_SWITCH
    tex_async_collect(); /* finished ones become drawable mid-frame */
#endif

    /* try texture pack replacement before decoding */
    if (pc_texture_pack_active()) {
        const void* tp_tlut = NULL;
        int tp_tlut_entries = 0;
        int tp_tlut_is_be = 1;
        if ((format == GX_TF_C4 || format == GX_TF_C8)) {
#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
            int tlut_name = (int)o->tlut_name;
#else
            int tlut_name = (int)o[TEXOBJ_TLUT_NAME];
#endif
            if (tlut_name >= 0 && tlut_name < 16 && g_gx.tlut[tlut_name].data) {
                tp_tlut = g_gx.tlut[tlut_name].data;
                tp_tlut_entries = g_gx.tlut[tlut_name].n_entries;
                tp_tlut_is_be = g_gx.tlut[tlut_name].is_be;
            }
        }
        int data_size = (width * height * gc_format_bpp(format)) / 8;
        int hd_w = 0, hd_h = 0;
        GLuint hd_tex = pc_texture_pack_lookup(image_ptr, data_size,
                                               width, height, format,
                                               tp_tlut, tp_tlut_entries, tp_tlut_is_be,
                                               &hd_w, &hd_h);
        if (hd_tex) {
            glBindTexture(GL_TEXTURE_2D, hd_tex);
            pc_profiler_add_count_texture_bind();
            pc_gx_texture_bind_cache_invalidate();
            GLenum gl_ws = (wrap_s == 2) ? GL_MIRRORED_REPEAT :
                           (wrap_s == 0) ? GL_CLAMP_TO_EDGE : GL_REPEAT;
            GLenum gl_wt = (wrap_t == 2) ? GL_MIRRORED_REPEAT :
                           (wrap_t == 0) ? GL_CLAMP_TO_EDGE : GL_REPEAT;
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, gl_ws);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, gl_wt);
            {
                GLenum gl_filter = filter_mode ? GL_LINEAR : GL_NEAREST;
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                                pc_texture_pack_min_filter(filter_mode));
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, gl_filter);
            }

#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
            TexCacheEntry* entry = tex_cache_insert(data_ptr_key, width, height, format,
#else
            TexCacheEntry* entry = tex_cache_insert(o[TEXOBJ_IMAGE_PTR], width, height, format,
#endif
                                                    tlut_key, tlut_ptr_key, tlut_hash_key, hash, hd_tex);
            entry->wrap_s = wrap_s;
            entry->wrap_t = wrap_t;
            entry->min_filter = filter_mode;
            entry->external = 1;

#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
            o->gl_tex = hd_tex;
#else
            o[TEXOBJ_GL_TEX] = hd_tex;
#endif
            g_gx.gl_textures[id] = hd_tex;
            g_gx.tex_obj_w[id] = width;
            g_gx.tex_obj_h[id] = height;
            g_gx.tex_obj_fmt[id] = (int)format;
            DIRTY(PC_GX_DIRTY_TEXTURES);
            return;
        }
    }

    GLuint tex;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    pc_profiler_add_count_texture_bind();
    pc_gx_texture_bind_cache_invalidate();

    int mips = 0;
#ifdef TARGET_SWITCH
    {
        extern unsigned g_ac_switch_tex_creates; /* hitch diagnostics (switch_glue.c) */
        g_ac_switch_tex_creates++;
    }
    /* Mip chain for textures that get minified: tiled ones (ground, walls, trees: repeat/mirror
     * wrap) and ones the game itself mipmaps. Without mips a distant tiled surface reads texels
     * scattered over the whole texture for every pixel, which on the Switch's shared memory bus is
     * the most expensive thing a draw can do. Clamped UI/HUD textures (drawn ~1:1) keep their look. */
#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
    int game_mips = o->mipmap != 0;
#else
    int game_mips = o[TEXOBJ_MIPMAP] != 0;
#endif
    /* Clamped textures too (characters, signs, fences, furniture), but only fully opaque ones
     * (mips = 2: decided once the texels are known). Drawn small in the distance they thrash the
     * texture cache just the same, and anything drawn at about its own size (HUD, text) still reads
     * level 0. Cut-out textures are left alone: averaged-down alpha in the smaller levels can fail the
     * alpha test and eat away (or erase) the shape the game draws with it. */
    if (filter_mode && width >= 16 && height >= 16)
        mips = (game_mips || wrap_s != 0 || wrap_t != 0) ? 1 : 2;
    int queued = 0;
    u64 miss_t0 = SDL_GetPerformanceCounter();
#endif

    if (image_ptr && width > 0 && height > 0 && width <= 1024 && height <= 1024) {
        u8* rgba = (u8*)malloc(width * height * 4);
        if (rgba) {
            u8 palette[256][4];
            if (format == GX_TF_C4 || format == GX_TF_C8) {
#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
                int tlut_name = (int)o->tlut_name;
#else
                int tlut_name = (int)o[TEXOBJ_TLUT_NAME];
#endif
                if (tlut_name >= 0 && tlut_name < 16 && g_gx.tlut[tlut_name].data) {
                    build_palette(g_gx.tlut[tlut_name].data,
                                  g_gx.tlut[tlut_name].format,
                                  g_gx.tlut[tlut_name].n_entries,
                                  palette,
                                  g_gx.tlut[tlut_name].is_be);
                } else {
                    build_palette(NULL, 0, 0, palette, 0);
                }
            } else {
                build_palette(NULL, 0, 0, palette, 0);
            }

#ifdef TARGET_SWITCH
            if (tex_async_try(tex, image_ptr, width, height, format,
                              (const u8 (*)[4])palette, mips)) {
                queued = 1;
            } else {
                decode_gc_texture(image_ptr, rgba, width, height, format, palette);
                int opaque = upload_compact_rgba(rgba, width, height);
                if (mips == 2 && !opaque) mips = 0;
            }
#else
            decode_gc_texture(image_ptr, rgba, width, height, format, palette);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, rgba);
#endif
            PC_GL_CHECK("glTexImage2D");
            free(rgba);
        } else {
            u8 white[4] = {255, 255, 255, 255};
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
        }
    } else {
        u8 white[4] = {255, 255, 255, 255};
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
    }

#ifdef TARGET_SWITCH
    if (mips) {
        if (!queued) glGenerateMipmap(GL_TEXTURE_2D); /* queued: after the upload */
    }
    if (!queued) s_sync_ticks += SDL_GetPerformanceCounter() - miss_t0;
#endif
    {
        GLenum gl_filter = filter_mode ? GL_LINEAR : GL_NEAREST;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, pc_gx_gl_min_filter(filter_mode, mips));
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, gl_filter);
    }

    {
        GLenum gl_ws = (wrap_s == 2) ? GL_MIRRORED_REPEAT :
                       (wrap_s == 0) ? GL_CLAMP_TO_EDGE : GL_REPEAT;
        GLenum gl_wt = (wrap_t == 2) ? GL_MIRRORED_REPEAT :
                       (wrap_t == 0) ? GL_CLAMP_TO_EDGE : GL_REPEAT;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, gl_ws);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, gl_wt);
    }

    /* insert into cache */
#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
    TexCacheEntry* entry = tex_cache_insert(data_ptr_key, width, height, format, tlut_key,
#else
    TexCacheEntry* entry = tex_cache_insert(o[TEXOBJ_IMAGE_PTR], width, height, format, tlut_key,
#endif
                                            tlut_ptr_key, tlut_hash_key, hash, tex);
    entry->wrap_s = wrap_s;
    entry->wrap_t = wrap_t;
    entry->min_filter = filter_mode;
    entry->mips = (u8)(mips != 0); /* a queued "if opaque" (2) is settled when it is uploaded */
#ifdef TARGET_SWITCH
    entry->pending = (u8)queued;
#endif

#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
    o->gl_tex = tex;
#else
    o[TEXOBJ_GL_TEX] = tex;
#endif
    g_gx.gl_textures[id] = tex;
    g_gx.tex_obj_w[id] = width;
    g_gx.tex_obj_h[id] = height;
    g_gx.tex_obj_fmt[id] = (int)format;
    DIRTY(PC_GX_DIRTY_TEXTURES);
}

void GXLoadTexObj(void* obj, u32 id) {
    Uint64 prof_start = pc_profiler_begin_timer();
    pc_gx_load_tex_obj_impl(obj, id);
    pc_profiler_add_time(PC_PROF_TIMER_TEXOBJ, prof_start);
}

u32 GXGetTexBufferSize(u16 width, u16 height, u32 format, GXBool mipmap, u8 max_lod) {
    u32 bpp = (u32)gc_format_bpp(format);
    u32 total = (width * height * bpp) / 8;
    if (mipmap) {
        u32 w = width, h = height;
        for (u8 lod = 1; lod <= max_lod && (w > 1 || h > 1); lod++) {
            if (w > 1) w >>= 1;
            if (h > 1) h >>= 1;
            total += (w * h * bpp) / 8;
        }
    }
    return total;
}

void GXInvalidateTexAll(void) {
    /* no-op: PC cache keys on pointer+format, no TMEM to flush */
}
void GXInvalidateTexRegion(void* region) { (void)region; }

/* --- TLUT --- */

void GXInitTlutObj(void* obj, void* lut, u32 fmt, u16 n_entries) {
#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
    PCTlutObj* o = (PCTlutObj*)obj;
    memset(o, 0, sizeof(PCTlutObj));
    o->data = lut;
    o->format = fmt;
    o->n_entries = n_entries;
#else
    u32* o = (u32*)obj;
    memset(o, 0, 4 * sizeof(u32));
    o[TLUTOBJ_DATA] = (u32)(uintptr_t)lut;
    o[TLUTOBJ_FORMAT] = fmt;
    o[TLUTOBJ_N_ENTRIES] = n_entries;
#endif
}

void GXLoadTlut(void* obj, u32 idx) {
    pc_gx_flush_if_begin_complete();
    if (idx >= 16) return;
#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
    PCTlutObj* o = (PCTlutObj*)obj;
    g_gx.tlut[idx].data = (const void*)o->data;
    g_gx.tlut[idx].format = (int)o->format;
    g_gx.tlut[idx].n_entries = (int)o->n_entries;
#else
    u32* o = (u32*)obj;
    g_gx.tlut[idx].data = (const void*)(uintptr_t)o[TLUTOBJ_DATA];
    g_gx.tlut[idx].format = (int)o[TLUTOBJ_FORMAT];
    g_gx.tlut[idx].n_entries = (int)o[TLUTOBJ_N_ENTRIES];
#endif
    g_gx.tlut[idx].is_be = 1; /* default to BE (ROM/JSystem data) */
}

/* PC_GX_TLUT_MODE env var: "be" forces BE decode for diagnostics */
static int pc_gx_tlut_force_be(void) {
    static int init = 0;
    static int force_be = 0;
    if (!init) {
        const char* mode = getenv("PC_GX_TLUT_MODE");
        if (mode != NULL) {
            if (mode[0] == 'b' || mode[0] == 'B') {
                force_be = 1;
            }
        }
        init = 1;
    }
    return force_be;
}

/* Mark a TLUT slot as native-LE (from emu64 tlutconv) */
void pc_gx_tlut_set_native_le(unsigned int idx) {
    if (idx < 16) {
        if (pc_gx_tlut_force_be()) {
            g_gx.tlut[idx].is_be = 1;
        } else {
            g_gx.tlut[idx].is_be = 0;
        }
    }
}

void GXInitTexCacheRegion(void* region, GXBool is_32b, u32 tmem_even, u32 size_even,
                          u32 tmem_odd, u32 size_odd) {
    (void)region; (void)is_32b; (void)tmem_even; (void)size_even; (void)tmem_odd; (void)size_odd;
}

void* GXSetTexRegionCallback(void* callback) { return NULL; }
void GXInitTlutRegion(void* region, u32 tmem_addr, u32 tlut_size) {
    (void)region; (void)tmem_addr; (void)tlut_size;
}

/* --- accessors --- */
#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
GXBool GXGetTexObjMipMap(const void* obj) { return ((const PCTexObj*)obj)->mipmap != 0; }
u32    GXGetTexObjFmt(const void* obj)    { return ((const PCTexObj*)obj)->format; }
u16    GXGetTexObjHeight(const void* obj) { return (u16)((const PCTexObj*)obj)->height; }
u16    GXGetTexObjWidth(const void* obj)  { return (u16)((const PCTexObj*)obj)->width; }
u32    GXGetTexObjWrapS(const void* obj)  { return ((const PCTexObj*)obj)->wrap_s; }
u32    GXGetTexObjWrapT(const void* obj)  { return ((const PCTexObj*)obj)->wrap_t; }
void*  GXGetTexObjData(const void* obj)   { return ((const PCTexObj*)obj)->image_ptr; }
#else
GXBool GXGetTexObjMipMap(const void* obj) { return ((const u32*)obj)[TEXOBJ_MIPMAP] != 0; }
u32    GXGetTexObjFmt(const void* obj)    { return ((const u32*)obj)[TEXOBJ_FORMAT]; }
u16    GXGetTexObjHeight(const void* obj) { return (u16)((const u32*)obj)[TEXOBJ_HEIGHT]; }
u16    GXGetTexObjWidth(const void* obj)  { return (u16)((const u32*)obj)[TEXOBJ_WIDTH]; }
u32    GXGetTexObjWrapS(const void* obj)  { return ((const u32*)obj)[TEXOBJ_WRAP_S]; }
u32    GXGetTexObjWrapT(const void* obj)  { return ((const u32*)obj)[TEXOBJ_WRAP_T]; }
void*  GXGetTexObjData(const void* obj)   { return (void*)(uintptr_t)((const u32*)obj)[TEXOBJ_IMAGE_PTR]; }
#endif

void GXDestroyTexObj(void* obj) {
#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
    PCTexObj* o = (PCTexObj*)obj;
#else
    u32* o = (u32*)obj;
#endif
    /* don't delete GL texture here; cache eviction handles that */
#if defined(TARGET_PC) && __SIZEOF_POINTER__ == 8
    o->gl_tex = 0;
#else
    o[TEXOBJ_GL_TEX] = 0;
#endif
}

void GXDestroyTlutObj(void* obj) { (void)obj; }
