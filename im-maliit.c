/*
 * im-maliit: GTK3 input-method module that connects GTK apps (desktop Firefox) to the
 * Sailfish OS on-screen keyboard (Maliit server, peer-to-peer D-Bus).
 *
 *   focus_in  -> activateContext, updateWidgetInformation(focusState=true), showInputMethod
 *   focus_out -> updateWidgetInformation(focusState=false), hideInputMethod
 *   server -> commitString / updatePreedit  => GtkIMContext "commit" / preedit signals
 *   server -> keyEvent (Backspace, Return, arrows ...) => synthesized GDK key events
 *
 * Load: GTK_IM_MODULE=maliit GTK_IM_MODULE_FILE=<dir>/immodules.cache
 * Debug: IM_MALIIT_DEBUG=1
 */
#include <gtk/gtk.h>
#include <gtk/gtkimmodule.h>
#include <gio/gio.h>
#include <string.h>

#define SERVER_PATH "/com/meego/inputmethod/uiserver1"
#define SERVER_IFACE "com.meego.inputmethod.uiserver1"
#define CLIENT_PATH "/com/meego/inputmethod/inputcontext"

static gboolean debug;
#define DBG(...) do { if (debug) { g_printerr("im-maliit: " __VA_ARGS__); g_printerr("\n"); } } while (0)

/* ------------------------------------------------------------------ context type */
typedef struct {
    GtkIMContext parent;
    GdkWindow *client_window;
    gchar *preedit;
    gint preedit_cursor;
    gboolean has_focus;
} MaliitIMContext;
typedef struct { GtkIMContextClass parent_class; } MaliitIMContextClass;

static GType maliit_type;
#define MALIIT_CTX(o) ((MaliitIMContext *)(o))

static MaliitIMContext *active;      /* context that has focus (receives keyboard text) */
static GDBusConnection *conn;        /* peer-to-peer connection to maliit-server */
static gboolean connecting;

/* ------------------------------------------------------------------ server calls */
static void call_server(const char *method, GVariant *params) {
    if (!conn) { if (params) g_variant_unref(g_variant_ref_sink(params)); return; }
    DBG("-> %s", method);
    g_dbus_connection_call(conn, NULL, SERVER_PATH, SERVER_IFACE, method, params, NULL,
                           G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}

static void send_widget_info(gboolean focus, gboolean focus_changed) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&b, "{sv}", "focusState", g_variant_new_boolean(focus));
    if (focus) {
        g_variant_builder_add(&b, "{sv}", "contentType", g_variant_new_int32(0));     /* free text */
        g_variant_builder_add(&b, "{sv}", "inputMethodHints", g_variant_new_int32(0));
        g_variant_builder_add(&b, "{sv}", "correctionEnabled", g_variant_new_boolean(TRUE));
        g_variant_builder_add(&b, "{sv}", "predictionEnabled", g_variant_new_boolean(TRUE));
        g_variant_builder_add(&b, "{sv}", "autocapitalizationEnabled", g_variant_new_boolean(TRUE));
        g_variant_builder_add(&b, "{sv}", "hiddenText", g_variant_new_boolean(FALSE));
        g_variant_builder_add(&b, "{sv}", "surroundingText", g_variant_new_string(""));
        g_variant_builder_add(&b, "{sv}", "cursorPosition", g_variant_new_int32(0));
        g_variant_builder_add(&b, "{sv}", "anchorPosition", g_variant_new_int32(0));
        g_variant_builder_add(&b, "{sv}", "hasSelection", g_variant_new_boolean(FALSE));
    }
    call_server("updateWidgetInformation", g_variant_new("(a{sv}b)", &b, focus_changed));
}

static void show_keyboard(void) {
    if (!conn) return;
    call_server("activateContext", NULL);
    send_widget_info(TRUE, TRUE);
    call_server("showInputMethod", NULL);
}

static void hide_keyboard(void) {
    if (!conn) return;
    send_widget_info(FALSE, TRUE);
    call_server("hideInputMethod", NULL);
}

/* ------------------------------------------------------------------ text to GTK */
static void set_preedit(MaliitIMContext *c, const char *text, gint cursor) {
    gboolean had = c->preedit && *c->preedit, has = text && *text;
    g_free(c->preedit);
    c->preedit = g_strdup(text ? text : "");
    c->preedit_cursor = cursor;
    if (!had && has) g_signal_emit_by_name(c, "preedit-start");
    if (had || has) g_signal_emit_by_name(c, "preedit-changed");
    if (had && !has) g_signal_emit_by_name(c, "preedit-end");
}

