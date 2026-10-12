/* switch_glue.c — Nintendo Switch platform glue for the AC PC port.
 *
 * The Switch build reuses the Android code paths (TARGET_ANDROID: OpenGL ES 3
 * context, widescreen UI, aspect handling) and provides the Android glue API
 * here instead of app/src/main/cpp/android/android_glue.c:
 *
 * - android_bootstrap(): chdir() into sdmc:/switch/AnimalCrossing-gcNX so every
 *   relative path the port uses (settings.ini, save/, cache/, and
 *   the disc image next to the .nro) works unchanged, and log stdout/stderr there.
 * - ac_glShaderSource(): desktop GLSL (#version 330 core) -> GLSL ES 3.00.
 * - the touch-overlay globals PADRead reads (always 0: no overlay on Switch).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <dirent.h>
#include <strings.h>
#include <sys/iosupport.h>
#include <sys/stat.h>
#include <unistd.h>

#include <switch.h>
#include <SDL.h>
#include <GLES3/gl3.h>

#include "android_glue.h"

/* The app's folder is the one the .nro was started from (argv[0] from the Homebrew loader), whatever
 * it is called: the disc image, save/, cache/, settings and logs all live there, and the process
 * chdir()s into it at start so everything else uses relative paths. Without a path (some network
 * launchers pass none) it is AC_SWITCH_DEFAULT_DIR. */
#define AC_SWITCH_DEFAULT_DIR "sdmc:/switch/AnimalCrossing-gcNX"
static char s_app_dir[512] = AC_SWITCH_DEFAULT_DIR;
#define AC_SWITCH_CACHE_DIR "cache" /* relative to the app folder; also in pc_gx_tev.c */

static void find_app_dir(void) {
    extern char** __system_argv;
    extern int __system_argc;
    const char* a0 = (__system_argc > 0 && __system_argv) ? __system_argv[0] : NULL;
    const char* slash = a0 ? strrchr(a0, '/') : NULL;
    if (a0 && slash && strncmp(a0, "sdmc:/", 6) == 0 && (size_t)(slash - a0) < sizeof(s_app_dir)) {
        memcpy(s_app_dir, a0, (size_t)(slash - a0));
        s_app_dir[slash - a0] = '\0';
    }
}

/* The app folder for messages, upper-case for the loading font, "sdmc:" shown as "SD:" */
static const char* app_dir_display(void) {
    static char buf[64];
    const char* p = s_app_dir;
    if (strncmp(p, "sdmc:", 5) == 0) p += 5;
    snprintf(buf, sizeof(buf), "SD:%s", p);
    for (char* c = buf; *c; c++) *c = (char)toupper((unsigned char)*c);
    return buf;
}
#ifdef AC_SWITCH_MESA_CACHE
#include "mesa_switch.h"
#endif

static int s_first_run;  /* defined with the loading screen below */
static u64 s_boot_tick;
static void set_gpu_profile(void);
static void log_clocks(const char* when);

/* stdout.log is buffered (see android_bootstrap): write it out now */
void ac_switch_log_flush(void) {
    fflush(stdout);
}
/* Set by the applet hook (dock/undock, performance mode, back from sleep); ac_switch_frame
 * logs the new mode and clocks and lets dynamic resolution re-settle */
static volatile int s_mode_changed;

static void log_applet_hook(AppletHookType hook, void* param) {
    (void)param;
    if (hook == AppletHookType_OnOperationMode || hook == AppletHookType_OnPerformanceMode ||
        hook == AppletHookType_OnResume)
        s_mode_changed = 1;
    if (hook == AppletHookType_OnFocusState || hook == AppletHookType_OnExitRequest) {
        printf("[AC/Switch] applet event %d (HOME/close): writing the log out\n", (int)hook);
        ac_switch_log_flush();
    }
}
extern int g_pc_switch_dynres; /* settings.ini switch_dynamic_res */

static void ensure_dir(const char* path) {
    mkdir(path, 0777);
}

/* --- logging on/off (settings.ini enable_logging) ------------------------- *
 * Off, stdout and stderr go to "null:", a device that drops everything, so the game's printf calls
 * still work but nothing reaches the SD card; the profiler and the ZL+ZR+L3 dump are off too. */
static ssize_t null_write(struct _reent* r, void* fd, const char* ptr, size_t len) {
    (void)r; (void)fd; (void)ptr;
    return (ssize_t)len;
}
static int null_open(struct _reent* r, void* file, const char* path, int flags, int mode) {
    (void)r; (void)file; (void)path; (void)flags; (void)mode;
    return 0;
}
static int null_close(struct _reent* r, void* fd) {
    (void)r; (void)fd;
    return 0;
}
static const devoptab_t s_null_dev = {
    .name = "null", .structSize = sizeof(int), .open_r = null_open, .close_r = null_close, .write_r = null_write,
};

static int s_logging = -1; /* -1 = not set up yet */
static int s_logs_opened;  /* this run's log files exist (later reopened for appending) */

static int read_logging_setting(void) {
    int on = 0; /* the default in pc_settings.c */
    FILE* f = fopen("settings.ini", "r");
    char line[160];
    if (!f) return on;
    while (fgets(line, sizeof(line), f)) {
        const char* p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "enable_logging", 14) == 0 && (p = strchr(p, '=')) != NULL) on = atoi(p + 1) != 0;
    }
    fclose(f);
    return on;
}

int ac_switch_logging_enabled(void) {
    return s_logging == 1;
}

void ac_switch_set_logging(int on) {
    /* Buffered: an SD card write mid-play took ~260 ms now and then (the regular hitches). Written
     * out at moments that are pauses anyway (ac_switch_log_flush), at exit and on a crash; stderr
     * stays unbuffered (rare, and wanted even if the process dies). */
    static char out_buf[64 * 1024];
    extern int g_pc_profile_enabled;
    on = on != 0;
    if (on == s_logging) return;
    fflush(stdout);
    fflush(stderr);
    if (on) {
        if (!s_logs_opened) {
            /* keep the previous run's logs: a crash on the next launch must not wipe them */
            remove("stdout.prev.log");
            remove("stderr.prev.log");
            rename("stdout.log", "stdout.prev.log");
            rename("stderr.log", "stderr.prev.log");
            /* written and closed at once: proves main() ran and the SD card is writable */
            FILE* b = fopen("boot.txt", "w");
            if (b) {
                fprintf(b, "main() reached, build " __DATE__ " " __TIME__ "\n");
                fclose(b);
            }
        }
        freopen("stdout.log", s_logs_opened ? "a" : "w", stdout);
        freopen("stderr.log", s_logs_opened ? "a" : "w", stderr);
        s_logs_opened = 1;
        setvbuf(stdout, out_buf, _IOFBF, sizeof(out_buf));
        setvbuf(stderr, NULL, _IONBF, 0);
    } else {
        freopen("null:/", "w", stdout);
        freopen("null:/", "w", stderr);
        setvbuf(stdout, out_buf, _IOFBF, sizeof(out_buf));
    }
    if (s_logging != -1) g_pc_profile_enabled = on; /* at boot the profiler is set up below */
    s_logging = on;
    if (on) printf("[AC/Switch] logging on\n");
}

void android_bootstrap(void) {
    ensure_dir("sdmc:/switch");
    find_app_dir();
    ensure_dir(s_app_dir);
    chdir(s_app_dir);
    s_boot_tick = armGetSystemTick();
    {
        struct stat st;
        s_first_run = stat("settings.ini", &st) != 0;
    }
    ensure_dir("save");
    ensure_dir("save/card_a");
    ensure_dir("save/card_b");

    /* crash.log is written on a crash whether or not logging is on */
    remove("crash.prev.log");
    rename("crash.log", "crash.prev.log");
    /* settings.ini enable_logging (Gameplay tab), read now: the log files open before the settings
     * load. pc_settings_apply switches it live later. */
    AddDevice(&s_null_dev);
    ac_switch_set_logging(read_logging_setting());
    {
        atexit(ac_switch_log_flush);
        /* HOME (focus change) and close requests: write the log out before the app is parked or
         * closed, so a session ended from the HOME menu keeps its last minute */
        static AppletHookCookie s_log_hook;
        appletHook(&s_log_hook, log_applet_hook, NULL);
    }

    printf("[AC/Switch] " AC_APP_NAME " v" AC_APP_VERSION ", built " __DATE__ " " __TIME__ "\n");
    printf("[AC/Switch] bootstrap done (app folder %s)\n", s_app_dir);

    /* Caches (shader list + Mesa's compiled shaders) in the app folder's cache/: everything the app
     * writes stays inside its own folder, and save/ holds saves only. Keep cache/ when updating for a
     * fast first start (without it the shaders are compiled once again). */
    ensure_dir(AC_SWITCH_CACHE_DIR);
#ifdef AC_SWITCH_MESA_CACHE
    /* Mesa's persistent shader cache (switch/mesa): read when EGL starts, so set before SDL_Init */
    ensure_dir(AC_SWITCH_CACHE_DIR "/mesa");
    {
        static char mesa_dir[600];
        snprintf(mesa_dir, sizeof(mesa_dir), "%s/" AC_SWITCH_CACHE_DIR "/mesa", s_app_dir);
        setenv("MESA_SHADER_CACHE_DIR", mesa_dir, 1);
        printf("[AC/Switch] Mesa shader cache in %s\n", mesa_dir);
    }
#endif
    /* Start-up (Mesa compiling shaders on the CPU, first disc reads) is CPU bound: boost the CPU to
     * 1785 MHz until the game has been running for a while (ac_switch_frame). The boost throttles the
     * GPU, so it must not stay on during play. */
    if (hosversionAtLeast(7, 0, 0) && R_SUCCEEDED(appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad))) {
        printf("[AC/Switch] CPU boost on for loading\n");
    }
    set_gpu_profile(); /* takes effect when the boost ends (ac_switch_frame) */

    /* Frame profiler (pc_profiler.c): per-stage timings into stdout.log every 300 frames. */
    {
        extern int g_pc_profile_enabled, g_pc_profile_interval;
        g_pc_profile_enabled = s_logging == 1; /* off with logging (settings.ini enable_logging) */
        g_pc_profile_interval = 1800; /* detailed dump every ~30 s (the log is written out in pauses) */
    }
    {
        /* applet mode (album) gives homebrew far less memory than title takeover */
        u64 total = 0, used = 0;
        svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
        svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
        printf("[AC/Switch] applet type %d (%s), memory %llu MB used of %llu MB\n", (int)appletGetAppletType(),
               appletGetAppletType() == AppletType_Application ? "title takeover" : "applet mode",
               (unsigned long long)(used >> 20), (unsigned long long)(total >> 20));
    }
}

