/*
 * wlshim: let clients that need wl_compositor v4 (Firefox) run on a compositor that
 * offers only v3 (Sailfish lipstick).  LD_PRELOAD=wlshim.so <app>
 *
 *  - registry "global" events report wl_compositor as v4 (Firefox asserts on < 4);
 *  - wl_registry.bind(wl_compositor, v>3) is sent as v3 (what the server really has);
 *  - wl_surface.damage_buffer (opcode 9, since v4) is sent as wl_surface.damage
 *    (opcode 2) covering the whole surface.
 *
 * No wayland headers needed: the few ABI structs are declared here.
 * Build: gcc -shared -fPIC -O2 -o wlshim.so wlshim.c -ldl
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct wl_proxy;
struct wl_interface;
struct wl_message {
    const char *name;
    const char *signature;
    const struct wl_interface **types;
};
struct wl_interface {
    const char *name;
    int version;
    int method_count;
    const struct wl_message *methods;
    int event_count;
    const struct wl_message *events;
};
union wl_argument {
    int32_t i; uint32_t u; int32_t f; const char *s; void *o; uint32_t n; void *a; int32_t h;
};

/* ---- subsurface tracking (Firefox draws web content into a desync wl_subsurface
 * with an empty input region; old QtWayland ignores both) ---- */
#include <pthread.h>
#define MAX_SUB 256
struct sub { struct wl_proxy *subsurface, *surface, *parent; int32_t x, y; };
static struct sub subs[MAX_SUB];
static pthread_mutex_t sub_lock = PTHREAD_MUTEX_INITIALIZER;
static struct wl_proxy *toplevel_surface;   /* set from xdg_wm_base.get_xdg_surface */

/* xdg_surface -> wl_surface, and which wl_surfaces are popups (menus).
 * Sailfish's compositor never sends wl_touch.up for a touch that started on a popup,
 * so a tap on a menu item looked like a long press (-> context menu). */
#define MAX_XS 64
static struct { struct wl_proxy *xs, *surface; int popup; } xss[MAX_XS];
static pthread_mutex_t xs_lock = PTHREAD_MUTEX_INITIALIZER;
static void xs_remember(struct wl_proxy *xs, struct wl_proxy *surface) {
    if (!xs) return;
    pthread_mutex_lock(&xs_lock);
    int free_i = -1;
    for (int i = 0; i < MAX_XS; i++) {
        if (xss[i].surface == surface) { free_i = i; break; }   /* surface reused: new role */
        if (!xss[i].xs && free_i < 0) free_i = i;
    }
    if (free_i >= 0) { xss[free_i].xs = xs; xss[free_i].surface = surface; xss[free_i].popup = 0; }
    pthread_mutex_unlock(&xs_lock);
}
static struct wl_proxy *xs_surface(struct wl_proxy *xs) {
    struct wl_proxy *s = NULL;
    pthread_mutex_lock(&xs_lock);
    for (int i = 0; i < MAX_XS; i++) if (xss[i].xs == xs) { s = xss[i].surface; break; }
    pthread_mutex_unlock(&xs_lock);
    return s;
}
static struct wl_proxy *last_popup;   /* newest popup surface (debug fake taps "p:x,y") */
static void popup_mark(struct wl_proxy *surface, int popup) {
    if (popup && surface) last_popup = surface;
    pthread_mutex_lock(&xs_lock);
    for (int i = 0; i < MAX_XS; i++) if (surface && xss[i].surface == surface) xss[i].popup = popup;
    pthread_mutex_unlock(&xs_lock);
}
static void surface_gone(struct wl_proxy *surface) {
    pthread_mutex_lock(&xs_lock);
    for (int i = 0; i < MAX_XS; i++) if (xss[i].surface == surface) xss[i].xs = xss[i].surface = NULL, xss[i].popup = 0;
    if (last_popup == surface) last_popup = NULL;
    pthread_mutex_unlock(&xs_lock);
}
static int is_popup(struct wl_proxy *surface) {
    int r = 0;
    pthread_mutex_lock(&xs_lock);
    for (int i = 0; i < MAX_XS; i++) if (surface && xss[i].surface == surface) { r = xss[i].popup; break; }
    pthread_mutex_unlock(&xs_lock);
    return r;
}
/* Events of secondary (app's own) input objects go only to the primary (GTK) one, per kind.
 * Touch: Firefox's own wl_touch handler closes a menu as soon as a finger lands on it, so a
 * menu item could never be tapped. WLSHIM_SECONDARY_SILENT = touch (default) | all | none */
static int silent[3];
static int no_menu_focus_fix; /* WLSHIM_NO_MENU_FOCUS_FIX=1, see k_enter() */
static int no_popup_tap;   /* WLSHIM_NO_POPUP_TAP=1 disables the synthetic touch-up on popups */