static void commit(MaliitIMContext *c, const char *text) {
    set_preedit(c, "", 0);
    if (text && *text) g_signal_emit_by_name(c, "commit", text);
}

/* Qt key code -> GDK keyval */
static guint qt_to_keyval(gint k) {
    switch (k) {
    case 0x01000000: return GDK_KEY_Escape;
    case 0x01000001: return GDK_KEY_Tab;
    case 0x01000003: return GDK_KEY_BackSpace;
    case 0x01000004: return GDK_KEY_Return;
    case 0x01000005: return GDK_KEY_KP_Enter;
    case 0x01000007: return GDK_KEY_Delete;
    case 0x01000010: return GDK_KEY_Home;
    case 0x01000011: return GDK_KEY_End;
    case 0x01000012: return GDK_KEY_Left;
    case 0x01000013: return GDK_KEY_Up;
    case 0x01000014: return GDK_KEY_Right;
    case 0x01000015: return GDK_KEY_Down;
    case 0x01000016: return GDK_KEY_Page_Up;
    case 0x01000017: return GDK_KEY_Page_Down;
    case 0x20: return GDK_KEY_space;
    default: return 0;
    }
}

static void synth_key(MaliitIMContext *c, guint keyval, gboolean press) {
    if (!c->client_window) return;
    GdkDisplay *dpy = gdk_window_get_display(c->client_window);
    GdkEvent *ev = gdk_event_new(press ? GDK_KEY_PRESS : GDK_KEY_RELEASE);
    ev->key.window = g_object_ref(gdk_window_get_toplevel(c->client_window));
    ev->key.send_event = TRUE;
    ev->key.time = GDK_CURRENT_TIME;
    ev->key.keyval = keyval;
    GdkKeymapKey *keys = NULL;
    gint n = 0;
    if (gdk_keymap_get_entries_for_keyval(gdk_keymap_get_for_display(dpy), keyval, &keys, &n) && n > 0) {
        ev->key.hardware_keycode = keys[0].keycode;
        ev->key.group = keys[0].group;
    }
    g_free(keys);
    GdkSeat *seat = gdk_display_get_default_seat(dpy);
    if (seat) gdk_event_set_device(ev, gdk_seat_get_keyboard(seat));
    gdk_event_put(ev);
    gdk_event_free(ev);
}

/* ------------------------------------------------------------------ client object (server calls us) */
static const char client_xml[] =
    "<node><interface name='com.meego.inputmethod.inputcontext1'>"
    " <method name='activationLostEvent'/>"
    " <method name='imInitiatedHide'/>"
    " <method name='commitString'><arg type='s'/><arg type='i'/><arg type='i'/><arg type='i'/></method>"
    " <method name='updatePreedit'><arg type='s'/><arg type='a(iii)'/><arg type='i'/><arg type='i'/><arg type='i'/></method>"
    " <method name='keyEvent'><arg type='i'/><arg type='i'/><arg type='i'/><arg type='s'/><arg type='b'/><arg type='i'/><arg type='y'/></method>"
    " <method name='updateInputMethodArea'><arg type='i'/><arg type='i'/><arg type='i'/><arg type='i'/></method>"
    " <method name='setGlobalCorrectionEnabled'><arg type='b'/></method>"
    " <method name='setRedirectKeys'><arg type='b'/></method>"
    " <method name='setDetectableAutoRepeat'><arg type='b'/></method>"
    " <method name='setSelection'><arg type='i'/><arg type='i'/></method>"
    " <method name='setLanguage'><arg type='s'/></method>"
    " <method name='copy'/><method name='paste'/>"
    " <method name='getPreeditRectangle'><arg type='i' direction='out'/><arg type='i' direction='out'/>"
    "  <arg type='i' direction='out'/><arg type='i' direction='out'/><arg type='b' direction='out'/></method>"
    " <method name='selection'><arg type='b' direction='out'/><arg type='s' direction='out'/></method>"
    " <method name='notifyExtendedAttributeChanged'><arg type='i'/><arg type='s'/><arg type='s'/><arg type='s'/><arg type='v'/></method>"
    " <method name='pluginSettingsLoaded'><arg type='a(ssssva(ssvssv))'/></method>"
    "</interface></node>";