/* --- GLSL desktop -> ES rewrite (same as android_glue.c) ------------ */

static char* rewrite_glsl(const char* src) {
    static const char prefix[] =
        "#version 300 es\n"
        "precision highp float;\n"
        "precision highp int;\n"
        "precision highp sampler2D;\n"
        /* GX lighting per vertex, as the GameCube does it (default.vert/.frag): on the Switch the
         * per-pixel version was most of the GPU time of the lit, fogged scenery shaders */
        "#define AC_VERTEX_LIGHTING 1\n";
    const char* nl = strchr(src, '\n');
    size_t head = (nl && strncmp(src, "#version", 8) == 0) ? (size_t)(nl - src) + 1 : 0;
    size_t len = strlen(prefix) + strlen(src + head) + 1;
    char* out = (char*)malloc(len);
    if (!out) return NULL;
    strcpy(out, prefix);
    strcat(out, src + head);
    return out;
}

int ac_glShaderSource(GLuint shader, GLsizei count,
                      const GLchar* const* string, const GLint* length) {
    if (count <= 0 || !string) return -1;

    size_t total = 1;
    for (GLsizei i = 0; i < count; i++) {
        total += length && length[i] >= 0 ? (size_t)length[i] : strlen(string[i]);
    }
    char* src = (char*)malloc(total);
    if (!src) return -1;
    size_t off = 0;
    for (GLsizei i = 0; i < count; i++) {
        size_t n = length && length[i] >= 0 ? (size_t)length[i] : strlen(string[i]);
        memcpy(src + off, string[i], n);
        off += n;
    }
    src[off] = '\0';

    char* rewritten = rewrite_glsl(src);
    free(src);
    if (!rewritten) return -1;

    const GLchar* rw = rewritten;
    glShaderSource(shader, 1, &rw, NULL); /* real ES entry, not the macro */
    free(rewritten);
    return 0;
}

/* --- crash.log ------------------------------------------------------- *
 * libnx calls __libnx_exception_handler on a CPU exception (instead of handing it straight to
 * the debugger/Atmosphere). It writes the registers and a frame-pointer backtrace as offsets into
 * the .nro image: look them up with
 *   aarch64-none-elf-addr2line -f -C -i -p -e build-switch/AnimalCrossing.elf 0xOFFSET ... */
u32 __nx_exception_ignoredebug = 1;
alignas(16) u8 __nx_exception_stack[0x8000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);

static const char* exception_name(u32 desc) {
    switch (desc) {
    case ThreadExceptionDesc_InstructionAbort: return "instruction abort";
    case ThreadExceptionDesc_MisalignedPC: return "misaligned PC";
    case ThreadExceptionDesc_MisalignedSP: return "misaligned SP";
    case ThreadExceptionDesc_SError: return "SError";
    case ThreadExceptionDesc_BadSVC: return "bad SVC";
    case ThreadExceptionDesc_Trap: return "trap (undefined instruction)";
    case ThreadExceptionDesc_Other: return "data abort / other";
    default: return "?";
    }
}

/* Load address and end of the .nro image. The linker script's __start__ is an absolute
 * symbol (0 at runtime under PIE), so the base comes from the memory region of our own
 * code; __end__ (end of .bss) is relocated normally. */
void ac_switch_image_range(u64* base, u64* end) {
    extern char __end__[];
    MemoryInfo mi;
    u32 pi;
    *base = 0;
    if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, (u64)(uintptr_t)&ac_switch_image_range))) *base = mi.addr;
    *end = (u64)(uintptr_t)__end__;
}

/* Writes the caller chain (frame-pointer walk, up to 8 frames) to stderr as offsets into the .nro's
 * image, for addr2line against the matching debug elf. For game-side anomalies that don't crash. */
void ac_switch_log_backtrace(const char* tag) {
    u64 base, end;
    ac_switch_image_range(&base, &end);
    fprintf(stderr, "[AC/Switch] %s, called from:", tag);
    u64* fp = (u64*)__builtin_frame_address(0);
    for (int i = 0; i < 8 && fp; i++) {
        u64 lr = fp[1];
        if (lr < base || lr >= end) break;
        fprintf(stderr, " +0x%llx", (unsigned long long)(lr - base));
        u64* next = (u64*)fp[0];
        if (next <= fp) break; /* the chain must go up the stack */
        fp = next;
    }
    fprintf(stderr, "\n");
}

/* True if p points into memory the game can own: the image (.data/.bss), the game arena
 * (48 MiB) or the newlib heap. Rejects garbage pointers recovered from 32-bit fields. */
int ac_switch_ptr_ok(const void* p) {
    extern char* fake_heap_start;
    extern char* fake_heap_end;
    extern u8* arena_memory;
    static u64 img_lo, img_hi;
    uintptr_t a = (uintptr_t)p;
    if (!img_lo) ac_switch_image_range(&img_lo, &img_hi);
    if (a >= img_lo && a < img_hi) return 1;
    if (arena_memory && a >= (uintptr_t)arena_memory && a < (uintptr_t)arena_memory + 48u * 1024u * 1024u) return 1;
    return a >= (uintptr_t)fake_heap_start && a < (uintptr_t)fake_heap_end;
}

void __libnx_exception_handler(ThreadExceptionDump* ctx) {
    u64 base, end;
    ac_switch_image_range(&base, &end);
    fflush(stdout); /* best effort: the buffered log up to the crash */
    FILE* f = fopen("crash.log", "w");
    if (!f) return;
#define OFF(v) ((v) >= base && (v) < end ? (v) - base : 0)
    fprintf(f, "Animal Crossing (Switch) crash\nexception: %s (0x%x), esr 0x%x\nimage: 0x%llx-0x%llx\n",
            exception_name(ctx->error_desc), ctx->error_desc, ctx->esr,
            (unsigned long long)base, (unsigned long long)end);
    fprintf(f, "PC  0x%016llx  image+0x%llx\nLR  0x%016llx  image+0x%llx\nSP  0x%016llx\nFP  0x%016llx\nFAR 0x%016llx (faulting data address)\n",
            (unsigned long long)ctx->pc.x, (unsigned long long)OFF(ctx->pc.x),
            (unsigned long long)ctx->lr.x, (unsigned long long)OFF(ctx->lr.x),
            (unsigned long long)ctx->sp.x, (unsigned long long)ctx->fp.x, (unsigned long long)ctx->far.x);
    for (int i = 0; i < 29; i++) {
        fprintf(f, "X%-2d 0x%016llx%s", i, (unsigned long long)ctx->cpu_gprs[i].x, (i % 2) ? "\n" : "   ");
    }
    fprintf(f, "\nbacktrace (image offsets, for addr2line):\n");
    {
        u64* fp = (u64*)ctx->fp.x;
        for (int i = 0; i < 48 && fp && ((u64)fp & 7) == 0 && (u64)fp >= ctx->sp.x &&
                        (u64)fp < ctx->sp.x + 0x400000; i++) {
            u64 ret = fp[1];
            fprintf(f, "  #%-2d 0x%016llx  image+0x%llx\n", i, (unsigned long long)ret, (unsigned long long)OFF(ret));
            if ((u64*)fp[0] <= fp) break;
            fp = (u64*)fp[0];
        }
    }
#undef OFF
    fclose(f);
}

/* --- loading screen -------------------------------------------------- *
 * Start-up runs on the main thread for a long time before the game draws its first frame (graphics
 * set-up, disc, asset loading). ac_switch_loading() presents a frame between those steps: a title, the
 * current step and a progress bar, drawn only with scissored glClear calls so it needs no shaders and
 * works before the renderer exists. */
static int s_first_run = 0;      /* no settings.ini yet: first start is the slow one */
static u64 s_boot_tick = 0;