static struct sub *sub_by_surface(struct wl_proxy *s) {
    for (int i = 0; i < MAX_SUB; i++) if (subs[i].surface && subs[i].surface == s) return &subs[i];
    return NULL;
}
static struct sub *sub_by_subsurface(struct wl_proxy *s) {
    for (int i = 0; i < MAX_SUB; i++) if (subs[i].subsurface && subs[i].subsurface == s) return &subs[i];
    return NULL;
}
/* topmost known ancestor of surface s and offset of s inside it (surface coords) */
static struct wl_proxy *to_root(struct wl_proxy *s, int32_t *dx, int32_t *dy) {
    *dx = *dy = 0;
    pthread_mutex_lock(&sub_lock);
    for (int guard = 0; guard < 8; guard++) {
        struct sub *e = sub_by_surface(s);
        if (!e) break;
        *dx += e->x; *dy += e->y;
        s = e->parent;
    }
    pthread_mutex_unlock(&sub_lock);
    return s;
}

#define COMPOSITOR_REAL_MAX 3
#define WL_SURFACE_DAMAGE 2
#define WL_SURFACE_DAMAGE_BUFFER 9
#define MAX_ARGS 20

static void *lib;
static struct wl_proxy *(*real_marshal_array_flags)(struct wl_proxy *, uint32_t, const struct wl_interface *,
                                                     uint32_t, uint32_t, union wl_argument *);
static int (*real_add_listener)(struct wl_proxy *, void (**)(void), void *);
static const struct wl_interface *(*real_get_interface)(struct wl_proxy *);
static int debug;
static int no_parent_commit;   /* WLSHIM_NO_PARENT_COMMIT=1 disables the desync workaround */
static int no_input_redirect;  /* WLSHIM_NO_INPUT_REDIRECT=1 disables input redirection */
static int no_mirror;          /* WLSHIM_NO_MIRROR=1 disables mirroring input to GTK's objects */
static void init(void);

static uint32_t proxy_version_raw(struct wl_proxy *p) {
    static uint32_t (*fn)(struct wl_proxy *);
    init();
    if (!fn) fn = dlsym(lib, "wl_proxy_get_version");
    return fn(p);
}

static void init(void) {
    if (lib) return;
    /* the real libwayland-client, not RTLD_NEXT (Firefox's libmozwayland has stubs) */
    lib = dlopen("libwayland-client.so.0", RTLD_NOW | RTLD_GLOBAL);
    if (!lib) { fprintf(stderr, "wlshim: %s\n", dlerror()); abort(); }
    real_marshal_array_flags = dlsym(lib, "wl_proxy_marshal_array_flags");
    real_add_listener = dlsym(lib, "wl_proxy_add_listener");
    real_get_interface = dlsym(lib, "wl_proxy_get_interface");
    if (!real_marshal_array_flags || !real_add_listener || !real_get_interface) {
        fprintf(stderr, "wlshim: libwayland-client too old\n");
        abort();
    }
    debug = getenv("WLSHIM_DEBUG") != NULL;
    no_parent_commit = getenv("WLSHIM_NO_PARENT_COMMIT") != NULL;
    no_input_redirect = getenv("WLSHIM_NO_INPUT_REDIRECT") != NULL;
    no_mirror = getenv("WLSHIM_NO_MIRROR") != NULL;
    no_popup_tap = getenv("WLSHIM_NO_POPUP_TAP") != NULL;
    no_menu_focus_fix = getenv("WLSHIM_NO_MENU_FOCUS_FIX") != NULL;
    {
        const char *v = getenv("WLSHIM_SECONDARY_SILENT");
        if (!v || !strcmp(v, "touch")) silent[1] = 1;            /* K_TOUCH */
        else if (!strcmp(v, "all") || !strcmp(v, "1")) silent[0] = silent[1] = silent[2] = 1;
    }
}

/* ---- requests ----
 * libwayland has four ways to send a request (Firefox uses all of them, GTK the
 * _flags one); all are routed through marshal_va() and then wl_proxy_marshal_array_flags. */
static uint32_t (*real_get_version)(struct wl_proxy *);