static void on_client_call(GDBusConnection *c, const gchar *sender, const gchar *path, const gchar *iface,
                           const gchar *method, GVariant *p, GDBusMethodInvocation *inv, gpointer ud) {
    DBG("<- %s %s", method, g_variant_print(p, FALSE));
    if (!strcmp(method, "commitString")) {
        const gchar *s; gint a, b, cur;
        g_variant_get(p, "(&siii)", &s, &a, &b, &cur);
        if (active) commit(active, s);
    } else if (!strcmp(method, "updatePreedit")) {
        const gchar *s; GVariantIter *it; gint a, b, cur;
        g_variant_get(p, "(&sa(iii)iii)", &s, &it, &a, &b, &cur);
        g_variant_iter_free(it);
        if (active) set_preedit(active, s, cur < 0 ? (gint)g_utf8_strlen(s, -1) : cur);
    } else if (!strcmp(method, "keyEvent")) {
        gint type, key, mods, count; const gchar *text; gboolean rep; guchar req;
        g_variant_get(p, "(iii&sbiy)", &type, &key, &mods, &text, &rep, &count, &req);
        guint kv = qt_to_keyval(key);
        if (active) {
            if (kv) {
                if (active->preedit && *active->preedit && type == 6) commit(active, active->preedit);
                synth_key(active, kv, type == 6);            /* QEvent::KeyPress = 6 */
            } else if (type == 6 && text && *text) {
                commit(active, text);
            }
        }
    } else if (!strcmp(method, "getPreeditRectangle")) {
        g_dbus_method_invocation_return_value(inv, g_variant_new("(iiiib)", 0, 0, 0, 0, FALSE));
        return;
    } else if (!strcmp(method, "selection")) {
        g_dbus_method_invocation_return_value(inv, g_variant_new("(bs)", FALSE, ""));
        return;
    }
    g_dbus_method_invocation_return_value(inv, NULL);
}

static const GDBusInterfaceVTable client_vtable = {on_client_call, NULL, NULL};

static void connect_server(void) {
    if (conn || connecting) return;
    connecting = TRUE;
    GError *err = NULL;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (!bus) { DBG("no session bus: %s", err->message); g_clear_error(&err); connecting = FALSE; return; }
    GVariant *r = g_dbus_connection_call_sync(bus, "org.maliit.server", "/org/maliit/server/address",
                                              "org.freedesktop.DBus.Properties", "Get",
                                              g_variant_new("(ss)", "org.maliit.Server.Address", "address"),
                                              G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &err);
    g_object_unref(bus);
    if (!r) { DBG("no maliit address: %s", err->message); g_clear_error(&err); connecting = FALSE; return; }
    GVariant *v; g_variant_get(r, "(v)", &v);
    gchar *addr = g_variant_dup_string(v, NULL);
    g_variant_unref(v); g_variant_unref(r);
    DBG("connecting to %s", addr);
    conn = g_dbus_connection_new_for_address_sync(addr, G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT,
                                                  NULL, NULL, &err);
    g_free(addr);
    if (!conn) { DBG("connect failed: %s", err->message); g_clear_error(&err); connecting = FALSE; return; }
    GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(client_xml, &err);
    if (!info) { DBG("xml: %s", err->message); g_clear_error(&err); }
    else {
        g_dbus_connection_register_object(conn, CLIENT_PATH, info->interfaces[0], &client_vtable,
                                          NULL, NULL, &err);
        if (err) { DBG("register: %s", err->message); g_clear_error(&err); }
        g_dbus_node_info_unref(info);
    }
    connecting = FALSE;
    DBG("connected");
}

/* ------------------------------------------------------------------ GtkIMContext vfuncs */
static void ctx_set_client_window(GtkIMContext *ctx, GdkWindow *w) {
    MaliitIMContext *c = MALIIT_CTX(ctx);
    if (c->client_window) g_object_unref(c->client_window);
    c->client_window = w ? g_object_ref(w) : NULL;
}

static void ctx_focus_in(GtkIMContext *ctx) {
    MaliitIMContext *c = MALIIT_CTX(ctx);
    DBG("focus_in %p", ctx);
    c->has_focus = TRUE;
    active = c;
    connect_server();
    show_keyboard();
}

