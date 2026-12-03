"""GTK3 input probe (no headers, ctypes): a window with one big button; every GDK event
the window receives is printed, and button clicks too.
LD_LIBRARY_PATH=~/opt/firefox-libs/lib python3 gtkinput.py [seconds]"""
import ctypes as C, sys, time

gtk = C.CDLL("libgtk-3.so.0")
gobj = C.CDLL("libgobject-2.0.so.0")
gdk = C.CDLL("libgdk-3.so.0")
for f, r in (("gtk_window_new", C.c_void_p), ("gtk_button_new_with_label", C.c_void_p)):
    getattr(gtk, f).restype = r
gtk.gtk_button_new_with_label.argtypes = [C.c_char_p]
gtk.gtk_container_add.argtypes = [C.c_void_p, C.c_void_p]
gtk.gtk_widget_show_all.argtypes = [C.c_void_p]
gtk.gtk_widget_add_events.argtypes = [C.c_void_p, C.c_int]
gtk.gtk_window_set_title.argtypes = [C.c_void_p, C.c_char_p]
gtk.gtk_main_iteration_do.argtypes = [C.c_int]
gobj.g_signal_connect_data.argtypes = [C.c_void_p, C.c_char_p, C.c_void_p, C.c_void_p, C.c_void_p, C.c_int]
gdk.gdk_event_get_event_type.argtypes = [C.c_void_p]

NAMES = {3: "MOTION", 4: "BUTTON_PRESS", 7: "BUTTON_RELEASE", 10: "ENTER", 11: "LEAVE",
         12: "FOCUS_CHANGE", 13: "CONFIGURE", 14: "MAP", 37: "TOUCH_BEGIN", 38: "TOUCH_UPDATE",
         39: "TOUCH_END", 40: "TOUCH_CANCEL", 2: "EXPOSE", 8: "KEY_PRESS"}

EVENT_CB = C.CFUNCTYPE(C.c_int, C.c_void_p, C.c_void_p, C.c_void_p)
CLICK_CB = C.CFUNCTYPE(None, C.c_void_p, C.c_void_p)


def on_event(widget, event, data):
    t = gdk.gdk_event_get_event_type(event)
    if t not in (2, 13):
        print("event", NAMES.get(t, t), flush=True)
    return 0


def on_click(widget, data):
    print("*** CLICKED ***", flush=True)


ev_cb, click_cb = EVENT_CB(on_event), CLICK_CB(on_click)
print("init", gtk.gtk_init_check(None, None), flush=True)
w = gtk.gtk_window_new(0)
gtk.gtk_window_set_title(w, b"GTK input probe")
b = gtk.gtk_button_new_with_label(b"TAP ME (GTK)")
gtk.gtk_container_add(w, b)
ALL = 0x3FFFFFE | (1 << 22)   # GDK_ALL_EVENTS_MASK incl. touch
gtk.gtk_widget_add_events(w, ALL)
gobj.g_signal_connect_data(w, b"event", ev_cb, None, None, 0)
gobj.g_signal_connect_data(b, b"clicked", click_cb, None, None, 0)
gtk.gtk_widget_show_all(w)
end = time.time() + float(sys.argv[1] if len(sys.argv) > 1 else 60)
while time.time() < end:
    gtk.gtk_main_iteration_do(0)
    time.sleep(0.01)
print("done", flush=True)