static struct wl_proxy *marshal_va(struct wl_proxy *proxy, uint32_t opcode,
                                   const struct wl_interface *iface, uint32_t version,
                                   uint32_t flags, va_list ap) {
    init();
    const struct wl_interface *pi = real_get_interface(proxy);
    const char *sig = pi->methods[opcode].signature;
    union wl_argument args[MAX_ARGS];
    int n = 0;
    for (const char *c = sig; *c && n < MAX_ARGS; c++) {
        switch (*c) {
        case 'i': case 'f': case 'h': args[n++].i = va_arg(ap, int32_t); break;
        case 'u': args[n++].u = va_arg(ap, uint32_t); break;
        case 's': args[n++].s = va_arg(ap, const char *); break;
        case 'o': case 'n': args[n++].o = va_arg(ap, void *); break;
        case 'a': args[n++].a = va_arg(ap, void *); break;
        default: break; /* version digits, '?' nullable marks */
        }
    }

    if (opcode == 0 && iface && strcmp(pi->name, "wl_registry") == 0 &&
        strcmp(iface->name, "wl_compositor") == 0 && version > COMPOSITOR_REAL_MAX) {
        if (debug) fprintf(stderr, "wlshim: bind wl_compositor v%u -> v%d\n", version, COMPOSITOR_REAL_MAX);
        version = COMPOSITOR_REAL_MAX;
        args[2].u = COMPOSITOR_REAL_MAX;  /* bind(name u, interface s, version u, id n) */
    } else if (opcode == WL_SURFACE_DAMAGE_BUFFER && strcmp(pi->name, "wl_surface") == 0) {
        opcode = WL_SURFACE_DAMAGE;       /* buffer coords -> whole surface, always correct */
        args[0].i = 0; args[1].i = 0; args[2].i = INT32_MAX; args[3].i = INT32_MAX;
    }

    if (opcode == 0 && strcmp(pi->name, "wl_surface") == 0) surface_gone(proxy);   /* destroy */

    struct wl_proxy *ret = real_marshal_array_flags(proxy, opcode, iface, version, flags, args);

    /* bookkeeping after the request went out */
    if (strcmp(pi->name, "xdg_wm_base") == 0 && opcode == 2) {
        /* get_xdg_surface(id n, surface o) */
        if (!toplevel_surface) toplevel_surface = args[1].o;
        xs_remember(ret, args[1].o);
    } else if (strcmp(pi->name, "xdg_surface") == 0 && opcode == 2) {
        /* get_popup(id n, parent o, positioner o): this xdg_surface's wl_surface is a popup */
        popup_mark(xs_surface(proxy), 1);
    } else if (strcmp(pi->name, "xdg_surface") == 0 && opcode == 1) {
        popup_mark(xs_surface(proxy), 0);                     /* get_toplevel */
    } else if (strcmp(pi->name, "wl_subcompositor") == 0 && opcode == 1 && ret) {
        /* get_subsurface(id n, surface o, parent o) */
        pthread_mutex_lock(&sub_lock);
        for (int i = 0; i < MAX_SUB; i++)
            if (!subs[i].subsurface) {
                subs[i] = (struct sub){ret, args[1].o, args[2].o, 0, 0};
                break;
            }
        pthread_mutex_unlock(&sub_lock);
        if (debug) fprintf(stderr, "wlshim: subsurface %p of %p\n", args[1].o, args[2].o);
    } else if (strcmp(pi->name, "wl_subsurface") == 0 && (opcode == 0 || opcode == 1)) {
        pthread_mutex_lock(&sub_lock);
        struct sub *e = sub_by_subsurface(proxy);
        if (e && opcode == 1) { e->x = args[0].i; e->y = args[1].i; }   /* set_position */
        if (e && opcode == 0) memset(e, 0, sizeof *e);                   /* destroy */
        pthread_mutex_unlock(&sub_lock);
    } else if (strcmp(pi->name, "wl_surface") == 0 && opcode == 6 && !no_parent_commit) {
        /* commit of a subsurface: also commit its parents, so the new frame is
         * applied even if the compositor ignores set_desync */
        pthread_mutex_lock(&sub_lock);
        struct sub *e = sub_by_surface(proxy);
        struct wl_proxy *parent = e ? e->parent : NULL;
        pthread_mutex_unlock(&sub_lock);
        if (parent) {
            union wl_argument none[1];
            real_marshal_array_flags(parent, 6, NULL, proxy_version_raw(parent), 0, none);
        }
    }
    return ret;
}

static uint32_t proxy_version(struct wl_proxy *p) {
    init();
    if (!real_get_version) real_get_version = dlsym(lib, "wl_proxy_get_version");
    return real_get_version(p);
}

struct wl_proxy *wl_proxy_marshal_flags(struct wl_proxy *proxy, uint32_t opcode,
                                        const struct wl_interface *iface, uint32_t version,
                                        uint32_t flags, ...) {
    va_list ap;
    va_start(ap, flags);
    struct wl_proxy *r = marshal_va(proxy, opcode, iface, version, flags, ap);
    va_end(ap);
    return r;
}

struct wl_proxy *wl_proxy_marshal_constructor_versioned(struct wl_proxy *proxy, uint32_t opcode,
                                                        const struct wl_interface *iface,
                                                        uint32_t version, ...) {
    va_list ap;
    va_start(ap, version);
    struct wl_proxy *r = marshal_va(proxy, opcode, iface, version, 0, ap);
    va_end(ap);
    return r;
}