static const char* glyph(char c) { /* 5x7 pixel font, rows top to bottom */
    static const char* az[26] = {
        "01110100011000111111100011000110001", "11110100011000111110100011000111110",
        "01110100011000010000100001000101110", "11110100011000110001100011000111110",
        "11111100001000011110100001000011111", "11111100001000011110100001000010000",
        "01110100011000010111100011000101111", "10001100011000111111100011000110001",
        "01110001000010000100001000010001110", "00111000100001000010000101001001100",
        "10001100101010011000101001001010001", "10000100001000010000100001000011111",
        "10001110111010110101100011000110001", "10001100011100110101100111000110001",
        "01110100011000110001100011000101110", "11110100011000111110100001000010000",
        "01110100011000110001101011001001101", "11110100011000111110101001001010001",
        "01111100001000001110000010000111110", "11111001000010000100001000010000100",
        "10001100011000110001100011000101110", "10001100011000110001100010101000100",
        "10001100011000110101101011010101010", "10001100010101000100010101000110001",
        "10001100010101000100001000010000100", "11111000010001000100010001000011111",
    };
    if (c >= 'A' && c <= 'Z') return az[c - 'A'];
    static const char* digits[10] = {
        "01110100011001110101110011000101110", "00100011000010000100001000010001110",
        "01110100010000100010001000100011111", "11111000100010000010000011000101110",
        "00010001100101010010111110001000010", "11111100001111000001000011000101110",
        "00110010001000011110100011000101110", "11111000010001000100010000100001000",
        "01110100011000101110100011000101110", "01110100011000101111000010001001100",
    };
    if (c >= '0' && c <= '9') return digits[c - '0'];
    if (c == '/') return "00001000010001000100010001000010000";
    if (c == '.') return "00000000000000000000000000110001100";
    if (c == ':') return "00000011000110000000011000110000000";
    if (c == '-') return "00000000000000011111000000000000000";
    if (c == ',') return "00000000000000000000001100010001000";
    if (c == '(') return "00010001000100001000010000010000010";
    if (c == ')') return "01000001000001000010000100010001000";
    if (c == '!') return "00100001000010000100001000000000100";
    if (c == '+') return "00000001000010011111001000010000000";
    if (c == '_') return "00000000000000000000000000000011111";
    return NULL; /* space and anything else: blank */
}

static void fill_rect(int x, int y, int w, int h, int fb_h) { /* y from the top */
    glScissor(x, fb_h - y - h, w, h);
    glClear(GL_COLOR_BUFFER_BIT);
}

static void set_color(u32 rgb) {
    glClearColor(((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f, 1.0f);
}

static int text_width(const char* s, int px) { return (int)strlen(s) * 6 * px - px; }

static void draw_text_at(const char* s, int x, int y, int px, int fb_h) { /* top-left at (x, y) */
    for (; *s; s++, x += 6 * px) {
        const char* g = glyph(*s);
        if (!g) continue;
        for (int i = 0; i < 35; i++) {
            if (g[i] == '1') fill_rect(x + (i % 5) * px, y + (i / 5) * px, px, px, fb_h);
        }
    }
}

/* text with a soft drop shadow, centred on x when centre is set */
static void draw_label(const char* s, int x, int y, int px, int fb_h, u32 rgb, int centre) {
    int sh = px / 2 > 1 ? px / 2 : 1;
    if (centre) x -= text_width(s, px) / 2;
    set_color(0x2A4A66);
    draw_text_at(s, x + sh, y + sh, px, fb_h);
    set_color(rgb);
    draw_text_at(s, x, y, px, fb_h);
}

/* Rectangle with its corners cut by r pixels: reads as rounded at this size */
static void fill_round(int x, int y, int w, int h, int r, int fb_h) {
    fill_rect(x + r, y, w - 2 * r, h, fb_h);
    fill_rect(x, y + r, w, h - 2 * r, fb_h);
    if (r > 1) {
        fill_rect(x + r / 2, y + r / 2, w - r, h - r, fb_h);
    }
}

/* The logo (switch/art/loading_logo.jpg, embedded at build time) as a texture on a framebuffer,
 * so it can be scaled onto the window with glBlitFramebuffer: no shaders needed this early. */
#include "switch_logo.h"
#include <turbojpeg.h>
static GLuint s_logo_tex, s_logo_fbo;
static int s_logo_w, s_logo_h, s_logo_state; /* 0 not tried, 1 ok, -1 failed */

static void logo_load(void) {
    s_logo_state = -1;
    tjhandle tj = tjInitDecompress();
    if (!tj) return;
    int w = 0, h = 0, sub = 0, cs = 0;
    if (tjDecompressHeader3(tj, g_switch_logo_jpg, sizeof(g_switch_logo_jpg), &w, &h, &sub, &cs) == 0 &&
        w > 0 && h > 0) {
        unsigned char* rgba = (unsigned char*)malloc((size_t)w * h * 4);
        if (rgba && tjDecompress2(tj, g_switch_logo_jpg, sizeof(g_switch_logo_jpg), rgba, w, 0, h,
                                  TJPF_RGBA, TJFLAG_ACCURATEDCT) == 0) {
            glGenTextures(1, &s_logo_tex);
            glBindTexture(GL_TEXTURE_2D, s_logo_tex);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glBindTexture(GL_TEXTURE_2D, 0);
            glGenFramebuffers(1, &s_logo_fbo);
            glBindFramebuffer(GL_FRAMEBUFFER, s_logo_fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_logo_tex, 0);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
                s_logo_w = w;
                s_logo_h = h;
                s_logo_state = 1;
            }
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
        }
        free(rgba);
    }
    tjDestroy(tj);
    printf("[AC/Switch] loading logo %dx%d %s\n", w, h, s_logo_state == 1 ? "ok" : "FAILED");
}

/* After the loading screen: the logo is not needed again */
static void logo_free(void) {
    if (s_logo_fbo) glDeleteFramebuffers(1, &s_logo_fbo);
    if (s_logo_tex) glDeleteTextures(1, &s_logo_tex);
    s_logo_fbo = s_logo_tex = 0;
}

/* Draw the logo into the window rectangle (x, y, size) with y from the top */
static void logo_draw(int x, int y, int size, int fb_h) {
    if (s_logo_state == 0) logo_load();
    if (s_logo_state != 1) return;
    glDisable(GL_SCISSOR_TEST); /* the blit obeys the scissor */
    glBindFramebuffer(GL_READ_FRAMEBUFFER, s_logo_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    /* image row 0 is the top: flip by giving the destination top-to-bottom */
    glBlitFramebuffer(0, 0, s_logo_w, s_logo_h, x, fb_h - y, x + size, fb_h - y - size,
                      GL_COLOR_BUFFER_BIT, GL_LINEAR);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glEnable(GL_SCISSOR_TEST);
}

static void draw_backdrop(int w, int h);
static void draw_logo_card(int lx, int ly, int size, int unit, int h);

void ac_switch_loading(const char* step, float progress) {
    extern SDL_Window* g_pc_window;
    int w = 0, h = 0;
    if (!g_pc_window) return;
    /* Applet messages: start-up runs for a while before the game loop's first SDL_PollEvent, and
     * without this a HOME press during loading was never acknowledged, so the app kept compiling and
     * presenting (GPU clocked down by the loading boost) while the HOME menu took over the screen;
     * that ended in a console reboot. SDL's pump runs appletMainLoop, which parks this thread while
     * the app is out of focus and resumes it on return. */
    SDL_PumpEvents();
    glBindFramebuffer(GL_FRAMEBUFFER, 0); /* straight to the window (the game's target comes later) */
    SDL_GL_GetDrawableSize(g_pc_window, &w, &h);
    if (w <= 0 || h <= 0) return;
    if (progress < 0.0f) progress = 0.0f;
    if (progress > 1.0f) progress = 1.0f;
    printf("[AC/Switch] %6.1f s  %3d%%  %s\n", (double)armTicksToNs(armGetSystemTick() - s_boot_tick) / 1e9,
           (int)(progress * 100.0f + 0.5f), step);

    const int unit = h / 180 > 1 ? h / 180 : 1;        /* 4 px at 720p */
    const int size = h * 56 / 100;
    draw_backdrop(w, h);
    draw_logo_card((w - size) / 2, h * 5 / 100, size, unit, h);

    /* Progress bar: wooden frame, dark groove, the logo's yellow as the fill */
    const int bw = w * 44 / 100, bh = 5 * unit, bx = (w - bw) / 2, by = h * 66 / 100;
    set_color(0x5A3A18);
    fill_round(bx - 2 * unit, by - 2 * unit, bw + 4 * unit, bh + 4 * unit, 2 * unit, h);
    set_color(0x8C5E2C);
    fill_round(bx - unit, by - unit, bw + 2 * unit, bh + 2 * unit, unit, h);
    set_color(0x3B2614);
    fill_rect(bx, by, bw, bh, h);
    if (progress > 0.0f) {
        int fw = (int)(bw * progress);
        set_color(0xF2C230);
        fill_rect(bx, by, fw, bh, h);
        set_color(0xFFE27A); /* highlight on the upper edge */
        fill_rect(bx, by, fw, bh / 3 > 1 ? bh / 3 : 1, h);
    }

    /* Step, first-start note */
    const int tpx = h / 180 > 2 ? h / 180 : 2;          /* 4 px at 720p */
    draw_label(step, w / 2, by + bh + 5 * unit, tpx, h, 0xFFFFFF, 1);
    if (s_first_run)
        draw_label("FIRST START CAN TAKE A FEW MINUTES", w / 2, by + bh + 5 * unit + 12 * tpx, tpx, h, 0xFFF3C4, 1);

    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    SDL_GL_SwapWindow(g_pc_window);
    ac_switch_log_flush(); /* the loading screen is a pause anyway; a crash here keeps the log */
}

/* Sky gradient, grass strip and version: the backdrop of the loading and error screens.
 * Leaves the window bound with the scissor test on. */
static void draw_backdrop(int w, int h) {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, w, h);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_SCISSOR_TEST);

    /* Sky: a vertical gradient from the logo's blue to a pale horizon, in 2-px-ish bands */
    const int grass_y = h * 86 / 100;
    const int bands = 96;
    for (int i = 0; i < bands; i++) {
        int y0 = grass_y * i / bands, y1 = grass_y * (i + 1) / bands;
        float t = (float)i / (float)(bands - 1);
        glClearColor((70.0f + 135.0f * t) / 255.0f, (160.0f + 78.0f * t) / 255.0f, (232.0f + 21.0f * t) / 255.0f, 1.0f);
        fill_rect(0, y0, w, y1 - y0, h);
    }
    /* Grass along the bottom, a darker lip on top, a few lighter tufts */
    set_color(0x4E9A33);
    fill_rect(0, grass_y, w, h - grass_y, h);
    set_color(0x6CBF45);
    fill_rect(0, grass_y + h / 90, w, h - grass_y, h);
    set_color(0x86D35A);
    for (int x = w / 40; x < w; x += w / 9) {
        fill_rect(x, grass_y + h / 30, w / 60, h / 120, h);
        fill_rect(x + w / 18, grass_y + h / 16, w / 70, h / 140, h);
    }

    /* Version in the corner, on the grass */
    {
        const int unit = h / 180 > 1 ? h / 180 : 1;
        const int tpx = h / 180 > 2 ? h / 180 : 2;
        const char* ver = "V" AC_APP_VERSION;
        int vpx = tpx * 3 / 4 > 1 ? tpx * 3 / 4 : 2;
        draw_label(ver, w - text_width(ver, vpx) - 6 * unit, h - 7 * vpx - 4 * unit, vpx, h, 0xFFFFFF, 0);
    }
}