static void ctx_focus_out(GtkIMContext *ctx) {
    MaliitIMContext *c = MALIIT_CTX(ctx);
    DBG("focus_out %p", ctx);
    c->has_focus = FALSE;
    if (c->preedit && *c->preedit) commit(c, c->preedit);
    if (active == c) { active = NULL; hide_keyboard(); }
}

static void ctx_reset(GtkIMContext *ctx) {
    MaliitIMContext *c = MALIIT_CTX(ctx);
    set_preedit(c, "", 0);
    if (active == c) call_server("reset", NULL);
}

static void ctx_get_preedit_string(GtkIMContext *ctx, gchar **str, PangoAttrList **attrs, gint *cursor) {
    MaliitIMContext *c = MALIIT_CTX(ctx);
    const char *s = c->preedit ? c->preedit : "";
    if (str) *str = g_strdup(s);
    if (attrs) {
        *attrs = pango_attr_list_new();
        if (*s) {
            PangoAttribute *u = pango_attr_underline_new(PANGO_UNDERLINE_SINGLE);
            u->start_index = 0; u->end_index = strlen(s);
            pango_attr_list_insert(*attrs, u);
        }
    }
    if (cursor) *cursor = c->preedit_cursor;
}

static gboolean ctx_filter_keypress(GtkIMContext *ctx, GdkEventKey *ev) {
    /* hardware keys: let the app handle them, but plain characters are committed so
     * apps that rely on IM commits (Firefox) get text from physical keyboards too */
    if (ev->send_event) return FALSE;      /* our own synthesized keys */
    if (ev->type != GDK_KEY_PRESS) return FALSE;
    if (ev->state & (GDK_CONTROL_MASK | GDK_MOD1_MASK | GDK_SUPER_MASK)) return FALSE;
    gunichar u = gdk_keyval_to_unicode(ev->keyval);
    if (u >= 0x20 && u != 0x7f) {
        gchar buf[8] = {0};
        g_unichar_to_utf8(u, buf);
        g_signal_emit_by_name(ctx, "commit", buf);
        return TRUE;
    }
    return FALSE;
}

static void ctx_finalize(GObject *o) {
    MaliitIMContext *c = MALIIT_CTX(o);
    if (active == c) active = NULL;
    if (c->client_window) g_object_unref(c->client_window);
    g_free(c->preedit);
    G_OBJECT_CLASS(g_type_class_peek_parent(G_OBJECT_GET_CLASS(o)))->finalize(o);
}

static void ctx_class_init(MaliitIMContextClass *k) {
    GtkIMContextClass *ic = GTK_IM_CONTEXT_CLASS(k);
    ic->set_client_window = ctx_set_client_window;
    ic->focus_in = ctx_focus_in;
    ic->focus_out = ctx_focus_out;
    ic->reset = ctx_reset;
    ic->get_preedit_string = ctx_get_preedit_string;
    ic->filter_keypress = ctx_filter_keypress;
    G_OBJECT_CLASS(k)->finalize = ctx_finalize;
}

static void ctx_init(MaliitIMContext *c) { c->preedit = g_strdup(""); }

/* ------------------------------------------------------------------ module entry points */
static const GtkIMContextInfo info = {"maliit", "Maliit (Sailfish OS keyboard)", "gtk30", "", "*"};
static const GtkIMContextInfo *info_list[] = {&info};

G_MODULE_EXPORT void im_module_init(GTypeModule *module) {
    debug = g_getenv("IM_MALIIT_DEBUG") != NULL;
    static const GTypeInfo ti = {
        sizeof(MaliitIMContextClass), NULL, NULL, (GClassInitFunc)ctx_class_init, NULL, NULL,
        sizeof(MaliitIMContext), 0, (GInstanceInitFunc)ctx_init, NULL};
    maliit_type = g_type_module_register_type(module, GTK_TYPE_IM_CONTEXT, "MaliitIMContext", &ti, 0);
    DBG("module loaded");
}
G_MODULE_EXPORT void im_module_exit(void) {}
G_MODULE_EXPORT void im_module_list(const GtkIMContextInfo ***contexts, int *n) {
    *contexts = info_list;
    *n = 1;
}
G_MODULE_EXPORT GtkIMContext *im_module_create(const gchar *id) {
    if (!strcmp(id, "maliit")) return GTK_IM_CONTEXT(g_object_new(maliit_type, NULL));
    return NULL;
}
