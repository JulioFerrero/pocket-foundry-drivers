/* SPDX-License-Identifier: GPL-3.0-or-later
 * The EGL library SDL loads (SDL_EGL_LIBRARY) for a game MobileGlues draws on Android's own OpenGL ES driver
 * through libhybris. libhybris has no X11 window surfaces, so a window surface here is a pbuffer of the window's
 * size. At every eglSwapBuffers the GPU copies it into one of three Android hardware buffers, which the X server
 * (Termux:X11) took once over DRI3, as libhybris's Vulkan swapchain does in the app (runtime/hybris/patches/0001),
 * and shows as they are (flips them in): RGBX buffers holding X11's BGRX bytes, as its own screen's. Without them,
 * the CPU copies it with XPutImage. Everything else goes to
 * MobileGlues' EGL (MG_LIBRARY).
 * MGX11_ES_CONTEXT=1 is for a library under us that draws OpenGL only on OpenGL ES contexts and wraps only some of
 * EGL (LTW): the desktop OpenGL context SDL asks for is made an OpenGL ES 3 one, and the EGL calls the library
 * doesn't have go to libhybris's (MG_EGL_LIBRARY). */
#define _GNU_SOURCE
#include <EGL/egl.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <dlfcn.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <xcb/dri3.h>
#include <xcb/present.h>
#include <xcb/xcb.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define EXPORT __attribute__((visibility("default")))

static void *mg;
static Display *x;   /* our own connection: SDL's may be in use on another thread */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static int es_context(void)
{
    static int on = -1;
    if (on < 0) on = getenv("MGX11_ES_CONTEXT") && !strcmp(getenv("MGX11_ES_CONTEXT"), "1");
    return on;
}