/* The logo on a white card with a drop shadow, top-left at (lx, ly) */
static void draw_logo_card(int lx, int ly, int size, int unit, int h) {
    set_color(0x3A7FB8);
    fill_round(lx + unit, ly + 2 * unit, size + 4 * unit, size + 4 * unit, 3 * unit, h);
    set_color(0xFFFFFF);
    fill_round(lx - 2 * unit, ly - 2 * unit, size + 4 * unit, size + 4 * unit, 3 * unit, h);
    logo_draw(lx, ly, size, h);
}

/* A problem the player has to fix before the game can start: the backdrop, a smaller logo, a
 * cream panel with the title and lines, "PRESS + TO EXIT". Waits for +, A or B (or a close
 * request), then exits back to the Homebrew Menu. */
static void ac_switch_fatal_screen(const char* title, const char* const* lines) {
    extern SDL_Window* g_pc_window;
    printf("[AC/Switch] cannot start: %s\n", title);
    for (int i = 0; lines[i]; i++) printf("[AC/Switch]   %s\n", lines[i]);
    ac_switch_log_flush();

    PadState pad;
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad);
    int n = 0;
    while (lines[n]) n++;

    while (appletMainLoop()) {
        int w = 0, h = 0;
        SDL_GL_GetDrawableSize(g_pc_window, &w, &h);
        if (w > 0 && h > 0) {
            const int unit = h / 180 > 1 ? h / 180 : 1;
            const int size = h * 34 / 100;
            draw_backdrop(w, h);
            draw_logo_card((w - size) / 2, h * 4 / 100, size, unit, h);

            /* text size: 4 px per font pixel at 720p, smaller if the longest line would not fit
             * inside the panel (at most 88% of the screen, with a margin on each side) */
            int tpx = h / 180 > 2 ? h / 180 : 2;
            int longest = (int)strlen(title);
            for (int i = 0; i < n; i++)
                if ((int)strlen(lines[i]) > longest) longest = (int)strlen(lines[i]);
            while (tpx > 1 && longest * 6 * tpx + 12 * tpx > w * 88 / 100) tpx--;

            /* panel: wooden edge, cream inside, sized to the text */
            const int pw = longest * 6 * tpx + 12 * tpx, ph = (n + 4) * 11 * tpx;
            const int px = (w - pw) / 2, py = h * 44 / 100;
            set_color(0x5A3A18);
            fill_round(px - 2 * unit, py - 2 * unit, pw + 4 * unit, ph + 4 * unit, 3 * unit, h);
            set_color(0xFFF6DC);
            fill_round(px, py, pw, ph, 2 * unit, h);
            int y = py + 5 * tpx;
            set_color(0xB0402E);
            draw_text_at(title, w / 2 - text_width(title, tpx) / 2, y, tpx, h);
            y += 14 * tpx;
            set_color(0x4A3418);
            for (int i = 0; i < n; i++, y += 11 * tpx)
                draw_text_at(lines[i], w / 2 - text_width(lines[i], tpx) / 2, y, tpx, h);
            draw_label("PRESS + TO EXIT", w / 2, py + ph + 6 * unit, tpx, h, 0xFFFFFF, 1);

            glDisable(GL_SCISSOR_TEST);
            SDL_GL_SwapWindow(g_pc_window);
        }
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & (HidNpadButton_Plus | HidNpadButton_A | HidNpadButton_B)) break;
    }
    logo_free();
    SDL_Quit();
    exit(0);
}

/* Before anything slow (shader compiles, disc reads): is the app able to run at all?
 * 1. Launched as an application (title takeover, hold R on a game), not from the Album: a
 *    library applet gets a fraction of the memory and the game would crash part-way in.
 * 2. A disc image is there, it is a GameCube disc, and it is Animal Crossing (USA), GAFE01.
 * Either problem shows ac_switch_fatal_screen and exits; otherwise returns. */
/* pc_disc.c (its header pulls in the game's types.h, which clashes with libnx's) */
extern int pc_disc_init(void);
extern int pc_disc_status(void);
extern void pc_disc_game_id(char id[7], int* revision);
#define PC_DISC_NOT_FOUND 1

/* A disc image in a format the reader can't use: Dolphin's compressed RVZ/WIA/GCZ, or NKit
 * (rebuilt and shrunk, so it serves wrong data at the original offsets even though it ends in .iso).
 * Returns the format's name, or NULL. */
static const char* unsupported_disc_format(void) {
    static const struct { const char* ext; const char* name; } fmts[] = {
        { ".nkit.iso", "NKIT" }, { ".nkit.gcz", "NKIT" }, { ".rvz", "RVZ" }, { ".wia", "WIA" }, { ".gcz", "GCZ" },
    };
    DIR* d = opendir(".");
    if (!d) return NULL;
    const char* found = NULL;
    struct dirent* e;
    while (!found && (e = readdir(d)) != NULL) {
        size_t n = strlen(e->d_name);
        for (unsigned i = 0; i < sizeof(fmts) / sizeof(fmts[0]) && !found; i++) {
            size_t m = strlen(fmts[i].ext);
            if (n > m && strcasecmp(e->d_name + n - m, fmts[i].ext) == 0) found = fmts[i].name;
        }
    }
    closedir(d);
    return found;
}

static void unsupported_disc_screen(const char* fmt) {
    static char first[64];
    snprintf(first, sizeof(first), "%s FILES CAN NOT BE READ.", fmt);
    const char* const lines[] = {
        first,
        "CONVERT IT TO .ISO IN DOLPHIN (CONVERT FILE)",
        "AND COPY IT INTO THE FOLDER OF THE .NRO:",
        app_dir_display(),
        NULL };
    ac_switch_fatal_screen("UNSUPPORTED GAME FILE FORMAT", lines);
}

void ac_switch_preflight(void) {
    AppletType at = appletGetAppletType();
    printf("[AC/Switch] applet type %d\n", (int)at);
    if (at != AppletType_Application && at != AppletType_SystemApplication) {
        static const char* const lines[] = {
            "THE ALBUM GIVES TOO LITTLE MEMORY.",
            "HOLD R WHILE STARTING ANY GAME, THEN",
            "OPEN ANIMAL CROSSING GCNX.",
            NULL };
        ac_switch_fatal_screen("PLEASE START VIA TITLE TAKEOVER", lines);
    }

    {
        /* an NKit image ends in .iso and would be opened: check the folder first */
        const char* bad = unsupported_disc_format();
        if (bad && strcmp(bad, "NKIT") == 0) unsupported_disc_screen(bad);
    }
    if (!pc_disc_init()) {
        const char* bad = unsupported_disc_format();
        if (bad) unsupported_disc_screen(bad);
        if (pc_disc_status() == PC_DISC_NOT_FOUND) {
            const char* const lines[] = {
                "COPY THE ANIMAL CROSSING GAME FILE",
                "(.ISO, .GCM OR .CISO) INTO THE FOLDER:",
                "",
                app_dir_display(),
                NULL };
            ac_switch_fatal_screen("GAME FILE NOT FOUND", lines);
        } else {
            const char* const lines[] = {
                "THE GAME FILE IS NOT A GAMECUBE DISC",
                "IMAGE, OR IT IS INCOMPLETE. COPY IT AGAIN",
                "INTO THE FOLDER:",
                app_dir_display(),
                NULL };
            ac_switch_fatal_screen("GAME FILE CAN NOT BE READ", lines);
        }
    }

    char id[7];
    int rev = 0;
    pc_disc_game_id(id, &rev);
    printf("[AC/Switch] disc image: game ID %s, revision %d\n", id, rev);
    {
        /* NKit renamed to plain .iso: its header carries "NKIT" at 0x200 */
        extern int pc_disc_read(unsigned int offset, void* dest, unsigned int size);
        char magic[4] = { 0 };
        if (pc_disc_read(0x200, magic, 4) && memcmp(magic, "NKIT", 4) == 0) unsupported_disc_screen("NKIT");
    }
    if (strcmp(id, "GAFE01") != 0) {
        static char found[48];
        snprintf(found, sizeof(found), "THE GAME FILE IS GAME ID %s.", id);
        for (char* c = found; *c; c++) *c = (char)toupper((unsigned char)*c);
        const char* const lines[] = {
            found,
            "THIS NEEDS ANIMAL CROSSING (USA), GAFE01.",
            NULL };
        ac_switch_fatal_screen("WRONG GAME FILE", lines);
    }
}