struct wl_proxy *wl_proxy_marshal_constructor(struct wl_proxy *proxy, uint32_t opcode,
                                              const struct wl_interface *iface, ...) {
    va_list ap;
    va_start(ap, iface);
    struct wl_proxy *r = marshal_va(proxy, opcode, iface, proxy_version(proxy), 0, ap);
    va_end(ap);
    return r;
}

void wl_proxy_marshal(struct wl_proxy *proxy, uint32_t opcode, ...) {
    va_list ap;
    va_start(ap, opcode);
    marshal_va(proxy, opcode, NULL, proxy_version(proxy), 0, ap);
    va_end(ap);
}

/* ---- registry events ---- */
typedef void (*global_fn)(void *, struct wl_proxy *, uint32_t, const char *, uint32_t);
typedef void (*global_remove_fn)(void *, struct wl_proxy *, uint32_t);
struct reg_wrap { void (**impl)(void); void *data; };

static void shim_global(void *data, struct wl_proxy *reg, uint32_t name, const char *iface, uint32_t ver) {
    struct reg_wrap *w = data;
    if (strcmp(iface, "wl_compositor") == 0 && ver < 4) {
        if (debug) fprintf(stderr, "wlshim: advertise wl_compositor v%u as v4\n", ver);
        ver = 4;
    }
    ((global_fn)w->impl[0])(w->data, reg, name, iface, ver);
}
static void shim_global_remove(void *data, struct wl_proxy *reg, uint32_t name) {
    struct reg_wrap *w = data;
    ((global_remove_fn)w->impl[1])(w->data, reg, name);
}
static void (*shim_registry_listener[2])(void) = {(void (*)(void))shim_global,
                                                  (void (*)(void))shim_global_remove};

/* ---- input ----
 * 1) Sailfish's compositor (old QtWayland) sends wl_pointer / wl_touch / wl_keyboard events
 *    only to the LAST such object a client created. Firefox creates its own after GTK's, so
 *    GTK never saw any input. Events arriving on a later ("secondary") object are mirrored
 *    to the first ("primary", GTK's) one, unless the primary receives events by itself.
 *    WLSHIM_NO_MIRROR=1 disables this.
 * 2) Events aimed at a subsurface go to its parent surface (to_root).
 * Listener data stays the app's own; original handlers are found by proxy. */
enum { K_POINTER, K_TOUCH, K_KEYBOARD };
#define MAX_IN 16
struct in_wrap { struct wl_proxy *proxy; void (**orig)(void); void (**ours)(void); void *data;
                 int kind; int32_t dx, dy; int32_t tdx[10], tdy[10];
                 /* popup taps: up to synthesize after the next frame / real up to swallow */
                 int synth_up[10], swallow_up[10]; uint32_t down_serial[10], down_time[10];
                 double up_due[10]; pthread_t thread; };
static struct in_wrap ins[MAX_IN];
static struct in_wrap *primary[3];
static int primary_live[3];
static struct in_wrap *in_find(struct wl_proxy *p) {
    for (int i = 0; i < MAX_IN; i++) if (ins[i].proxy == p) return &ins[i];
    return NULL;
}
#define FIX(v) ((v) * 256)   /* int surface coords -> wl_fixed_t */

/* call event `ev` on w's own listener, then mirror it to the primary listener if needed */
#define FWD(w, ev, T, ...) do {                                                        \
        struct in_wrap *pr_ = primary[(w)->kind];                                      \
        if (pr_ == (w) || !silent[(w)->kind] || primary_live[(w)->kind])                \
            ((T)(w)->orig[ev])((w)->data, (w)->proxy, __VA_ARGS__);                   \
        if (pr_ == (w)) primary_live[(w)->kind] = 1;                                   \
        else if (pr_ && !primary_live[(w)->kind] && !no_mirror)                        \
            ((T)pr_->orig[ev])(pr_->data, pr_->proxy, __VA_ARGS__);                    \
    } while (0)
#define FWD0(w, ev) do {                                                               \
        struct in_wrap *pr_ = primary[(w)->kind];                                      \
        if (pr_ == (w) || !silent[(w)->kind] || primary_live[(w)->kind])                \
            ((void (*)(void *, struct wl_proxy *))(w)->orig[ev])((w)->data, (w)->proxy); \
        if (pr_ == (w)) primary_live[(w)->kind] = 1;                                   \
        else if (pr_ && !primary_live[(w)->kind] && !no_mirror)                        \
            ((void (*)(void *, struct wl_proxy *))pr_->orig[ev])(pr_->data, pr_->proxy); \
    } while (0)