static void *real(const char *name)
{
    if (!mg) {
        const char *path = getenv("MG_LIBRARY");
        mg = dlopen(path ? path : "libmobileglues.so", RTLD_NOW | RTLD_LOCAL);
        if (!mg) { fprintf(stderr, "mgx11: %s\n", dlerror()); abort(); }
        x = XOpenDisplay(NULL);
        fprintf(stderr, "mgx11: %s loaded, X display %s\n", es_context() ? path : "MobileGlues", x ? "open" : "NOT OPEN");
    }
    void *f = dlsym(mg, name);
    if (!f && es_context() && !strncmp(name, "egl", 3)) {
        static void *egl;
        const char *path = getenv("MG_EGL_LIBRARY");
        if (!egl && path) egl = dlopen(path, RTLD_NOW | RTLD_LOCAL);
        f = egl ? dlsym(egl, name) : NULL;
    }
    if (!f) {
        void *(*get)(const char *) = (void *(*)(const char *))dlsym(mg, "eglGetProcAddress");
        f = get ? get(name) : NULL;
    }
    return f;
}
#define REAL(ret, name, args) static ret (*real_##name) args; \
    if (!real_##name) *(void **)&real_##name = real(#name);

/* GL, for the copy. */
typedef void (*getiv_t)(unsigned, int *);
typedef void (*bind_t)(unsigned, unsigned);
typedef void (*read_t)(int, int, int, int, unsigned, unsigned, void *);
typedef void (*store_t)(unsigned, int);
#define GL_READ_FRAMEBUFFER 0x8CA8
#define GL_READ_FRAMEBUFFER_BINDING 0x8CAA
#define GL_PIXEL_PACK_BUFFER 0x88EB
#define GL_PIXEL_PACK_BUFFER_BINDING 0x88ED
#define GL_PACK_ALIGNMENT 0x0D05
#define GL_PACK_ROW_LENGTH 0x0D02
#define GL_RGBA 0x1908
#define GL_UNSIGNED_BYTE 0x1401

struct window_surface {
    EGLDisplay display;
    EGLConfig config;
    EGLSurface pbuffer;
    Window window;
    int width, height;
    XImage *image;
    GC gc;
    unsigned char *rgba;
    unsigned frames;
    double copy_ms, put_ms;
    /* DRI3: 0 untried, 1 in use, -1 not available. */
    int dri3;
    void *buffers[3], *images[3];
    unsigned textures[3], framebuffers[3];
    /* The frame copied out of the pbuffer, which draw_swapped draws into a buffer. */
    unsigned frame_texture, frame_framebuffer, program, vertex_array;
    uint32_t pixmaps[3];
    unsigned stride;
    /* A frame goes to the X server once the GPU has drawn it, a frame later, so the CPU and GPU overlap. */
    void *fences[3];
    int waiting;   /* the buffer drawn last frame, -1 if none */
    uint32_t serial;
    /* The X server's word on our buffers (Present's events): each buffer's last present while the X server has it, 0
     * once it gives the buffer back (IdleNotify); when each came back, to draw into the one free longest. */
    xcb_special_event_t *events;
    uint32_t event_id;
    uint32_t presented[3];
    unsigned given_back[3], given_back_count;
    unsigned outstanding;   /* presents not completed yet */
    int async;              /* presents the X server copies (see present_dri3) */
    int drain;              /* the last ones weren't: let them finish first */
    int copies_in_row;
    int stalled;            /* no buffer came back in time: the screen stopped drawing */
    unsigned flipped, copied, skipped;
    double wait_ms;
    double blit_ms, present_ms;
    double second_start;
    unsigned second_frames, fps;
    unsigned queries[8], queried;
    int query_running;
    double gpu_ms;
    unsigned gpu_frames;
    struct window_surface *next;
};
static struct window_surface *surfaces;
static void release_buffers(struct window_surface *s);
static __thread struct window_surface *current;

static struct window_surface *ours(EGLSurface surface)
{
    pthread_mutex_lock(&lock);
    struct window_surface *s = surfaces;
    while (s && (EGLSurface)s != surface) s = s->next;
    pthread_mutex_unlock(&lock);
    return s;
}
static EGLSurface backing(EGLSurface surface)
{
    struct window_surface *s = ours(surface);
    return s ? s->pbuffer : surface;
}

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static EGLSurface pbuffer(EGLDisplay display, EGLConfig config, int width, int height)
{
    REAL(EGLSurface, eglCreatePbufferSurface, (EGLDisplay, EGLConfig, const EGLint *))
    const EGLint size[] = {EGL_WIDTH, width, EGL_HEIGHT, height, EGL_NONE};
    return real_eglCreatePbufferSurface(display, config, size);
}

static void allocate(struct window_surface *s)
{
    if (s->image) XDestroyImage(s->image);   /* frees its data */
    free(s->rgba);
    s->rgba = malloc((size_t)s->width * s->height * 4);
    char *data = malloc((size_t)s->width * s->height * 4);
    Visual *visual = DefaultVisual(x, DefaultScreen(x));
    s->image = XCreateImage(x, visual, DefaultDepth(x, DefaultScreen(x)), ZPixmap, 0, data, s->width, s->height,
                            32, 0);
}

EXPORT EGLDisplay eglGetDisplay(EGLNativeDisplayType native)
{
    REAL(EGLDisplay, eglGetDisplay, (EGLNativeDisplayType))
    (void)native;
    return real_eglGetDisplay(EGL_DEFAULT_DISPLAY);
}

EXPORT const char *eglQueryString(EGLDisplay display, EGLint name)
{
    REAL(const char *, eglQueryString, (EGLDisplay, EGLint))
    /* Without a display: no client extensions and no version, so SDL takes eglGetDisplay, not the X11 platform. */
    if (display == EGL_NO_DISPLAY) return name == EGL_EXTENSIONS ? "" : NULL;
    return real_eglQueryString(display, name);
}

EXPORT EGLBoolean eglChooseConfig(EGLDisplay display, const EGLint *attributes, EGLConfig *configs, EGLint size,
                                  EGLint *count)
{
    REAL(EGLBoolean, eglChooseConfig, (EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *))
    EGLint copy[128];
    int n = 0;
    for (const EGLint *a = attributes; a && *a != EGL_NONE && n < 124; a += 2) {
        if (a[0] == EGL_SURFACE_TYPE) continue;
        copy[n++] = a[0];
        copy[n++] = a[1];
        if (es_context() && (a[0] == EGL_RENDERABLE_TYPE || a[0] == EGL_CONFORMANT) && (a[1] & EGL_OPENGL_BIT))
            copy[n - 1] = (a[1] & ~EGL_OPENGL_BIT) | EGL_OPENGL_ES3_BIT;
    }
    copy[n++] = EGL_SURFACE_TYPE;
    copy[n++] = EGL_PBUFFER_BIT;
    copy[n] = EGL_NONE;
    return real_eglChooseConfig(display, copy, configs, size, count);
}

EXPORT EGLBoolean eglGetConfigAttrib(EGLDisplay display, EGLConfig config, EGLint attribute, EGLint *value)
{
    REAL(EGLBoolean, eglGetConfigAttrib, (EGLDisplay, EGLConfig, EGLint, EGLint *))
    /* No X visual of its own: SDL takes the screen's default one. */
    if (attribute == EGL_NATIVE_VISUAL_ID) { *value = 0; return EGL_TRUE; }
    EGLBoolean result = real_eglGetConfigAttrib(display, config, attribute, value);
    if (result && attribute == EGL_SURFACE_TYPE) *value |= EGL_WINDOW_BIT;
    if (result && es_context() && (attribute == EGL_RENDERABLE_TYPE || attribute == EGL_CONFORMANT) &&
        (*value & EGL_OPENGL_ES3_BIT))
        *value |= EGL_OPENGL_BIT;
    return result;
}

EXPORT EGLSurface eglCreateWindowSurface(EGLDisplay display, EGLConfig config, EGLNativeWindowType window,
                                         const EGLint *attributes)
{
    (void)attributes;
    real("eglGetError");
    XWindowAttributes geometry;
    if (!x || !XGetWindowAttributes(x, (Window)window, &geometry)) return EGL_NO_SURFACE;
    struct window_surface *s = calloc(1, sizeof *s);
    s->display = display;
    s->config = config;
    s->window = (Window)window;
    s->width = geometry.width > 0 ? geometry.width : 1;
    s->height = geometry.height > 0 ? geometry.height : 1;
    s->pbuffer = pbuffer(display, config, s->width, s->height);
    if (s->pbuffer == EGL_NO_SURFACE) { free(s); return EGL_NO_SURFACE; }
    s->gc = XCreateGC(x, s->window, 0, NULL);
    allocate(s);
    pthread_mutex_lock(&lock);
    s->next = surfaces;
    surfaces = s;
    pthread_mutex_unlock(&lock);
    fprintf(stderr, "mgx11: window 0x%lx, %dx%d through a pbuffer\n", s->window, s->width, s->height);
    return (EGLSurface)s;
}

EXPORT EGLBoolean eglDestroySurface(EGLDisplay display, EGLSurface surface)
{
    REAL(EGLBoolean, eglDestroySurface, (EGLDisplay, EGLSurface))
    struct window_surface *s = ours(surface);
    if (!s) return real_eglDestroySurface(display, surface);
    pthread_mutex_lock(&lock);
    for (struct window_surface **p = &surfaces; *p; p = &(*p)->next)
        if (*p == s) { *p = s->next; break; }
    pthread_mutex_unlock(&lock);
    if (s->dri3 > 0) release_buffers(s);
    EGLBoolean result = real_eglDestroySurface(display, s->pbuffer);
    if (s->image) XDestroyImage(s->image);
    XFreeGC(x, s->gc);
    free(s->rgba);
    free(s);
    return result;
}

EXPORT EGLBoolean eglMakeCurrent(EGLDisplay display, EGLSurface draw, EGLSurface read, EGLContext context)
{
    REAL(EGLBoolean, eglMakeCurrent, (EGLDisplay, EGLSurface, EGLSurface, EGLContext))
    EGLBoolean result = real_eglMakeCurrent(display, backing(draw), backing(read), context);
    if (result) current = ours(draw);
    return result;
}

EXPORT EGLSurface eglGetCurrentSurface(EGLint which)
{
    REAL(EGLSurface, eglGetCurrentSurface, (EGLint))
    EGLSurface surface = real_eglGetCurrentSurface(which);
    return current && current->pbuffer == surface ? (EGLSurface)current : surface;
}

EXPORT EGLBoolean eglQuerySurface(EGLDisplay display, EGLSurface surface, EGLint attribute, EGLint *value)
{
    REAL(EGLBoolean, eglQuerySurface, (EGLDisplay, EGLSurface, EGLint, EGLint *))
    return real_eglQuerySurface(display, backing(surface), attribute, value);
}

EXPORT EGLBoolean eglSurfaceAttrib(EGLDisplay display, EGLSurface surface, EGLint attribute, EGLint value)
{
    REAL(EGLBoolean, eglSurfaceAttrib, (EGLDisplay, EGLSurface, EGLint, EGLint))
    return real_eglSurfaceAttrib(display, backing(surface), attribute, value);
}


/* Android's hardware buffers and what draws into them: Android's libnativewindow through libhybris, and
 * libhybris's own EGL and GLES (their EGLImages are libhybris's, so its eglCreateImageKHR and
 * glEGLImageTargetTexture2DOES go together). The GL calls here bypass MobileGlues and put back what they change. */
typedef struct AHardwareBuffer AHardwareBuffer;
typedef struct {
    uint32_t width, height, layers, format;
    uint64_t usage;
    uint32_t stride, rfu0;
    uint64_t rfu1;
} AHardwareBuffer_Desc;
/* The X server reads an RGBX buffer as it does its own screen's, X11's BGRX bytes, and shows it with red and blue
 * swapped back, as the hardware buffers libhybris's Vulkan swapchain fills (runtime/hybris/patches/0001). A BGRA one
 * it would show as it is, but on a Galaxy S24 FE (Xclipse 940, Samsung's ANGLE) the game came out with red and blue
 * swapped in those (Pocket Foundry #102): RGBX is the plain RGBA8 every driver has, and the swap is ours. */
#define AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM 2
#define AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN 3ULL
#define AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN (3ULL << 4)
#define AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE (1ULL << 8)
#define AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER (1ULL << 9)
#define EGL_NATIVE_BUFFER_ANDROID 0x3140
#define EGL_IMAGE_PRESERVED_KHR 0x30D2
#define GL_TEXTURE_2D 0x0DE1
#define GL_TEXTURE_BINDING_2D 0x8069
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#define GL_DRAW_FRAMEBUFFER_BINDING 0x8CA6
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_SCISSOR_TEST 0x0C11
#define GL_COLOR_BUFFER_BIT 0x4000
#define GL_NEAREST 0x2600
#define GL_RGBA8 0x8058
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_VERTEX_SHADER 0x8B31
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_CURRENT_PROGRAM 0x8B8D
#define GL_VERTEX_ARRAY_BINDING 0x85B5
#define GL_ACTIVE_TEXTURE 0x84E0
#define GL_TEXTURE0 0x84C0
#define GL_SAMPLER_BINDING 0x8919
#define GL_VIEWPORT 0x0BA2
#define GL_BLEND 0x0BE2
#define GL_CULL_FACE 0x0B44
#define GL_RASTERIZER_DISCARD 0x8C89
#define GL_COLOR_WRITEMASK 0x0C23
#define GL_TRIANGLES 0x0004
/* The X server's DRI3 reads an Android hardware buffer from a socket passed as the buffer's fd. */
static const uint64_t AHARDWAREBUFFER_SOCKET_FD = 1255;

static struct {
    int ready;   /* 1 loaded, -1 not available */
    int (*allocate)(const AHardwareBuffer_Desc *, AHardwareBuffer **);
    void (*release)(AHardwareBuffer *);
    void (*describe)(const AHardwareBuffer *, AHardwareBuffer_Desc *);
    int (*send)(const AHardwareBuffer *, int);
    EGLClientBuffer (*client_buffer)(const AHardwareBuffer *);
    void *(*create_image)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint *);
    EGLBoolean (*destroy_image)(EGLDisplay, void *);
    void (*image_texture)(unsigned, void *);
    void (*gen_textures)(int, unsigned *);
    void (*delete_textures)(int, const unsigned *);
    void (*bind_texture)(unsigned, unsigned);
    void (*gen_framebuffers)(int, unsigned *);
    void (*delete_framebuffers)(int, const unsigned *);
    void (*bind_framebuffer)(unsigned, unsigned);
    void (*framebuffer_texture)(unsigned, unsigned, unsigned, unsigned, int);
    unsigned (*check_framebuffer)(unsigned);
    void (*blit)(int, int, int, int, int, int, int, int, unsigned, unsigned);
    void (*get_integer)(unsigned, int *);
    unsigned char (*is_enabled)(unsigned);
    void (*enable)(unsigned);
    void (*disable)(unsigned);
    void (*finish)(void);
    void *(*fence_sync)(unsigned, unsigned);
    unsigned (*client_wait)(void *, unsigned, uint64_t);
    void (*delete_sync)(void *);
    void (*flush)(void);
    void (*scissor)(int, int, int, int);
    void (*clear_color)(float, float, float, float);
    void (*clear)(unsigned);
    void (*get_float)(unsigned, float *);
    void (*get_boolean)(unsigned, unsigned char *);
    void (*color_mask)(unsigned char, unsigned char, unsigned char, unsigned char);
    void (*tex_storage)(unsigned, int, unsigned, int, int);
    void (*tex_parameter)(unsigned, unsigned, int);
    unsigned (*create_shader)(unsigned);
    void (*shader_source)(unsigned, int, const char *const *, const int *);
    void (*compile_shader)(unsigned);
    void (*get_shader)(unsigned, unsigned, int *);
    void (*shader_log)(unsigned, int, int *, char *);
    void (*delete_shader)(unsigned);
    unsigned (*create_program)(void);
    void (*attach_shader)(unsigned, unsigned);
    void (*link_program)(unsigned);
    void (*get_program)(unsigned, unsigned, int *);
    void (*delete_program)(unsigned);
    void (*use_program)(unsigned);
    void (*gen_vertex_arrays)(int, unsigned *);
    void (*delete_vertex_arrays)(int, const unsigned *);
    void (*bind_vertex_array)(unsigned);
    void (*bind_sampler)(unsigned, unsigned);
    void (*active_texture)(unsigned);
    void (*viewport)(int, int, int, int);
    void (*draw_arrays)(unsigned, int, int);
    xcb_connection_t *xcb;
    /* Past xcb, as load_hw requires every function before it and a GPU without GL_EXT_disjoint_timer_query has none of
     * these */
    void (*gen_queries)(int, unsigned *);
    void (*query_counter)(unsigned, unsigned);
    void (*query_uiv)(unsigned, unsigned, unsigned *);
    void (*query_ui64v)(unsigned, unsigned, uint64_t *);
    unsigned (*get_error)(void);
} hw;