/* --- GPU clock: the console's official handheld performance configuration ------------------- *
 * Homebrew runs handheld at the system default 0x00020003 (CPU 1020, GPU 307.2, EMC 1331.2 MHz).
 * Retail games may ask apm for 0x92220008 (CPU 1020, GPU 460.8, EMC 1331.2): +50% GPU, stock CPU,
 * no overclock. Docked keeps its own default (GPU 768). apm switches configurations itself on
 * dock/undock. Title mode only (apm is not available to applets). Restored at exit. Same approach
 * and ids as SwitchWaker (centollOS), from switchbrew "PTM services: PerformanceConfiguration". */
static int s_apm_changed;
static u32 s_apm_saved = 0x00020003;

static void restore_gpu_profile(void) {
    if (s_apm_changed) apmSetPerformanceConfiguration(ApmPerformanceMode_Normal, s_apm_saved);
}

static void set_gpu_profile(void) {
    static const u32 chain[] = { 0x92220008 /* GPU 460.8 */, 0x00020004 /* GPU 384 */ };
    AppletType t = appletGetAppletType();
    if (t != AppletType_Application && t != AppletType_SystemApplication) {
        printf("[AC/Switch] gpu profile skipped: applet mode (use title takeover for full speed)\n");
        return;
    }
    if (R_FAILED(apmInitialize())) return;
    if (R_FAILED(apmGetPerformanceConfiguration(ApmPerformanceMode_Normal, &s_apm_saved))) s_apm_saved = 0x00020003;
    for (unsigned i = 0; i < sizeof(chain) / sizeof(chain[0]); i++) {
        Result rc = apmSetPerformanceConfiguration(ApmPerformanceMode_Normal, chain[i]);
        printf("[AC/Switch] gpu profile: handheld configuration 0x%08x (was 0x%08x): rc 0x%x\n",
               (unsigned)chain[i], (unsigned)s_apm_saved, (unsigned)rc);
        if (R_SUCCEEDED(rc)) {
            s_apm_changed = 1;
            atexit(restore_gpu_profile);
            return;
        }
    }
}

/* After sleep or a dock change: put the handheld configuration back if the system reset it */
static void reapply_gpu_profile(void) {
    static const u32 ours = 0x92220008;
    u32 now = 0;
    if (!s_apm_changed || R_FAILED(apmGetPerformanceConfiguration(ApmPerformanceMode_Normal, &now))) return;
    if (now != ours) {
        Result rc = apmSetPerformanceConfiguration(ApmPerformanceMode_Normal, ours);
        printf("[AC/Switch] gpu profile was 0x%08x after the mode change, set again: rc 0x%x\n",
               (unsigned)now, (unsigned)rc);
    }
}

static u32 read_clock_mhz(PcvModuleId id) {
    static int inited;
    ClkrstSession s;
    u32 hz = 0;
    if (!inited) inited = hosversionAtLeast(8, 0, 0) && R_SUCCEEDED(clkrstInitialize()) ? 1 : -1;
    if (inited != 1 || R_FAILED(clkrstOpenSession(&s, id, 3))) return 0;
    clkrstGetClockRate(&s, &hz);
    clkrstCloseSession(&s);
    return hz / 1000000;
}

/* Mesa's shader cache (switch/mesa): state, and how many programs were compiled vs. loaded */
static void log_mesa_cache(const char* when) {
#ifdef AC_SWITCH_MESA_CACHE
    uint64_t s[MESA_SWITCH_STAT_COUNT] = { 0 };
    mesa_switch_get_stats(s, MESA_SWITCH_STAT_COUNT);
    printf("[AC/Switch] Mesa shader cache %s: %s\n", when, mesa_switch_shader_cache_status());
    printf("[AC/Switch]   links %llu (%llu from cache, %.0f ms), GLSL compiles %llu (%llu skipped), "
           "nvc0 codegen %llu (%llu cache hits, %.0f ms), cache writes %llu\n",
           (unsigned long long)s[MESA_SWITCH_LINKS], (unsigned long long)s[MESA_SWITCH_LINKS_FROM_CACHE],
           s[MESA_SWITCH_LINK_NS] / 1e6, (unsigned long long)s[MESA_SWITCH_GLSL_COMPILES],
           (unsigned long long)s[MESA_SWITCH_GLSL_COMPILES_SKIPPED],
           (unsigned long long)s[MESA_SWITCH_NVC0_TRANSLATES], (unsigned long long)s[MESA_SWITCH_NVC0_CACHE_HITS],
           s[MESA_SWITCH_NVC0_TRANSLATE_NS] / 1e6, (unsigned long long)s[MESA_SWITCH_CACHE_PUTS]);
    const char* m = mesa_switch_shader_cache_maintenance();
    if (m && m[0]) printf("[AC/Switch]   %s\n", m);
#else
    (void)when;
#endif
}

static void log_clocks(const char* when) {
    printf("[AC/Switch] clocks %s: CPU %u MHz, GPU %u MHz, memory %u MHz, %s\n", when,
           read_clock_mhz(PcvModuleId_CpuBus), read_clock_mhz(PcvModuleId_GPU), read_clock_mhz(PcvModuleId_EMC),
           appletGetOperationMode() == AppletOperationMode_Console ? "docked" : "handheld");
}

/* --- frame-time diagnostics ------------------------------------------ *
 * 0 draw_pending at frame begin, 1 glClear at frame begin, 2 (unused), 3 present (blit + swap).
 * Every AC_SAMPLE_EVERY-th frame each draw is GPU-timed (below), read back a few frames later
 * without waiting: the sum drives dynamic resolution, the split by shader feeds the report. */
#define AC_STAT_COUNT 4
#define AC_SAMPLE_EVERY 300 /* one timed frame per report: the queries stall the GPU */
#define AC_REPORT_EVERY 300
static double s_stat_ms[AC_STAT_COUNT], s_stat_max[AC_STAT_COUNT];
static unsigned s_frames;
unsigned g_ac_switch_tex_creates; /* pc_gx_texture.c */
static unsigned s_frame_tex_start;
#define AC_LOAD_BURST_TEXTURES 8

/* pc_gx_tev.c: may a new shader variant be compiled right now (~0.5 s)? Yes during start-up and
 * while the game is loading a scene (a burst of new textures this frame), when a pause is
 * happening anyway; otherwise the variant is deferred and drawn with the uber program. */
int ac_switch_compile_ok_now(void) {
    return s_frames < 2 || g_ac_switch_tex_creates - s_frame_tex_start >= AC_LOAD_BURST_TEXTURES;
}

void ac_switch_stat(int id, Uint64 start) {
    double ms = (double)(SDL_GetPerformanceCounter() - start) * 1000.0 / (double)SDL_GetPerformanceFrequency();
    s_stat_ms[id] += ms;
    if (ms > s_stat_max[id]) s_stat_max[id] = ms;
}

/* True during the frame being sampled (the one ac_switch_frame will close next) */
/* Off: on nouveau each per-draw query serialises the GPU, and the numbers turned out to be noise
 * (one variant read 0.15 ms and 5 ms in different samples). Set AC_GPU_DRAW_TIMING to 1 to rank
 * variants when hunting a GPU hog; never trust them as absolute costs. */
#define AC_GPU_DRAW_TIMING 0
int ac_switch_sample_frame(void) {
    return AC_GPU_DRAW_TIMING && s_frames > 0 && (s_frames + 1) % AC_SAMPLE_EVERY == 0;
}

/* --- GPU time per draw (sampled frames) -------------------------------------------------------- *
 * GL_TIME_ELAPSED around each draw of a sampled frame, in one of AC_GPU_SLOTS query sets that are
 * read once the GPU has reached them (no waiting). The sum over a frame's draws is its GPU work
 * without idle gaps (a whole-frame query also counted the GPU waiting for the CPU when the frame
 * rate is capped, which read ~33 ms at 30 fps whatever the load). switch-mesa's GPU timer counts
 * Tegra's 19.2 MHz PTIMER as if it ran at 31.25 MHz: real time = raw * 1.6276 (SwitchWaker found
 * this, matching Linux nvgpu's scaling). */