/* pointer (seat v3: enter, leave, motion, button, axis) */
typedef void (*p_enter_fn)(void *, struct wl_proxy *, uint32_t, struct wl_proxy *, int32_t, int32_t);
typedef void (*p_leave_fn)(void *, struct wl_proxy *, uint32_t, struct wl_proxy *);
typedef void (*p_motion_fn)(void *, struct wl_proxy *, uint32_t, int32_t, int32_t);
typedef void (*p_button_fn)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t);
typedef void (*p_axis_fn)(void *, struct wl_proxy *, uint32_t, uint32_t, int32_t);
static void p_enter(void *d, struct wl_proxy *p, uint32_t serial, struct wl_proxy *s, int32_t x, int32_t y) {
    struct in_wrap *w = in_find(p);
    int32_t dx, dy;
    struct wl_proxy *root = to_root(s, &dx, &dy);
    w->dx = dx; w->dy = dy;
    if (primary[K_POINTER]) { primary[K_POINTER]->dx = dx; primary[K_POINTER]->dy = dy; }
    if (debug) fprintf(stderr, "wlshim: pointer enter on %s %p\n", primary[K_POINTER] == w ? "primary" : "secondary", p);
    int32_t X = x + FIX(dx), Y = y + FIX(dy);
    FWD(w, 0, p_enter_fn, serial, root, X, Y);
}
static void p_leave(void *d, struct wl_proxy *p, uint32_t serial, struct wl_proxy *s) {
    struct in_wrap *w = in_find(p);
    int32_t dx, dy;
    struct wl_proxy *root = to_root(s, &dx, &dy);
    FWD(w, 1, p_leave_fn, serial, root);
}
static void p_motion(void *d, struct wl_proxy *p, uint32_t t, int32_t x, int32_t y) {
    struct in_wrap *w = in_find(p);
    int32_t X = x + FIX(w->dx), Y = y + FIX(w->dy);
    FWD(w, 2, p_motion_fn, t, X, Y);
}
static void p_button(void *d, struct wl_proxy *p, uint32_t serial, uint32_t t, uint32_t b, uint32_t st) {
    struct in_wrap *w = in_find(p);
    FWD(w, 3, p_button_fn, serial, t, b, st);
}
static void p_axis(void *d, struct wl_proxy *p, uint32_t t, uint32_t axis, int32_t v) {
    struct in_wrap *w = in_find(p);
    FWD(w, 4, p_axis_fn, t, axis, v);
}

/* touch: down, up, motion, frame, cancel */
typedef void (*t_down_fn)(void *, struct wl_proxy *, uint32_t, uint32_t, struct wl_proxy *, int32_t, int32_t, int32_t);
typedef void (*t_up_fn)(void *, struct wl_proxy *, uint32_t, uint32_t, int32_t);
typedef void (*t_motion_fn)(void *, struct wl_proxy *, uint32_t, int32_t, int32_t, int32_t);
typedef void (*t_frame_fn)(void *, struct wl_proxy *);
static void t_down(void *d, struct wl_proxy *p, uint32_t serial, uint32_t t, struct wl_proxy *s,
                   int32_t id, int32_t x, int32_t y) {
    struct in_wrap *w = in_find(p);
    int32_t dx, dy;
    struct wl_proxy *root = to_root(s, &dx, &dy);
    if (debug) fprintf(stderr, "wlshim: touch down id %d on %s %p\n", id, primary[K_TOUCH] == w ? "primary" : "secondary", p);
    int slot = id >= 0 && id < 10 ? id : 0;
    w->tdx[slot] = dx; w->tdy[slot] = dy;
    if (!no_popup_tap && is_popup(root)) {
        if (debug) fprintf(stderr, "wlshim: touch on popup %p -> tap (up after frame)\n", root);
        w->synth_up[slot] = 1; w->swallow_up[slot] = 0;
        w->down_serial[slot] = serial; w->down_time[slot] = t;
    }
    int32_t X = x + FIX(dx), Y = y + FIX(dy);
    FWD(w, 0, t_down_fn, serial, t, root, id, X, Y);
}
static void t_up(void *d, struct wl_proxy *p, uint32_t serial, uint32_t t, int32_t id) {
    struct in_wrap *w = in_find(p);
    int slot = id >= 0 && id < 10 ? id : 0;
    if (w->swallow_up[slot]) { w->swallow_up[slot] = 0; return; }   /* we already sent it */
    w->synth_up[slot] = 0;
    FWD(w, 1, t_up_fn, serial, t, id);
}
static void t_motion(void *d, struct wl_proxy *p, uint32_t t, int32_t id, int32_t x, int32_t y) {
    struct in_wrap *w = in_find(p);
    int slot = id >= 0 && id < 10 ? id : 0;
    int32_t X = x + FIX(w->tdx[slot]), Y = y + FIX(w->tdy[slot]);
    FWD(w, 2, t_motion_fn, t, id, X, Y);
}
/* The missing up for a popup tap must not be delivered in the same dispatch as the
 * down (Firefox drops it then): it is scheduled POPUP_UP_DELAY s later and sent from
 * wl_display_flush() on the thread that dispatches touch events (GTK main loop). */