static int load_hw(void)
{
    if (hw.ready) return hw.ready > 0;
    hw.ready = -1;
    void *common = dlopen("libhybris-common.so.1", RTLD_NOW | RTLD_NOLOAD);
    void *egl = dlopen(getenv("MG_EGL_LIBRARY"), RTLD_NOW | RTLD_NOLOAD);
    void *gles = dlopen(getenv("MG_GLES_LIBRARY"), RTLD_NOW | RTLD_NOLOAD);
    if (!common || !egl || !gles) { fprintf(stderr, "mgx11: no libhybris loaded\n"); return 0; }
    void *(*android_open)(const char *, int) = (void *(*)(const char *, int))dlsym(common, "android_dlopen");
    void *(*android_sym)(void *, const char *) = (void *(*)(void *, const char *))dlsym(common, "android_dlsym");
    void *window = android_open ? android_open("libnativewindow.so", RTLD_NOW) : NULL;
    if (!window) { fprintf(stderr, "mgx11: no libnativewindow\n"); return 0; }
    *(void **)&hw.allocate = android_sym(window, "AHardwareBuffer_allocate");
    *(void **)&hw.release = android_sym(window, "AHardwareBuffer_release");
    *(void **)&hw.describe = android_sym(window, "AHardwareBuffer_describe");
    *(void **)&hw.send = android_sym(window, "AHardwareBuffer_sendHandleToUnixSocket");
    void *(*egl_proc)(const char *) = (void *(*)(const char *))dlsym(egl, "eglGetProcAddress");
    *(void **)&hw.client_buffer = egl_proc("eglGetNativeClientBufferANDROID");
    *(void **)&hw.create_image = egl_proc("eglCreateImageKHR");
    *(void **)&hw.destroy_image = egl_proc("eglDestroyImageKHR");
    *(void **)&hw.image_texture = egl_proc("glEGLImageTargetTexture2DOES");
#define GLES(field, name) if (!(*(void **)&hw.field = dlsym(gles, name))) *(void **)&hw.field = egl_proc(name)
    GLES(gen_textures, "glGenTextures");
    GLES(delete_textures, "glDeleteTextures");
    GLES(bind_texture, "glBindTexture");
    GLES(gen_framebuffers, "glGenFramebuffers");
    GLES(delete_framebuffers, "glDeleteFramebuffers");
    GLES(bind_framebuffer, "glBindFramebuffer");
    GLES(framebuffer_texture, "glFramebufferTexture2D");
    GLES(check_framebuffer, "glCheckFramebufferStatus");
    GLES(blit, "glBlitFramebuffer");
    GLES(get_integer, "glGetIntegerv");
    GLES(is_enabled, "glIsEnabled");
    GLES(enable, "glEnable");
    GLES(disable, "glDisable");
    GLES(finish, "glFinish");
    GLES(fence_sync, "glFenceSync");
    GLES(client_wait, "glClientWaitSync");
    GLES(delete_sync, "glDeleteSync");
    GLES(flush, "glFlush");
    GLES(scissor, "glScissor");
    GLES(clear_color, "glClearColor");
    GLES(clear, "glClear");
    GLES(get_float, "glGetFloatv");
    GLES(get_boolean, "glGetBooleanv");
    GLES(color_mask, "glColorMask");
    GLES(tex_storage, "glTexStorage2D");
    GLES(tex_parameter, "glTexParameteri");
    GLES(create_shader, "glCreateShader");
    GLES(shader_source, "glShaderSource");
    GLES(compile_shader, "glCompileShader");
    GLES(get_shader, "glGetShaderiv");
    GLES(shader_log, "glGetShaderInfoLog");
    GLES(delete_shader, "glDeleteShader");
    GLES(create_program, "glCreateProgram");
    GLES(attach_shader, "glAttachShader");
    GLES(link_program, "glLinkProgram");
    GLES(get_program, "glGetProgramiv");
    GLES(delete_program, "glDeleteProgram");
    GLES(use_program, "glUseProgram");
    GLES(gen_vertex_arrays, "glGenVertexArrays");
    GLES(delete_vertex_arrays, "glDeleteVertexArrays");
    GLES(bind_vertex_array, "glBindVertexArray");
    GLES(bind_sampler, "glBindSampler");
    GLES(active_texture, "glActiveTexture");
    GLES(viewport, "glViewport");
    GLES(draw_arrays, "glDrawArrays");
    GLES(gen_queries, "glGenQueries");
    GLES(query_counter, "glQueryCounterEXT");
    GLES(query_uiv, "glGetQueryObjectuiv");
    GLES(query_ui64v, "glGetQueryObjectui64vEXT");
    GLES(get_error, "glGetError");
    void **all = (void **)&hw.allocate;
    for (void **f = all; f < (void **)&hw.xcb; f++)
        if (!*f) { fprintf(stderr, "mgx11: a hardware buffer function is missing (%d)\n", (int)(f - all)); return 0; }
    hw.xcb = xcb_connect(NULL, NULL);
    const xcb_query_extension_reply_t *dri3 = xcb_get_extension_data(hw.xcb, &xcb_dri3_id);
    const xcb_query_extension_reply_t *present = xcb_get_extension_data(hw.xcb, &xcb_present_id);
    if (xcb_connection_has_error(hw.xcb) || !dri3 || !dri3->present || !present || !present->present) {
        fprintf(stderr, "mgx11: no DRI3 or Present in the X server\n");
        return 0;
    }
    hw.ready = 1;
    return 1;
}