#define AC_GPU_MAX_DRAWS 512
#define AC_GPU_SLOTS 3
#define AC_GPU_MAX_IDS 260
#define AC_GL_TIME_ELAPSED 0x88BF
typedef struct {
    GLuint q[AC_GPU_MAX_DRAWS];
    short id[AC_GPU_MAX_DRAWS];
    int verts[AC_GPU_MAX_DRAWS];
    unsigned info[AC_GPU_MAX_DRAWS]; /* tex0 w<<20 | h<<8 | blend */
    int n, pending;
} GpuSlot;
static GpuSlot s_gpu_slot[AC_GPU_SLOTS];
static int s_gpu_cur;
static int s_gpu_timer = -1; /* -1 unknown, 0 unsupported, 1 ok */
static int s_gpu_open;
static double s_gpu_id_ms[AC_GPU_MAX_IDS];
static unsigned s_gpu_id_draws[AC_GPU_MAX_IDS], s_gpu_id_verts[AC_GPU_MAX_IDS];
static double s_gpu_max_draw_ms;
static int s_gpu_max_draw_id, s_gpu_max_draw_verts;
static unsigned s_gpu_max_draw_info;
static unsigned s_gpu_samples;
static double s_rt_gpu_ms_sum; /* frame sums for dynamic resolution */
static int s_rt_gpu_n;

static void gpu_timer_init(void) {
    if (s_gpu_timer >= 0) return;
    const char* ext = (const char*)glGetString(GL_EXTENSIONS);
    s_gpu_timer = ext && strstr(ext, "GL_EXT_disjoint_timer_query") ? 1 : 0;
    if (s_gpu_timer)
        for (int i = 0; i < AC_GPU_SLOTS; i++) glGenQueries(AC_GPU_MAX_DRAWS, s_gpu_slot[i].q);
    printf("[AC/Switch] GPU timer queries %s\n", s_gpu_timer ? "available" : "unavailable");
}

void ac_switch_gpu_draw_begin(void) {
    if (!ac_switch_sample_frame()) return;
    gpu_timer_init();
    GpuSlot* s = &s_gpu_slot[s_gpu_cur];
    if (s_gpu_timer != 1 || s->pending || s->n >= AC_GPU_MAX_DRAWS) return;
    glBeginQuery(AC_GL_TIME_ELAPSED, s->q[s->n]);
    s_gpu_open = 1;
}

void ac_switch_gpu_draw_end(int variant_id, int verts, int tex_w, int tex_h, int blend) {
    if (!s_gpu_open) return;
    GpuSlot* s = &s_gpu_slot[s_gpu_cur];
    glEndQuery(AC_GL_TIME_ELAPSED);
    s_gpu_open = 0;
    s->id[s->n] = (short)(variant_id + 1); /* -1 = uber shader -> 0 */
    s->verts[s->n] = verts;
    s->info[s->n] = ((unsigned)(tex_w & 0xFFF) << 20) | ((unsigned)(tex_h & 0xFFF) << 8) | (blend & 0xFF);
    s->n++;
}

/* End of a sampled frame: its query set waits for the GPU; the next sampled frame uses another */
static void gpu_close_frame(void) {
    GpuSlot* s = &s_gpu_slot[s_gpu_cur];
    if (s->n) {
        s->pending = 1;
        s_gpu_cur = (s_gpu_cur + 1) % AC_GPU_SLOTS;
    }
}

static void gpu_collect(void) {
    for (int k = 0; k < AC_GPU_SLOTS; k++) {
        GpuSlot* s = &s_gpu_slot[k];
        GLuint avail = 0;
        if (!s->pending) continue;
        glGetQueryObjectuiv(s->q[s->n - 1], GL_QUERY_RESULT_AVAILABLE, &avail); /* in order: last = all */
        if (!avail) continue;
        double frame_ms = 0;
        for (int i = 0; i < s->n; i++) {
            GLuint ns = 0;
            glGetQueryObjectuiv(s->q[i], GL_QUERY_RESULT, &ns);
            double ms = ns * 1.6276 / 1e6;
            int id = s->id[i] < AC_GPU_MAX_IDS ? s->id[i] : AC_GPU_MAX_IDS - 1;
            frame_ms += ms;
            s_gpu_id_ms[id] += ms;
            s_gpu_id_draws[id]++;
            s_gpu_id_verts[id] += s->verts[i];
            if (ms > s_gpu_max_draw_ms) {
                s_gpu_max_draw_ms = ms;
                s_gpu_max_draw_id = id - 1;
                s_gpu_max_draw_verts = s->verts[i];
                s_gpu_max_draw_info = s->info[i];
            }
        }
        s_gpu_samples++;
        s_rt_gpu_ms_sum += frame_ms;
        s_rt_gpu_n++;
        s->n = 0;
        s->pending = 0;
    }
}

static void gpu_report(void) {
    extern void pc_gx_tev_describe(int id, char* buf, int cap);
    double total = 0;
    int order[8], n = 0;
    if (!s_gpu_samples) return;
    for (int i = 0; i < AC_GPU_MAX_IDS; i++) total += s_gpu_id_ms[i];
    printf("[AC/Switch] GPU draws per frame: %.2f ms (real time, %u sampled frames); top shader variants:\n",
           total / s_gpu_samples, s_gpu_samples);
    for (n = 0; n < 8; n++) { /* 8 largest */
        int best = -1;
        for (int i = 0; i < AC_GPU_MAX_IDS; i++) {
            int used = 0;
            for (int j = 0; j < n; j++) used |= order[j] == i;
            if (!used && s_gpu_id_draws[i] && (best < 0 || s_gpu_id_ms[i] > s_gpu_id_ms[best])) best = i;
        }
        if (best < 0) break;
        order[n] = best;
        char desc[160];
        pc_gx_tev_describe(best - 1, desc, sizeof(desc));
        printf("[AC/Switch]   %6.2f ms  %5.1f draws  %6.0f verts  v%-3d %s\n", s_gpu_id_ms[best] / s_gpu_samples,
               (double)s_gpu_id_draws[best] / s_gpu_samples, (double)s_gpu_id_verts[best] / s_gpu_samples, best - 1,
               desc);
    }
    printf("[AC/Switch]   slowest single draw: %.2f ms, %d verts, v%d, texture 0 %ux%u, blend %u\n",
           s_gpu_max_draw_ms, s_gpu_max_draw_verts, s_gpu_max_draw_id, s_gpu_max_draw_info >> 20,
           (s_gpu_max_draw_info >> 8) & 0xFFF, s_gpu_max_draw_info & 0xFF);
    memset(s_gpu_id_ms, 0, sizeof(s_gpu_id_ms));
    memset(s_gpu_id_draws, 0, sizeof(s_gpu_id_draws));
    memset(s_gpu_id_verts, 0, sizeof(s_gpu_id_verts));
    s_gpu_max_draw_ms = 0;
    s_gpu_samples = 0;
}

/* --- offscreen render target + dynamic resolution ---------------------------------------------- *
 * The game draws into an FBO (allocated once at 1920x1080, the largest drawable) using only its
 * bottom-left W x H, then rt_present stretches that to the screen with one glBlitFramebuffer.
 * g_pc_window_w/h (the port's viewport/scissor/EFB-copy size) is the render size, so nothing else
 * needs to know. H is chosen per frame (switch_resolution = the maximum; switch_dynamic_res = 1)
 * from the GPU's draw time (sampled frames, above) against the switch_fps budget: over it, one step
 * down; 3 windows of 20 frames in a row with room for the next step, one step up. */
/* 480 = the GameCube's own height, as 854x480 widescreen (16:9 always: the width follows the screen) */
/* 456 and 432 (810x456, 768x432) only for the heaviest scenes: a slightly softer picture beats dropped frames */
static const int s_rt_steps[] = { 1080, 900, 720, 672, 624, 576, 540, 504, 480, 456, 432 };
#define AC_RT_STEPS ((int)(sizeof(s_rt_steps) / sizeof(s_rt_steps[0])))
#define AC_RT_MIN_H 432
static GLuint s_rt_fbo, s_rt_color, s_rt_depth;
static int s_rt_state = -1; /* -1 not made, 0 failed (draw to the window), 1 ok */
static int s_rt_full_w = 1280, s_rt_full_h = 720, s_rt_h = 720;
static int s_rt_step;
static u64 s_rt_present_tick, s_rt_wait_ticks;
static int rt_width(int h) {
    return ((h * s_rt_full_w + s_rt_full_h / 2) / s_rt_full_h + 1) & ~1;
}

void ac_switch_rt_size(int* w, int* h) {
    extern SDL_Window* g_pc_window;
    int fw = 0, fh = 0;
    if (g_pc_window) SDL_GL_GetDrawableSize(g_pc_window, &fw, &fh);
    if (fw > 0 && fh > 0) {
        s_rt_full_w = fw;
        s_rt_full_h = fh;
    }
    if (s_rt_state == 1) {
        if (s_rt_h > s_rt_full_h) s_rt_h = s_rt_full_h;
        *w = rt_width(s_rt_h);
        *h = s_rt_h;
    } else {
        *w = s_rt_full_w;
        *h = s_rt_full_h;
    }
}