#define POPUP_UP_DELAY 0.08
static double now_s(void);
static void t_frame(void *d, struct wl_proxy *p) {
    struct in_wrap *w = in_find(p);
    FWD0(w, 3);
    for (int slot = 0; slot < 10; slot++)
        if (w->synth_up[slot] == 1) {
            w->synth_up[slot] = 2;                       /* 2 = scheduled */
            w->up_due[slot] = now_s() + POPUP_UP_DELAY;
            w->thread = pthread_self();
        }
}
static void popup_ups_due(void) {
    for (int i = 0; i < MAX_IN; i++) {
        struct in_wrap *w = &ins[i];
        if (!w->proxy || w->kind != K_TOUCH || !pthread_equal(w->thread, pthread_self())) continue;
        for (int slot = 0; slot < 10; slot++) {
            if (w->synth_up[slot] != 2 || now_s() < w->up_due[slot]) continue;
            w->synth_up[slot] = 0;
            w->swallow_up[slot] = 1;
            uint32_t serial = w->down_serial[slot] + 1, t = w->down_time[slot] + 80;
            if (debug) fprintf(stderr, "wlshim: synthetic touch up id %d\n", slot);
            FWD(w, 1, t_up_fn, serial, t, slot);
            FWD0(w, 3);
        }
    }
}
static void t_cancel(void *d, struct wl_proxy *p) { struct in_wrap *w = in_find(p); FWD0(w, 4); }

/* keyboard: keymap (not mirrored: the primary gets its own; it carries an fd),
 * enter, leave, key, modifiers, repeat_info */
typedef void (*k_enter_fn)(void *, struct wl_proxy *, uint32_t, struct wl_proxy *, void *);
typedef void (*k_leave_fn)(void *, struct wl_proxy *, uint32_t, struct wl_proxy *);
typedef void (*k_key_fn)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t);
typedef void (*k_mods_fn)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
typedef void (*k_repeat_fn)(void *, struct wl_proxy *, int32_t, int32_t);
/* Keyboard focus and menus: when a finger lands on a menu, Sailfish's compositor moves
 * keyboard focus from the window to the menu (leave window, enter menu). GTK reports the
 * window's focus-out and Firefox closes all menus - before the tap arrives. So focus moves
 * between a window and its own menus are hidden: a leave is held back while a menu is open
 * (KB_LEAVE_HOLD s) and dropped if the next enter goes to a menu; enter/leave of menus and
 * the window's re-enter after the menu are swallowed. WLSHIM_NO_MENU_FOCUS_FIX=1 disables. */
#define KB_LEAVE_HOLD 0.05
static int kb_hidden;                 /* GTK still believes the window has focus */
static struct { int pending; struct in_wrap *w; uint32_t serial; struct wl_proxy *surface; double due; } kb_leave;
static int popup_open(void) {
    int r = 0;
    pthread_mutex_lock(&xs_lock);
    for (int i = 0; i < MAX_XS; i++) if (xss[i].surface && xss[i].popup) { r = 1; break; }
    pthread_mutex_unlock(&xs_lock);
    return r;
}
static double now_s(void);
static void kb_flush_leave(void) {           /* deliver a held-back leave */
    if (!kb_leave.pending) return;
    kb_leave.pending = 0;
    struct in_wrap *w = kb_leave.w;
    if (debug) fprintf(stderr, "wlshim: keyboard leave delivered (no menu focus followed)\n");
    FWD(w, 2, k_leave_fn, kb_leave.serial, kb_leave.surface);
}
static void kb_leave_due(void) { if (kb_leave.pending && now_s() >= kb_leave.due) kb_flush_leave(); }

static void k_enter(void *d, struct wl_proxy *p, uint32_t serial, struct wl_proxy *s, void *keys) {
    struct in_wrap *w = in_find(p);
    int32_t dx, dy;
    struct wl_proxy *root = to_root(s, &dx, &dy);
    if (!no_menu_focus_fix) {
        if (is_popup(root)) {                    /* focus to a menu: keep it on the window */
            if (debug) fprintf(stderr, "wlshim: keyboard focus to menu hidden\n");
            kb_leave.pending = 0;
            kb_hidden = 1;
            return;
        }
        if (kb_leave.pending && kb_leave.surface == root) {   /* leave+enter same window: no-op */
            kb_leave.pending = 0;
            return;
        }
        kb_flush_leave();
        if (kb_hidden && root == toplevel_surface) {          /* back from the menu */
            kb_hidden = 0;
            if (debug) fprintf(stderr, "wlshim: keyboard re-enter after menu hidden\n");
            return;
        }
        kb_hidden = 0;
    }
    FWD(w, 1, k_enter_fn, serial, root, keys);
}
static void k_leave(void *d, struct wl_proxy *p, uint32_t serial, struct wl_proxy *s) {
    struct in_wrap *w = in_find(p);
    int32_t dx, dy;
    struct wl_proxy *root = to_root(s, &dx, &dy);
    if (!no_menu_focus_fix) {
        if (is_popup(root) || !root) return;     /* GTK never saw the menu get focus */
        if (popup_open()) {                      /* maybe the focus is going to the menu */
            kb_leave.pending = 1; kb_leave.w = w; kb_leave.serial = serial;
            kb_leave.surface = root; kb_leave.due = now_s() + KB_LEAVE_HOLD;
            return;
        }
        kb_hidden = 0;
    }
    FWD(w, 2, k_leave_fn, serial, root);
}
static void k_key(void *d, struct wl_proxy *p, uint32_t serial, uint32_t t, uint32_t key, uint32_t st) {
    struct in_wrap *w = in_find(p);
    FWD(w, 3, k_key_fn, serial, t, key, st);
}
static void k_mods(void *d, struct wl_proxy *p, uint32_t serial, uint32_t a, uint32_t b, uint32_t c, uint32_t g) {
    struct in_wrap *w = in_find(p);
    FWD(w, 4, k_mods_fn, serial, a, b, c, g);
}
static void k_repeat(void *d, struct wl_proxy *p, int32_t rate, int32_t delay) {
    struct in_wrap *w = in_find(p);
    FWD(w, 5, k_repeat_fn, rate, delay);
}