static void release_buffers(struct window_surface *s)
{
    if (s->events) {
        xcb_present_select_input(hw.xcb, s->event_id, s->window, 0);
        xcb_unregister_for_special_event(hw.xcb, s->events);
        s->events = NULL;
    }
    memset(s->presented, 0, sizeof s->presented);
    s->outstanding = 0;
    for (int i = 0; i < 3; i++) {
        if (s->pixmaps[i]) xcb_free_pixmap(hw.xcb, s->pixmaps[i]);
        if (s->framebuffers[i]) hw.delete_framebuffers(1, &s->framebuffers[i]);
        if (s->textures[i]) hw.delete_textures(1, &s->textures[i]);
        if (s->images[i]) hw.destroy_image(s->display, s->images[i]);
        if (s->buffers[i]) hw.release(s->buffers[i]);
        if (s->fences[i]) hw.delete_sync(s->fences[i]);
        s->fences[i] = NULL;
        s->pixmaps[i] = s->framebuffers[i] = s->textures[i] = 0;
        s->images[i] = s->buffers[i] = NULL;
    }
    if (s->frame_framebuffer) hw.delete_framebuffers(1, &s->frame_framebuffer);
    if (s->frame_texture) hw.delete_textures(1, &s->frame_texture);
    if (s->program) hw.delete_program(s->program);
    if (s->vertex_array) hw.delete_vertex_arrays(1, &s->vertex_array);
    s->frame_framebuffer = s->frame_texture = s->program = s->vertex_array = 0;
    if (hw.xcb) xcb_flush(hw.xcb);
}

static unsigned shader(unsigned kind, const char *source)
{
    unsigned made = hw.create_shader(kind);
    hw.shader_source(made, 1, &source, NULL);
    hw.compile_shader(made);
    int compiled = 0;
    hw.get_shader(made, GL_COMPILE_STATUS, &compiled);
    if (compiled) return made;
    char log[512] = "";
    hw.shader_log(made, sizeof log, NULL, log);
    fprintf(stderr, "mgx11: a shader didn't compile: %s\n", log);
    hw.delete_shader(made);
    return 0;
}

/* Draws the frame texel for texel with red and blue swapped: one triangle over the whole buffer, from the vertex's
 * number, so no vertex buffer. */
static unsigned swap_program(void)
{
    static const char *vertex = "#version 300 es\n"
        "void main() {\n"
        "    gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0);\n"
        "}\n";
    static const char *fragment = "#version 300 es\n"
        "precision mediump float;\n"
        "uniform mediump sampler2D frame;\n"
        "out vec4 color;\n"
        "void main() {\n"
        "    color = texelFetch(frame, ivec2(gl_FragCoord.xy), 0).bgra;\n"
        "}\n";
    unsigned v = shader(GL_VERTEX_SHADER, vertex), f = shader(GL_FRAGMENT_SHADER, fragment), program = 0;
    if (v && f) {
        program = hw.create_program();
        hw.attach_shader(program, v);
        hw.attach_shader(program, f);
        hw.link_program(program);
        int linked = 0;
        hw.get_program(program, GL_LINK_STATUS, &linked);
        if (!linked) {
            fprintf(stderr, "mgx11: the swap program didn't link\n");
            hw.delete_program(program);
            program = 0;
        }
    }
    if (v) hw.delete_shader(v);
    if (f) hw.delete_shader(f);
    return program;
}