static void rt_create(void) {
    extern int g_pc_switch_resolution;
    gpu_timer_init();
    glGenFramebuffers(1, &s_rt_fbo);
    glGenRenderbuffers(1, &s_rt_color);
    glGenRenderbuffers(1, &s_rt_depth);
    glBindRenderbuffer(GL_RENDERBUFFER, s_rt_color);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, 1920, 1080);
    glBindRenderbuffer(GL_RENDERBUFFER, s_rt_depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, 1920, 1080);
    glBindFramebuffer(GL_FRAMEBUFFER, s_rt_fbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, s_rt_color);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, s_rt_depth);
    s_rt_state = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE ? 1 : 0;
    if (!s_rt_state) glBindFramebuffer(GL_FRAMEBUFFER, 0);
    /* start at the largest step not above the setting */
    for (s_rt_step = 0; s_rt_step < AC_RT_STEPS - 1 && s_rt_steps[s_rt_step] > g_pc_switch_resolution; s_rt_step++) {}
    /* with dynamic resolution, start at 540 and earn the way up (starting at 720 cost the first
     * seconds at ~20 fps while it stepped down) */
    while (g_pc_switch_dynres && s_rt_step < AC_RT_STEPS - 1 && s_rt_steps[s_rt_step] > 540) s_rt_step++;
    s_rt_h = s_rt_steps[s_rt_step];
    printf("[AC/Switch] offscreen target %s; render height %d (max %d), dynamic resolution %s\n",
           s_rt_state ? "ok" : "FAILED (drawing to the window)", s_rt_h, g_pc_switch_resolution,
           g_pc_switch_dynres ? "on" : "off");
}

/* Dynamic resolution from real frame times (GPU timer queries serialise the GPU on this driver,
 * so they can't run every frame, and a vsync-capped frame time hides how much room is left). Every
 * 30 frames: 2+ dropped frames while the CPU part of the frame fit (the GPU was the limit) -> one
 * step down, and the step just left waits 20 s (doubling per failure) before another try; 10 s
 * without a dropped frame -> one step up (a probe). Frames over 100 ms (loads) are left out. */
static u64 s_rt_cpu_ticks; /* last frame: from the previous swap to this present (all CPU work) */

static int s_rt_reset; /* set on a mode change: rt_dynres forgets its history */
static void rt_dynres(void) {
    extern int g_pc_switch_resolution, g_pc_switch_fps;
    static u64 last_tick, win_ticks, win_cpu, retry_at[AC_RT_STEPS], backoff_ns[AC_RT_STEPS];
    static int win_n, win_missed, clean_windows;
    if (s_rt_reset) {
        /* docked/undocked or back from sleep: the GPU's speed changed (768 vs 460 MHz), so the
         * old failures say nothing; start over and allow a step up after 2 s instead of 10 */
        s_rt_reset = 0;
        memset(retry_at, 0, sizeof(retry_at));
        memset(backoff_ns, 0, sizeof(backoff_ns));
        win_ticks = win_cpu = 0;
        win_n = win_missed = 0;
        clean_windows = g_pc_switch_fps >= 60 ? 16 : 6;
        last_tick = 0;
    }
    {
        /* Video settings can change in the − menu while playing: never above the maximum, and with
         * dynamic resolution off, sit at it */
        int max_step = 0;
        while (max_step < AC_RT_STEPS - 1 &&
               (s_rt_steps[max_step] > g_pc_switch_resolution || s_rt_steps[max_step] > s_rt_full_h))
            max_step++;
        if (s_rt_step < max_step || (!g_pc_switch_dynres && s_rt_step != max_step)) {
            printf("[AC/Switch] render height %d -> %d (settings: max %d, dynamic %s)\n", s_rt_h,
                   s_rt_steps[max_step], g_pc_switch_resolution, g_pc_switch_dynres ? "on" : "off");
            s_rt_step = max_step;
            s_rt_h = s_rt_steps[max_step];
            clean_windows = 0;
        }
    }
    u64 now = armGetSystemTick();
    u64 dt = last_tick ? now - last_tick : 0;
    last_tick = now;
    if (!g_pc_switch_dynres || !dt || armTicksToNs(dt) > 100000000ull) return;
    const double target = g_pc_switch_fps >= 60 ? 1000.0 / 60.0 : 1000.0 / 30.0;
    /* A dropped frame (shown for an extra refresh) is what the eye notices, not the average */
    if ((double)armTicksToNs(dt) / 1e6 > target * 1.4) win_missed++;
    win_ticks += dt;
    win_cpu += s_rt_cpu_ticks;
    /* a window is 30 frames, but 8 late ones already say enough: act now (after a settings change
     * to 720p that is every frame) */
    if (++win_n < 30 && win_missed < 8) return;
    double frame_ms = (double)armTicksToNs(win_ticks) / 1e6 / win_n;
    double cpu_ms = (double)armTicksToNs(win_cpu) / 1e6 / win_n;
    int missed = win_missed, n_frames = win_n;
    win_ticks = win_cpu = 0;
    win_n = win_missed = 0;
    int old_h = s_rt_h;
    const u64 now_ns = armTicksToNs(now);
    if (missed >= 2 && cpu_ms < target * 0.85) { /* dropping frames while the CPU part fit: GPU-bound */
        clean_windows = 0;
        if (s_rt_step < AC_RT_STEPS - 1 && s_rt_steps[s_rt_step + 1] >= AC_RT_MIN_H) {
            /* the step just left waits before it is tried again, twice as long after each failure
             * (20 s, 40 s, 80 s, at most 160 s): a failed try costs dropped frames */
            u64* b = &backoff_ns[s_rt_step];
            *b = *b ? (*b * 2 > 160000000000ull ? 160000000000ull : *b * 2) : 20000000000ull;
            retry_at[s_rt_step] = now_ns + *b;
            /* GPU time goes with the pixel count (height squared): jump straight to the height that
             * fits the frame time with 10% to spare, instead of one step per window (720 -> 432
             * took 8 windows, ~5 s of stutter). Always at least one step. */
            const double want_h = s_rt_h * sqrt(target * 0.9 / (frame_ms > target ? frame_ms : target));
            do {
                s_rt_step++;
            } while (s_rt_step < AC_RT_STEPS - 1 && s_rt_steps[s_rt_step] > want_h &&
                     s_rt_steps[s_rt_step + 1] >= AC_RT_MIN_H);
        }
    } else if (missed == 0) {
        clean_windows++;
        if (clean_windows == 60) backoff_ns[s_rt_step] = 0; /* 30 s clean here: it holds */
        /* step up only after 10 s without a single dropped frame */
        if (clean_windows >= (g_pc_switch_fps >= 60 ? 20 : 10) && s_rt_step > 0 &&
            s_rt_steps[s_rt_step - 1] <= g_pc_switch_resolution && s_rt_steps[s_rt_step - 1] <= s_rt_full_h &&
            now_ns >= retry_at[s_rt_step - 1]) {
            s_rt_step--;
            clean_windows = 0;
        }
    } else {
        clean_windows = 0;
    }
    s_rt_h = s_rt_steps[s_rt_step];
    if (s_rt_h != old_h)
        printf("[AC/Switch] dynres %d -> %d (frame %.1f ms, %d dropped of %d, CPU %.1f ms)\n", old_h, s_rt_h,
               frame_ms, missed, n_frames, cpu_ms);
}

void ac_switch_rt_begin_frame(void) {
    extern int g_pc_window_w, g_pc_window_h;
    if (s_rt_state < 0) rt_create();
    if (s_rt_state != 1) return;
    rt_dynres();
    glBindFramebuffer(GL_FRAMEBUFFER, s_rt_fbo);
    ac_switch_rt_size(&g_pc_window_w, &g_pc_window_h);
}

void ac_switch_rt_present(void) {
    extern int g_pc_window_w, g_pc_window_h;
    s_rt_present_tick = armGetSystemTick();
    if (s_rt_state != 1) return;
    int w = g_pc_window_w, h = g_pc_window_h;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, s_rt_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST); /* the blit obeys the scissor; begin_frame resets it anyway */
    glBlitFramebuffer(0, 0, w, h, 0, 0, s_rt_full_w, s_rt_full_h, GL_COLOR_BUFFER_BIT,
                      (w == s_rt_full_w && h == s_rt_full_h) ? GL_NEAREST : GL_LINEAR);
    glBindFramebuffer(GL_FRAMEBUFFER, s_rt_fbo);
}