/* ---- debug: synthetic taps (WLSHIM_FAKETAP="x,y;x,y" surface coords, after
 * WLSHIM_FAKETAP_DELAY s (default 15), one every 4 s), injected into the primary
 * (GTK) touch listener from wl_display_flush() on the thread that owns it ---- */
#include <time.h>
static pthread_t ft_thread;
static int ft_count, ft_next = -1;
static int32_t ft_xy[16][2];
static int ft_popup[16];          /* "p:x,y" = coordinates inside the newest popup (menu) */
static double ft_at, ft_up_at;    /* up is sent WLSHIM_FAKETAP_HOLD ms after down (default 80) */
static int ft_down;               /* a fake finger is down, waiting for its up */
static struct wl_proxy *ft_surf;

static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static void ft_init(void) {
    const char *s = getenv("WLSHIM_FAKETAP");
    if (!s) return;
    while (*s && ft_count < 16) {
        int x, y, n = 0, pop = 0;
        if (s[0] == 'p' && s[1] == ':') { pop = 1; s += 2; }
        if (sscanf(s, "%d,%d%n", &x, &y, &n) != 2) break;
        ft_xy[ft_count][0] = x; ft_xy[ft_count][1] = y; ft_popup[ft_count] = pop; ft_count++;
        s += n;
        while (*s == ';' || *s == ' ') s++;
    }
    const char *d = getenv("WLSHIM_FAKETAP_DELAY");
    ft_at = now_s() + (d ? atof(d) : 15.0);
    ft_next = 0;
}

static void ft_maybe_tap(void) {
    struct in_wrap *pr = primary[K_TOUCH];
    if (!pr || !pthread_equal(pthread_self(), ft_thread)) return;
    static uint32_t serial = 900000, ms = 1;
    static int ft_surf_is_popup;
    /* WLSHIM_FAKETAP_VIA=secondary: inject through the app's own (secondary) wl_touch and our
     * wrappers, exactly the path real touches take (mirroring, popup up synthesis) */
    struct in_wrap *sec = NULL;
    const char *via = getenv("WLSHIM_FAKETAP_VIA");
    if (via && !strcmp(via, "secondary"))
        for (int i = 0; i < MAX_IN; i++)
            if (ins[i].proxy && ins[i].kind == K_TOUCH && &ins[i] != pr) { sec = &ins[i]; break; }
    if (ft_down) {                                   /* finger is down: time to lift it? */
        if (now_s() < ft_up_at) return;
        const char *h = getenv("WLSHIM_FAKETAP_HOLD");
        ft_down = 0;
        if (sec) {
            /* real-like: like Sailfish's compositor, no up at all for popup touches */
            if (ft_surf_is_popup) { fprintf(stderr, "wlshim: FAKE TAP (no up: popup, like compositor)\n"); return; }
            fprintf(stderr, "wlshim: FAKE TAP up (via secondary)\n");
            t_up(sec->data, sec->proxy, serial++, ms + (h ? atoi(h) : 80), 0);
            t_frame(sec->data, sec->proxy);
            return;
        }
        fprintf(stderr, "wlshim: FAKE TAP up\n");
        ((t_up_fn)pr->orig[1])(pr->data, pr->proxy, serial++, ms + (h ? atoi(h) : 80), 0);
        ((t_frame_fn)pr->orig[3])(pr->data, pr->proxy);
        return;
    }
    if (ft_next < 0 || ft_next >= ft_count || !toplevel_surface || now_s() < ft_at) return;
    ft_surf = toplevel_surface;
    if (ft_popup[ft_next]) {
        ft_surf = last_popup;
        if (!ft_surf) { fprintf(stderr, "wlshim: FAKE TAP #%d: no popup open\n", ft_next); ft_next++; return; }
    }
    ms += 4000;
    int32_t x = ft_xy[ft_next][0], y = ft_xy[ft_next][1];
    fprintf(stderr, "wlshim: FAKE TAP #%d at %d,%d on %s %p\n", ft_next, x, y,
            ft_popup[ft_next] ? "popup" : "toplevel", ft_surf);
    ft_surf_is_popup = ft_popup[ft_next];
    if (sec && ft_surf_is_popup) {
        struct in_wrap *ksec = NULL;
        for (int i = 0; i < MAX_IN; i++)
            if (ins[i].proxy && ins[i].kind == K_KEYBOARD && &ins[i] != primary[K_KEYBOARD]) { ksec = &ins[i]; break; }
        if (ksec) {
            static struct { size_t size, alloc; void *data; } empty;
            fprintf(stderr, "wlshim: FAKE keyboard focus window -> menu (like compositor)\n");
            k_leave(ksec->data, ksec->proxy, serial++, toplevel_surface);
            k_enter(ksec->data, ksec->proxy, serial++, ft_surf, &empty);
        }
    }
    if (sec) {
        t_down(sec->data, sec->proxy, serial++, ms, ft_surf, 0, FIX(x), FIX(y));
        t_frame(sec->data, sec->proxy);
    } else {
        ((t_down_fn)pr->orig[0])(pr->data, pr->proxy, serial++, ms, ft_surf, 0, FIX(x), FIX(y));
        ((t_frame_fn)pr->orig[3])(pr->data, pr->proxy);
    }
    const char *h = getenv("WLSHIM_FAKETAP_HOLD");
    ft_down = 1;
    ft_up_at = now_s() + (h ? atoi(h) : 80) / 1000.0;
    ft_next++;
    ft_at = now_s() + 4.0;
}