/* The texture each frame is copied into out of the pbuffer, and what draws it into a buffer. */
static int make_frame(struct window_surface *s)
{
    hw.gen_textures(1, &s->frame_texture);
    hw.bind_texture(GL_TEXTURE_2D, s->frame_texture);
    hw.tex_storage(GL_TEXTURE_2D, 1, GL_RGBA8, s->width, s->height);
    hw.tex_parameter(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    hw.tex_parameter(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    hw.gen_framebuffers(1, &s->frame_framebuffer);
    hw.bind_framebuffer(GL_DRAW_FRAMEBUFFER, s->frame_framebuffer);
    hw.framebuffer_texture(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->frame_texture, 0);
    unsigned status = hw.check_framebuffer(GL_DRAW_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "mgx11: the frame's framebuffer 0x%x\n", status);
        return 0;
    }
    s->program = swap_program();
    if (!s->program) return 0;
    hw.gen_vertex_arrays(1, &s->vertex_array);
    return 1;
}

static int make_buffers(struct window_surface *s)
{
    xcb_get_geometry_reply_t *geometry = xcb_get_geometry_reply(hw.xcb, xcb_get_geometry(hw.xcb, s->window), NULL);
    if (!geometry) return 0;
    uint8_t depth = geometry->depth;
    free(geometry);
    int texture = 0, draw = 0;
    hw.get_integer(GL_TEXTURE_BINDING_2D, &texture);
    hw.get_integer(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
    int made = 1;
    for (int i = 0; i < 3 && made; i++) {
        /* The X server copies a frame it doesn't flip with the CPU: for the GPU only, Mali's allocator compresses
         * the buffer (AFBC) and the copy showed its tiles as noise on a Mali-G52, and Google's on PowerVR refuses
         * the lock (as with the app's own Vulkan swapchain, runtime/hybris/patches/0006). CPU access makes them
         * plain pixels. */
        AHardwareBuffer_Desc desc = {(uint32_t)s->width, (uint32_t)s->height, 1, AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM,
                                     AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
                                         AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
                                     0, 0, 0};
        AHardwareBuffer *buffer = NULL;
        if (hw.allocate(&desc, &buffer)) { fprintf(stderr, "mgx11: no hardware buffer\n"); made = 0; break; }
        s->buffers[i] = buffer;
        hw.describe(buffer, &desc);
        s->stride = desc.stride;
        const EGLint attributes[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
        s->images[i] = hw.create_image(s->display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, hw.client_buffer(buffer),
                                       attributes);
        if (!s->images[i]) { fprintf(stderr, "mgx11: no EGLImage\n"); made = 0; break; }
        hw.gen_textures(1, &s->textures[i]);
        hw.bind_texture(GL_TEXTURE_2D, s->textures[i]);
        hw.image_texture(GL_TEXTURE_2D, s->images[i]);
        hw.gen_framebuffers(1, &s->framebuffers[i]);
        hw.bind_framebuffer(GL_DRAW_FRAMEBUFFER, s->framebuffers[i]);
        hw.framebuffer_texture(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->textures[i], 0);
        unsigned status = hw.check_framebuffer(GL_DRAW_FRAMEBUFFER);
        if (status != GL_FRAMEBUFFER_COMPLETE) { fprintf(stderr, "mgx11: framebuffer 0x%x\n", status); made = 0; break; }
        /* The server reads the buffer from the socket while it handles the request: keep our end until then. */
        int pair[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair)) { made = 0; break; }
        if (hw.send(buffer, pair[0])) { close(pair[0]); close(pair[1]); made = 0; break; }
        s->pixmaps[i] = xcb_generate_id(hw.xcb);
        xcb_generic_error_t *error = xcb_request_check(hw.xcb, xcb_dri3_pixmap_from_buffers_checked(
            hw.xcb, s->pixmaps[i], s->window, 1, s->width, s->height, desc.stride * 4, 0, 0, 0, 0, 0, 0, 0, depth, 32,
            AHARDWAREBUFFER_SOCKET_FD, &pair[1]));
        close(pair[0]);
        if (error) {
            fprintf(stderr, "mgx11: DRI3 refused the buffer (error %d)\n", error->error_code);
            free(error);
            s->pixmaps[i] = 0;
            made = 0;
        }
    }
    if (made) made = make_frame(s);
    hw.bind_texture(GL_TEXTURE_2D, texture);
    hw.bind_framebuffer(GL_DRAW_FRAMEBUFFER, draw);
    s->waiting = -1;
    if (made) {
        s->event_id = xcb_generate_id(hw.xcb);
        xcb_present_select_input(hw.xcb, s->event_id, s->window,
                                 XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY | XCB_PRESENT_EVENT_MASK_IDLE_NOTIFY);
        s->events = xcb_register_for_special_xge(hw.xcb, &xcb_present_id, s->event_id, NULL);
        const char *async = getenv("MGX11_ASYNC");
        s->async = async && !strcmp(async, "1");
        s->drain = s->copies_in_row = s->stalled = 0;
    }
    if (!made) release_buffers(s);
    else fprintf(stderr, "mgx11: %dx%d through three hardware buffers over DRI3 as BGRX (stride %u)%s\n", s->width, s->height,
                 s->stride, s->async ? ", presents copied" : "");
    return made;
}

/* The X server's events since the last look. */
static void read_events(struct window_surface *s)
{
    xcb_generic_event_t *event;
    while ((event = xcb_poll_for_special_event(hw.xcb, s->events))) {
        s->stalled = 0;
        xcb_present_generic_event_t *present = (xcb_present_generic_event_t *)event;
        if (present->evtype == XCB_PRESENT_EVENT_IDLE_NOTIFY) {
            xcb_present_idle_notify_event_t *idle = (xcb_present_idle_notify_event_t *)event;
            /* A buffer presented again since is still the X server's. */
            for (int i = 0; i < 3; i++)
                if (s->pixmaps[i] == idle->pixmap && s->presented[i] == idle->serial) {
                    s->presented[i] = 0;
                    s->given_back[i] = ++s->given_back_count;
                }
        } else if (present->evtype == XCB_PRESENT_EVENT_COMPLETE_NOTIFY) {
            xcb_present_complete_notify_event_t *complete = (xcb_present_complete_notify_event_t *)event;
            if (complete->kind == XCB_PRESENT_COMPLETE_KIND_PIXMAP) {
                if (s->outstanding) s->outstanding--;
                if (complete->mode == XCB_PRESENT_COMPLETE_MODE_FLIP) {
                    s->flipped++;
                    s->copies_in_row = 0;
                } else if (complete->mode == XCB_PRESENT_COMPLETE_MODE_SKIP) {
                    s->skipped++;
                } else {
                    s->copied++;
                    /* The X server can't flip them (the window isn't the screen's size): a copy waiting for the
                     * screen's next frame would only show fewer frames. */
                    if (!s->async && ++s->copies_in_row == 3) {
                        s->async = s->drain = 1;
                        fprintf(stderr, "mgx11: the X server copies the frames, so it gets them at once\n");
                    }
                }
            }
        }
        free(event);
    }
    /* Errors of the requests not checked: nothing to do about them. */
    while ((event = xcb_poll_for_event(hw.xcb))) free(event);
}

/* Waits for the X server's next events, until [deadline]: 0 once it has passed. */
static int wait_events(double deadline)
{
    int left = (int)(deadline - now_ms() + 0.999);
    if (left <= 0) return 0;
    struct pollfd fd = {xcb_get_file_descriptor(hw.xcb), POLLIN, 0};
    poll(&fd, 1, left);
    return 1;
}

/* A buffer the X server gave back, the one free longest: the screen's renderer may still be drawing the last one it
 * had. When none comes back in 100 ms, the screen has stopped drawing (it's off) and holds the last frame presented
 * in its queue, which the next present replaces anyway: that one, without waiting again until the X server speaks. */
static int free_buffer(struct window_surface *s)
{
    double start = now_ms(), deadline = start + (s->stalled ? 0 : 100);
    int found = -1;
    do {
        read_events(s);
        for (int i = 0; i < 3; i++)
            if (!s->presented[i] && i != s->waiting && (found < 0 || s->given_back[i] < s->given_back[found]))
                found = i;
    } while (found < 0 && wait_events(deadline));
    if (found < 0) {
        if (!s->stalled) fprintf(stderr, "mgx11: no buffer given back in 100 ms: the screen isn't drawing\n");
        s->stalled = 1;
        for (int i = 0; i < 3; i++)
            if (i != s->waiting && (found < 0 || s->presented[i] > s->presented[found])) found = i;
        s->presented[found] = 0;
    }
    s->wait_ms += now_ms() - start;
    return found;
}


/* The app's FPS counter (GALLIUM_HUD) is Mesa's, which isn't in this path: the frame rate as seven-segment digits
 * in the top right corner, from scissored clears into the hardware buffer (its first row is the screen's top). */
#define GL_SCISSOR_BOX 0x0C10
#define GL_COLOR_CLEAR_VALUE 0x0C22
static void box(int x, int y, int w, int h)
{
    hw.scissor(x, y, w, h);
    hw.clear(GL_COLOR_BUFFER_BIT);
}
static void draw_fps(struct window_surface *s)
{
    static const unsigned char segments[10] = {0x3f, 0x06, 0x5b, 0x4f, 0x66, 0x6d, 0x7d, 0x07, 0x7f, 0x6f};
    char digits[8];
    int count = snprintf(digits, sizeof digits, "%u", s->fps);
    int u = s->height / 160 > 2 ? s->height / 160 : 2;
    int x = s->width - count * 4 * u - 3 * u - s->height / 40, y = s->height / 40;
    int scissor_box[4];
    float clear_color[4];
    unsigned char mask[4];
    hw.get_integer(GL_SCISSOR_BOX, scissor_box);
    hw.get_float(GL_COLOR_CLEAR_VALUE, clear_color);
    hw.get_boolean(GL_COLOR_WRITEMASK, mask);
    hw.color_mask(1, 1, 1, 1);
    hw.enable(GL_SCISSOR_TEST);
    hw.clear_color(0, 0, 0, 1);
    box(x - u, y - u, count * 4 * u + u, 7 * u);
    hw.clear_color(0.2f, 0.85f, 1, 1);   /* yellow, in the buffer's BGRX */
    for (int d = 0; d < count; d++, x += 4 * u) {
        unsigned bits = segments[digits[d] - '0'];
        if (bits & 1) box(x, y, 3 * u, u);
        if (bits & 2) box(x + 2 * u, y, u, 3 * u);
        if (bits & 4) box(x + 2 * u, y + 2 * u, u, 3 * u);
        if (bits & 8) box(x, y + 4 * u, 3 * u, u);
        if (bits & 16) box(x, y + 2 * u, u, 3 * u);
        if (bits & 32) box(x, y, u, 3 * u);
        if (bits & 64) box(x, y + 2 * u, 3 * u, u);
    }
    hw.scissor(scissor_box[0], scissor_box[1], scissor_box[2], scissor_box[3]);
    hw.clear_color(clear_color[0], clear_color[1], clear_color[2], clear_color[3]);
    hw.color_mask(mask[0], mask[1], mask[2], mask[3]);
}

/* The frame into the bound buffer with red and blue swapped (swap_program), putting back the GL state it changes:
 * the game's own, which MobileGlues keeps track of. */
static void draw_swapped(struct window_surface *s)
{
    static const unsigned off[] = {GL_BLEND, GL_CULL_FACE, GL_RASTERIZER_DISCARD};
    unsigned char was[3], mask[4];
    int program = 0, vertex_array = 0, active = GL_TEXTURE0, texture = 0, sampler = 0, viewport[4];
    hw.get_integer(GL_CURRENT_PROGRAM, &program);
    hw.get_integer(GL_VERTEX_ARRAY_BINDING, &vertex_array);
    hw.get_integer(GL_ACTIVE_TEXTURE, &active);
    hw.active_texture(GL_TEXTURE0);
    hw.get_integer(GL_TEXTURE_BINDING_2D, &texture);
    hw.get_integer(GL_SAMPLER_BINDING, &sampler);
    hw.get_integer(GL_VIEWPORT, viewport);
    hw.get_boolean(GL_COLOR_WRITEMASK, mask);
    for (int k = 0; k < 3; k++)
        if ((was[k] = hw.is_enabled(off[k]))) hw.disable(off[k]);
    hw.use_program(s->program);
    hw.bind_vertex_array(s->vertex_array);
    hw.bind_texture(GL_TEXTURE_2D, s->frame_texture);
    hw.bind_sampler(0, 0);
    hw.viewport(0, 0, s->width, s->height);
    hw.color_mask(1, 1, 1, 1);
    hw.draw_arrays(GL_TRIANGLES, 0, 3);
    for (int k = 0; k < 3; k++)
        if (was[k]) hw.enable(off[k]);
    hw.color_mask(mask[0], mask[1], mask[2], mask[3]);
    hw.viewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    hw.bind_sampler(0, sampler);
    hw.bind_texture(GL_TEXTURE_2D, texture);
    hw.active_texture(active);
    hw.bind_vertex_array(vertex_array);
    hw.use_program(program);
}

#define GL_TIMESTAMP_EXT 0x8E28
#define GL_QUERY_RESULT 0x8866
#define GL_QUERY_RESULT_AVAILABLE 0x8867
#define GL_GPU_DISJOINT_EXT 0x8FBB

/* Two timestamps a frame, as Adreno 830's GL_TIME_ELAPSED gives about -553474 s a frame once a map is drawn. */
static int timing(void)
{
    static int on = -1;
    if (on < 0)
        on = getenv("MGX11_GPU_TIME") && !strcmp(getenv("MGX11_GPU_TIME"), "1") && hw.gen_queries &&
             hw.query_counter && hw.query_uiv && hw.query_ui64v && hw.get_error;
    return on;
}

static void time_frame_end(struct window_surface *s)
{
    if (!timing() || !s->query_running) return;
    hw.query_counter(s->queries[(s->queried % 4) * 2 + 1], GL_TIMESTAMP_EXT);
    s->query_running = 0;
    s->queried++;
    int disjoint = 0;
    hw.get_integer(GL_GPU_DISJOINT_EXT, &disjoint);
    if (disjoint) s->queried = 0;
}

/* Read four frames later, so nothing waits for the GPU. */
static void time_frame_begin(struct window_surface *s)
{
    if (!timing() || !s->dri3 || s->dri3 < 0) return;
    if (!s->queries[0]) hw.gen_queries(8, s->queries);
    unsigned slot = s->queried % 4, ready = 0;
    if (s->queried >= 4) {
        hw.query_uiv(s->queries[slot * 2 + 1], GL_QUERY_RESULT_AVAILABLE, &ready);
        if (ready) {
            uint64_t begin = 0, end = 0;
            hw.query_ui64v(s->queries[slot * 2], GL_QUERY_RESULT, &begin);
            hw.query_ui64v(s->queries[slot * 2 + 1], GL_QUERY_RESULT, &end);
            int64_t ns = (int64_t)(end - begin);
            if (ns >= 0 && ns < 1000000000) {
                s->gpu_ms += ns / 1e6;
                s->gpu_frames++;
            }
        }
    }
    hw.get_error();
    hw.query_counter(s->queries[slot * 2], GL_TIMESTAMP_EXT);
    if (hw.get_error()) return;
    s->query_running = 1;
}

/* The pbuffer, flipped (GL's rows go up, the buffer's down), into the frame's texture, and from it into the next
 * hardware buffer with red and blue swapped, which the X server shows. */
static int present_dri3(struct window_surface *s)
{
    if (!s->dri3) s->dri3 = load_hw() && make_buffers(s) ? 1 : -1;
    if (s->dri3 < 0) return 0;
    time_frame_end(s);
    int i = free_buffer(s);
    double start = now_ms();
    int read = 0, draw = 0;
    hw.get_integer(GL_READ_FRAMEBUFFER_BINDING, &read);
    hw.get_integer(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
    unsigned char scissor = hw.is_enabled(GL_SCISSOR_TEST);
    hw.bind_framebuffer(GL_READ_FRAMEBUFFER, 0);
    hw.bind_framebuffer(GL_DRAW_FRAMEBUFFER, s->frame_framebuffer);
    if (scissor) hw.disable(GL_SCISSOR_TEST);
    hw.blit(0, 0, s->width, s->height, 0, s->height, s->width, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    hw.bind_framebuffer(GL_DRAW_FRAMEBUFFER, s->framebuffers[i]);
    draw_swapped(s);
    if (start - s->second_start >= 1000) {
        s->fps = s->second_frames;
        s->second_frames = 0;
        s->second_start = start;
    }
    s->second_frames++;
    if (getenv("GALLIUM_HUD")) draw_fps(s);
    if (scissor) hw.enable(GL_SCISSOR_TEST);
    else hw.disable(GL_SCISSOR_TEST);
    hw.bind_framebuffer(GL_READ_FRAMEBUFFER, read);
    hw.bind_framebuffer(GL_DRAW_FRAMEBUFFER, draw);
#define GL_SYNC_GPU_COMMANDS_COMPLETE 0x9117
#define GL_SYNC_FLUSH_COMMANDS_BIT 0x00000001
    /* Each frame is shown one later, once the GPU has finished it, so the CPU works on the next frame while the GPU
     * draws (patches/mobileglues-discard-new-storage.patch makes that safe): on a Mali-G52, 45-60 FPS instead of
     * 20-30. MGX11_OVERLAP=0 waits for the GPU and shows the frame at once, which showed more frames where the GPU is
     * the limit: 57 FPS on screen against 53 on the vivo. */
    static int finish = -1;
    if (finish < 0) finish = getenv("MGX11_OVERLAP") && !strcmp(getenv("MGX11_OVERLAP"), "0");
    int shown;
    if (finish) {
        hw.finish();
        shown = i;
    } else {
        if (s->fences[i]) hw.delete_sync(s->fences[i]);
        s->fences[i] = hw.fence_sync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        hw.flush();
        /* Last frame's buffer, now that the GPU has finished it. */
        shown = s->waiting;
        s->waiting = i;
        if (shown >= 0 && s->fences[shown])
            hw.client_wait(s->fences[shown], GL_SYNC_FLUSH_COMMANDS_BIT, 100000000ULL);
    }
    double blitted = now_ms();
    if (shown >= 0) {
        /* A present for the screen's next frame, which Termux:X11 flips in: the renderer draws our buffer as it is,
         * without the CPU copy an ASYNC one gets (it flips those only with PresentCapabilityAsync, which it doesn't
         * advertise). On a Xiaomi 12T (Mali-G610) at 60 FPS, the X server's CPU went from 20-26% of a core to 6-7% at
         * 1608x726 and from 35-45% to 5-7% at 2712x1220. The X server gives a buffer back once a newer one is shown
         * (free_buffer). MGX11_ASYNC=1 copies, as before. */
        if (s->drain) {
            double deadline = now_ms() + 100;
            do read_events(s); while (s->outstanding && wait_events(deadline));
            s->drain = 0;
        }
        s->presented[shown] = ++s->serial;
        s->outstanding++;
        xcb_present_pixmap(hw.xcb, s->window, s->pixmaps[shown], s->serial, 0, 0, 0, 0, 0, 0, 0,
                           s->async ? XCB_PRESENT_OPTION_ASYNC : XCB_PRESENT_OPTION_NONE, 0, 0, 0, 0, NULL);
        xcb_flush(hw.xcb);
    }
    s->blit_ms += blitted - start;
    s->present_ms += now_ms() - blitted;
    if (++s->frames % 300 == 0) {
        char gpu[64] = "";
        if (s->gpu_frames) snprintf(gpu, sizeof gpu, "; GPU %.2f ms a frame (%u timed)", s->gpu_ms / s->gpu_frames,
                                    s->gpu_frames);
        fprintf(stderr, "mgx11: %dx%d, last 300 frames: wait for a buffer %.2f ms, GPU copy %.1f ms, wait and present "
                "%.2f ms a frame; %u flipped, %u copied, %u skipped%s\n", s->width, s->height, s->wait_ms / 300,
                s->blit_ms / 300, s->present_ms / 300, s->flipped, s->copied, s->skipped, gpu);
        s->wait_ms = s->blit_ms = s->present_ms = s->gpu_ms = 0;
        s->gpu_frames = 0;
        s->flipped = s->copied = s->skipped = 0;
    }
    return 1;
}

static void present(struct window_surface *s)
{
    if (present_dri3(s)) return;
    static getiv_t getiv;
    static bind_t bind_framebuffer, bind_buffer;
    static read_t read_pixels;
    static store_t store;
    if (!read_pixels) {
        getiv = (getiv_t)real("glGetIntegerv");
        bind_framebuffer = (bind_t)real("glBindFramebuffer");
        bind_buffer = (bind_t)real("glBindBuffer");
        read_pixels = (read_t)real("glReadPixels");
        store = (store_t)real("glPixelStorei");
    }
    double start = now_ms();
    int framebuffer = 0, pack_buffer = 0, alignment = 4, row_length = 0;
    getiv(GL_READ_FRAMEBUFFER_BINDING, &framebuffer);
    getiv(GL_PIXEL_PACK_BUFFER_BINDING, &pack_buffer);
    getiv(GL_PACK_ALIGNMENT, &alignment);
    getiv(GL_PACK_ROW_LENGTH, &row_length);
    bind_framebuffer(GL_READ_FRAMEBUFFER, 0);
    bind_buffer(GL_PIXEL_PACK_BUFFER, 0);
    store(GL_PACK_ALIGNMENT, 4);
    store(GL_PACK_ROW_LENGTH, 0);
    read_pixels(0, 0, s->width, s->height, GL_RGBA, GL_UNSIGNED_BYTE, s->rgba);
    bind_framebuffer(GL_READ_FRAMEBUFFER, framebuffer);
    bind_buffer(GL_PIXEL_PACK_BUFFER, pack_buffer);
    store(GL_PACK_ALIGNMENT, alignment);
    store(GL_PACK_ROW_LENGTH, row_length);
    /* GL's rows go up, X's down; RGBA bytes become the X server's little-endian BGRX. */
    for (int y = 0; y < s->height; y++) {
        const uint8_t *from = s->rgba + (size_t)(s->height - 1 - y) * s->width * 4;
        uint32_t *to = (uint32_t *)(s->image->data + (size_t)y * s->image->bytes_per_line);
        for (int i = 0; i < s->width; i++)
            to[i] = (uint32_t)from[i * 4] << 16 | (uint32_t)from[i * 4 + 1] << 8 | from[i * 4 + 2] | 0xff000000u;
    }
    double copied = now_ms();
    XPutImage(x, s->window, s->gc, s->image, 0, 0, 0, 0, s->width, s->height);
    XFlush(x);
    double put = now_ms();
    s->copy_ms += copied - start;
    s->put_ms += put - copied;
    if (++s->frames % 300 == 0) {
        fprintf(stderr, "mgx11: %ux%u, last 300 frames: read+convert %.1f ms, XPutImage %.1f ms a frame\n",
                s->width, s->height, s->copy_ms / 300, s->put_ms / 300);
        s->copy_ms = s->put_ms = 0;
    }
}

/* A window that changed size gets a pbuffer of the new size, current in place of the old one. */
static void follow_size(struct window_surface *s)
{
    if (s->frames % 15) return;
    XWindowAttributes geometry;
    if (!XGetWindowAttributes(x, s->window, &geometry) || geometry.width <= 0 || geometry.height <= 0 ||
        (geometry.width == s->width && geometry.height == s->height)) return;
    REAL(EGLBoolean, eglMakeCurrent, (EGLDisplay, EGLSurface, EGLSurface, EGLContext))
    REAL(EGLBoolean, eglDestroySurface, (EGLDisplay, EGLSurface))
    REAL(EGLContext, eglGetCurrentContext, (void))
    EGLSurface resized = pbuffer(s->display, s->config, geometry.width, geometry.height);
    if (resized == EGL_NO_SURFACE) return;
    real_eglMakeCurrent(s->display, resized, resized, real_eglGetCurrentContext());
    real_eglDestroySurface(s->display, s->pbuffer);
    s->pbuffer = resized;
    s->width = geometry.width;
    s->height = geometry.height;
    allocate(s);
    if (s->dri3 > 0) release_buffers(s);
    s->dri3 = 0;
    fprintf(stderr, "mgx11: window now %dx%d\n", s->width, s->height);
}

EXPORT EGLBoolean eglSwapBuffers(EGLDisplay display, EGLSurface surface)
{
    REAL(EGLBoolean, eglSwapBuffers, (EGLDisplay, EGLSurface))
    struct window_surface *s = ours(surface);
    if (!s) return real_eglSwapBuffers(display, surface);
    present(s);
    EGLBoolean result = real_eglSwapBuffers(display, s->pbuffer);
    follow_size(s);
    time_frame_begin(s);
    return result;
}

#define PASS(ret, name, params, args) \
    EXPORT ret name params { REAL(ret, name, params) return real_##name args; }
PASS(EGLBoolean, eglInitialize, (EGLDisplay d, EGLint *a, EGLint *b), (d, a, b))
PASS(EGLBoolean, eglTerminate, (EGLDisplay d), (d))
PASS(EGLBoolean, eglDestroyContext, (EGLDisplay d, EGLContext c), (d, c))
PASS(EGLSurface, eglCreatePbufferSurface, (EGLDisplay d, EGLConfig c, const EGLint *a), (d, c, a))
PASS(EGLBoolean, eglSwapInterval, (EGLDisplay d, EGLint i), (d, i))
PASS(EGLBoolean, eglWaitNative, (EGLint e), (e))
PASS(EGLBoolean, eglWaitGL, (void), ())
PASS(EGLint, eglGetError, (void), ())
PASS(EGLBoolean, eglGetConfigs, (EGLDisplay d, EGLConfig *c, EGLint s, EGLint *n), (d, c, s, n))
PASS(EGLContext, eglGetCurrentContext, (void), ())
PASS(EGLDisplay, eglGetCurrentDisplay, (void), ())
PASS(EGLBoolean, eglReleaseThread, (void), ())
PASS(EGLBoolean, eglQueryContext, (EGLDisplay d, EGLContext c, EGLint a, EGLint *v), (d, c, a, v))

/* The API is the thread's, as EGL's own is. */
static __thread int desktop;

EXPORT EGLBoolean eglBindAPI(EGLenum api)
{
    REAL(EGLBoolean, eglBindAPI, (EGLenum))
    if (!es_context()) return real_eglBindAPI(api);
    EGLBoolean result = real_eglBindAPI(api == EGL_OPENGL_API ? EGL_OPENGL_ES_API : api);
    if (result) desktop = api == EGL_OPENGL_API;
    return result;
}

EXPORT EGLenum eglQueryAPI(void)
{
    REAL(EGLenum, eglQueryAPI, (void))
    EGLenum api = real_eglQueryAPI();
    return es_context() && desktop && api == EGL_OPENGL_ES_API ? EGL_OPENGL_API : api;
}

#ifndef EGL_CONTEXT_FLAGS_KHR
#define EGL_CONTEXT_FLAGS_KHR 0x30FC
#endif

EXPORT EGLContext eglCreateContext(EGLDisplay display, EGLConfig config, EGLContext share, const EGLint *attributes)
{
    REAL(EGLContext, eglCreateContext, (EGLDisplay, EGLConfig, EGLContext, const EGLint *))
    if (!es_context() || !desktop) return real_eglCreateContext(display, config, share, attributes);
    /* OpenGL ES has no profiles and no forward compatible contexts, and its versions aren't desktop OpenGL's: the
     * newest the driver makes is the one the library under us draws best on. */
    EGLint copy[64];
    int n = 0;
    for (const EGLint *a = attributes; a && *a != EGL_NONE && n < 58; a += 2) {
        if (a[0] == EGL_CONTEXT_MAJOR_VERSION || a[0] == EGL_CONTEXT_MINOR_VERSION ||
            a[0] == EGL_CONTEXT_OPENGL_PROFILE_MASK || a[0] == EGL_CONTEXT_OPENGL_FORWARD_COMPATIBLE ||
            a[0] == EGL_CONTEXT_FLAGS_KHR)
            continue;
        copy[n++] = a[0];
        copy[n++] = a[1];
    }
    for (int minor = 2; minor >= 0; minor--) {
        const EGLint version[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, minor, EGL_NONE};
        memcpy(copy + n, version, sizeof version);
        EGLContext context = real_eglCreateContext(display, config, share, copy);
        if (context != EGL_NO_CONTEXT) {
            fprintf(stderr, "mgx11: the game's OpenGL context is OpenGL ES 3.%d\n", minor);
            return context;
        }
    }
    fprintf(stderr, "mgx11: no OpenGL ES 3 context for the game's OpenGL\n");
    return EGL_NO_CONTEXT;
}

EXPORT __eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *name)
{
    static const struct { const char *name; void *fn; } here[] = {
        {"eglBindAPI", (void *)eglBindAPI}, {"eglQueryAPI", (void *)eglQueryAPI},
        {"eglCreateContext", (void *)eglCreateContext},
        {"eglGetDisplay", (void *)eglGetDisplay}, {"eglQueryString", (void *)eglQueryString},
        {"eglChooseConfig", (void *)eglChooseConfig}, {"eglGetConfigAttrib", (void *)eglGetConfigAttrib},
        {"eglCreateWindowSurface", (void *)eglCreateWindowSurface},
        {"eglDestroySurface", (void *)eglDestroySurface}, {"eglMakeCurrent", (void *)eglMakeCurrent},
        {"eglGetCurrentSurface", (void *)eglGetCurrentSurface}, {"eglQuerySurface", (void *)eglQuerySurface},
        {"eglSurfaceAttrib", (void *)eglSurfaceAttrib}, {"eglSwapBuffers", (void *)eglSwapBuffers},
        {"eglGetProcAddress", (void *)eglGetProcAddress},
    };
    for (size_t i = 0; i < sizeof here / sizeof *here; i++)
        if (!strcmp(name, here[i].name)) return (__eglMustCastToProperFunctionPointerType)here[i].fn;
    REAL(__eglMustCastToProperFunctionPointerType, eglGetProcAddress, (const char *))
    return real_eglGetProcAddress(name);
}