/* Called once per presented frame (pc_platform_swap_buffers), after the swap. */
void ac_switch_frame(void) {
    static u64 start_tick = 0;
    int sampled = ac_switch_sample_frame();
    {
        static u64 prev_end;
        u64 end = armGetSystemTick();
        s_rt_wait_ticks = end - s_rt_present_tick; /* blit + swap */
        s_rt_cpu_ticks = prev_end ? s_rt_present_tick - prev_end : 0;
        prev_end = end;
    }
    if (s_frames == 0) {
        extern SDL_Window* g_pc_window;
        int w = 0, h = 0;
        SDL_GL_GetDrawableSize(g_pc_window, &w, &h);
        start_tick = armGetSystemTick();
        printf("[AC/Switch] first frame presented; framebuffer %dx%d, %s\n", w, h,
               appletGetOperationMode() == AppletOperationMode_Console ? "docked" : "handheld");
        /* Loading is over (shaders compiled, disc read): the FastLoad boost holds the GPU at 76.8 MHz,
         * so it ends here, before the intro, not after it. */
        appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
        logo_free(); /* loading screen done */
        printf("[AC/Switch] CPU boost off after %.1f s of start-up\n",
               (double)armTicksToNs(armGetSystemTick() - s_boot_tick) / 1e9);
        svcSleepThread(50000000ull); /* let pcv apply the configuration before reading it back */
        log_clocks("in game");
        log_mesa_cache("after start-up");
    }
    {
        /* ZL + ZR + left-stick click: log the ground around the player (m_play.c), for reports of
         * invisible obstacles. Reads the pad without reconfiguring it (SDL owns the setup). */
        extern int g_ac_switch_dump_ground;
        static PadState pad;
        static int pad_ready;
        if (!pad_ready) {
            padInitializeDefault(&pad);
            pad_ready = 1;
        }
        padUpdate(&pad);
        u64 held = padGetButtons(&pad), down = padGetButtonsDown(&pad);
        if (s_logging == 1 && (held & HidNpadButton_ZL) && (held & HidNpadButton_ZR) &&
            (down & HidNpadButton_StickL)) {
            g_ac_switch_dump_ground = 1;
            printf("[AC/Switch] ground dump requested (ZL+ZR+L3) at frame %u\n", s_frames);
        }
    }
    if (s_mode_changed) {
        s_mode_changed = 0;
        printf("[AC/Switch] mode change: now %s\n",
               appletGetOperationMode() == AppletOperationMode_Console ? "docked" : "handheld");
        reapply_gpu_profile();
        log_clocks("after mode change");
        s_rt_reset = 1;
        ac_switch_log_flush();
    }
    if (sampled) gpu_close_frame();
    gpu_collect(); /* query sets the GPU has finished, if any */
    {
        /* Shader variants first met mid-play were drawn with the uber program; compile them while
         * the game is loading (this frame decoded a burst of new textures: a scene change) */
        extern int pc_gx_tev_compile_deferred(int max);
        extern int pc_gx_tev_deferred_count(void);
        if (g_ac_switch_tex_creates - s_frame_tex_start >= AC_LOAD_BURST_TEXTURES && pc_gx_tev_deferred_count() > 0) {
            int n = pc_gx_tev_compile_deferred(3);
            printf("[AC/Switch] compiled %d deferred shader variants during a load\n", n);
        }
        s_frame_tex_start = g_ac_switch_tex_creates;
    }
    {
        /* Hitches: a frame over 250 ms is logged with what it did that frames normally don't
         * (new textures decoded/uploaded, new shader variants compiled; neither = disc/game work) */
        extern int pc_gx_tev_variant_count(void);
        static u64 last_tick;
        static unsigned last_tex;
        static int last_variants;
        u64 now = armGetSystemTick();
        int variants = pc_gx_tev_variant_count();
        double ms = last_tick ? (double)armTicksToNs(now - last_tick) / 1e6 : 0;
        if (ms > 100.0 || s_frames == 1 || g_ac_switch_tex_creates - last_tex >= AC_LOAD_BURST_TEXTURES)
            ac_switch_log_flush(); /* a pause or a load anyway: write the buffered log out now */
        {
            /* every frame that missed two refreshes (33 ms), with what it did; at most 20 per report */
            extern unsigned g_ac_switch_tex_async, g_ac_switch_draws_skipped, g_ac_switch_efb_copies;
            extern unsigned long long g_ac_switch_disc_ns;
            extern unsigned g_ac_switch_disc_bytes;
            static unsigned long long last_disc_ns;
            static unsigned last_disc_bytes;
            static unsigned logged, logged_report, last_async, last_skipped, last_efb;
            if (logged_report != s_frames / AC_REPORT_EVERY) {
                logged_report = s_frames / AC_REPORT_EVERY;
                logged = 0;
            }
            if (ms > 33.0 && s_frames > 1 && logged < 20) {
                logged++;
                printf("[AC/Switch] %s %.0f ms at frame %u: CPU %.1f ms, %u new textures (%u on the decode thread), "
                       "%d new shader variants, %u screen copies, %u draws waiting on textures, render height %d\n",
                       ms > 250.0 ? "hitch" : "slow frame", ms, s_frames,
                       (double)armTicksToNs(s_rt_cpu_ticks) / 1e6, g_ac_switch_tex_creates - last_tex,
                       g_ac_switch_tex_async - last_async, variants - last_variants,
                       g_ac_switch_efb_copies - last_efb, g_ac_switch_draws_skipped - last_skipped, s_rt_h);
                if (g_ac_switch_disc_bytes != last_disc_bytes)
                    printf("[AC/Switch]   ...of which disc reads %.1f ms (%u KB)\n",
                           (double)(g_ac_switch_disc_ns - last_disc_ns) / 1e6,
                           (g_ac_switch_disc_bytes - last_disc_bytes) / 1024);
            }
            last_disc_ns = g_ac_switch_disc_ns;
            last_disc_bytes = g_ac_switch_disc_bytes;
            last_async = g_ac_switch_tex_async;
            last_skipped = g_ac_switch_draws_skipped;
            last_efb = g_ac_switch_efb_copies;
        }
        last_tick = now;
        last_tex = g_ac_switch_tex_creates;
        last_variants = variants;
    }
    {
        /* Objects vanishing: draws per frame falling to a third of the running average and staying
         * there for half a second is logged once (per 10 s) with what might be hiding them, and the
         * log is written out at once */
        extern int pc_gx_draw_call_count, pc_emu64_frame_cull_rejected, pc_emu64_frame_cull_visible;
        extern unsigned g_ac_switch_draws_skipped, g_ac_switch_tex_rescued;
        extern int pc_gx_texture_jobs_pending(void);
        static double avg;
        static int low_run;
        static unsigned last_skip, reported_at;
        int d = pc_gx_draw_call_count;
        unsigned skipped = g_ac_switch_draws_skipped - last_skip;
        last_skip = g_ac_switch_draws_skipped;
        if (s_frames > 1200 && avg > 60.0 && d < avg * 0.35) { /* past the title and intro */
            if (++low_run == 30 && (!reported_at || s_frames - reported_at > 600)) {
                reported_at = s_frames;
                printf("[AC/Switch] DRAWS COLLAPSED at frame %u: %d draws (average %.0f), %u skipped waiting on "
                       "textures, %d texture jobs pending, %u rescued so far, culled %d / visible %d, render %d\n",
                       s_frames, d, avg, skipped, pc_gx_texture_jobs_pending(), g_ac_switch_tex_rescued,
                       pc_emu64_frame_cull_rejected, pc_emu64_frame_cull_visible, s_rt_h);
                ac_switch_log_flush();
            }
        } else {
            low_run = 0;
            avg = avg > 0.0 ? avg * 0.98 + d * 0.02 : d;
        }
    }
    s_frames++;
    if (s_frames % AC_REPORT_EVERY == 0) {
        const double n = AC_REPORT_EVERY;
        printf("[AC/Switch] frame %u avg ms: draw_pending %.2f  clear %.2f  present %.2f  | max: %.1f %.1f %.1f  "
               "| %.1f fps, render height %d\n", s_frames,
               s_stat_ms[0] / n, s_stat_ms[1] / n, s_stat_ms[3] / n, s_stat_max[0], s_stat_max[1], s_stat_max[3],
               n / ((double)armTicksToNs(armGetSystemTick() - start_tick) / 1e9), s_rt_h);
        start_tick = armGetSystemTick();
        memset(s_stat_ms, 0, sizeof(s_stat_ms));
        memset(s_stat_max, 0, sizeof(s_stat_max));
        gpu_report();
        if (s_frames % (AC_REPORT_EVERY * 4) == 0) {
            extern unsigned g_ac_switch_tex_fmt_count[7];
            const unsigned* c = g_ac_switch_tex_fmt_count;
            log_clocks("now");
            log_mesa_cache("now");
            extern unsigned g_ac_switch_tex_async, g_ac_switch_draws_skipped, g_ac_switch_efb_copies;
            printf("[AC/Switch] textures uploaded: R8 %u, RG8 %u, RGB565 %u, RGB5A1 %u, RGBA4 %u, RGBA8 %u; "
                   "%u KB smaller than all-RGBA8; %u decoded on the thread, %u draws waited; %u GPU screen copies\n",
                   c[0], c[1], c[2], c[3], c[4], c[5], c[6], g_ac_switch_tex_async, g_ac_switch_draws_skipped,
                   g_ac_switch_efb_copies);
        }
    }
}

/* --- step logging (stdout.log is unbuffered, so the last line shows where it stopped) --- */
void ac_switch_log_gl(void) {
    printf("[AC/Switch] GL_VENDOR   %s\n", (const char*)glGetString(GL_VENDOR));
    printf("[AC/Switch] GL_RENDERER %s\n", (const char*)glGetString(GL_RENDERER));
    printf("[AC/Switch] GL_VERSION  %s\n", (const char*)glGetString(GL_VERSION));
    printf("[AC/Switch] GLSL        %s\n", (const char*)glGetString(GL_SHADING_LANGUAGE_VERSION));
}

/* No on-screen touch overlay on Switch; PADRead ORs these in. */
volatile int g_android_touch_buttons = 0;
volatile int g_android_touch_stick_x = 0;
volatile int g_android_touch_stick_y = 0;
volatile int g_android_touch_cstick_x = 0;
volatile int g_android_touch_cstick_y = 0;