int wl_display_flush(struct wl_proxy *display) {
    static int (*real)(struct wl_proxy *);
    init();
    if (!real) real = dlsym(lib, "wl_display_flush");
    popup_ups_due();
    kb_leave_due();
    ft_maybe_tap();
    return real(display);
}

static int wrap_input(struct wl_proxy *proxy, void (**impl)(void), void *data, int kind) {
    static const char *kname[] = {"wl_pointer", "wl_touch", "wl_keyboard"};
    int n = real_get_interface(proxy)->event_count;
    struct in_wrap *w = NULL;
    for (int i = 0; i < MAX_IN; i++) if (!ins[i].proxy) { w = &ins[i]; break; }
    if (!w) return real_add_listener(proxy, impl, data);
    w->proxy = proxy; w->orig = impl; w->data = data; w->kind = kind;
    w->ours = malloc(sizeof(void (*)(void)) * n);
    memcpy(w->ours, impl, sizeof(void (*)(void)) * n);   /* unknown events: app's own handlers */
#define SET(i, f) do { if ((i) < n) w->ours[i] = (void (*)(void))(f); } while (0)
    if (kind == K_POINTER) { SET(0, p_enter); SET(1, p_leave); SET(2, p_motion); SET(3, p_button); SET(4, p_axis); }
    if (kind == K_TOUCH)   { SET(0, t_down); SET(1, t_up); SET(2, t_motion); SET(3, t_frame); SET(4, t_cancel); }
    if (kind == K_KEYBOARD){ SET(1, k_enter); SET(2, k_leave); SET(3, k_key); SET(4, k_mods); SET(5, k_repeat); }
#undef SET
    if (!primary[kind]) {
        primary[kind] = w;
        if (kind == K_TOUCH) { ft_thread = pthread_self(); ft_init(); }
    }
    if (debug) fprintf(stderr, "wlshim: %s %p is %s\n", kname[kind], proxy, primary[kind] == w ? "primary" : "secondary (mirrored)");
    return real_add_listener(proxy, w->ours, data);
}

int wl_proxy_add_listener(struct wl_proxy *proxy, void (**impl)(void), void *data) {
    init();
    const char *name = real_get_interface(proxy)->name;
    if (!no_input_redirect) {
        if (strcmp(name, "wl_pointer") == 0) return wrap_input(proxy, impl, data, K_POINTER);
        if (strcmp(name, "wl_touch") == 0) return wrap_input(proxy, impl, data, K_TOUCH);
        if (strcmp(name, "wl_keyboard") == 0) return wrap_input(proxy, impl, data, K_KEYBOARD);
    }
    if (strcmp(name, "wl_registry") == 0) {
        struct reg_wrap *w = malloc(sizeof *w);   /* lives as long as the registry */
        w->impl = impl;
        w->data = data;
        return real_add_listener(proxy, shim_registry_listener, w);
    }
    return real_add_listener(proxy, impl, data);
}
