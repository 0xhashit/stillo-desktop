"""Guest-side clients for ./vm/check-interop. Each subcommand behaves like an ordinary app and
prints what it received, so the check can compare it with what the person chose.

  share            ScreenCast portal: choose a screen, record 20 frames, stop sharing
  pick [PATH]      FileChooser portal, as a sandboxed app would: print the chosen URI
  qt-pick          Qt file dialog (the platform theme decides how it looks): print the path
  dnd-source TEXT  a window to drag TEXT from (GTK, honours GDK_BACKEND)
  dnd-target       a window that prints what is dropped on it
"""
import os
import sys


def portal_request(bus, method, args, iface, handle_token):
    """Call a portal method and wait for its Response signal."""
    from gi.repository import Gio, GLib
    sender = bus.get_unique_name()[1:].replace(".", "_")
    path = f"/org/freedesktop/portal/desktop/request/{sender}/{handle_token}"
    loop, answer = GLib.MainLoop(), {}

    def response(conn, sender_name, obj, interface, signal, params):
        answer["code"], answer["results"] = params.unpack()
        loop.quit()

    sub = bus.signal_subscribe("org.freedesktop.portal.Desktop", "org.freedesktop.portal.Request", "Response",
                               path, None, Gio.DBusSignalFlags.NO_MATCH_RULE, response)
    bus.call_sync("org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop", iface, method,
                  args, None, Gio.DBusCallFlags.NONE, -1, None)
    GLib.timeout_add_seconds(120, loop.quit)
    loop.run()
    bus.signal_unsubscribe(sub)
    if "code" not in answer:
        raise SystemExit(f"{method}: no response")
    return answer["code"], answer["results"]


def share():
    import gi
    gi.require_version("Gst", "1.0")
    from gi.repository import Gio, GLib, Gst
    bus = Gio.bus_get_sync(Gio.BusType.SESSION)
    iface = "org.freedesktop.portal.ScreenCast"
    v = GLib.Variant
    code, res = portal_request(bus, "CreateSession", v("(a{sv})", ({"handle_token": v("s", "fg1"),
                               "session_handle_token": v("s", "fgshare")},)), iface, "fg1")
    if code:
        raise SystemExit(f"CreateSession refused ({code})")
    session = res["session_handle"]
    code, _ = portal_request(bus, "SelectSources", v("(oa{sv})", (session, {"handle_token": v("s", "fg2"),
                             "types": v("u", 1), "multiple": v("b", False)})), iface, "fg2")
    if code:
        raise SystemExit(f"SelectSources refused ({code})")
    code, res = portal_request(bus, "Start", v("(osa{sv})", (session, "", {"handle_token": v("s", "fg3")})),
                               iface, "fg3")
    if code:
        print("CANCELLED", flush=True)
        return
    node, props = res["streams"][0]
    print("STREAM", node, props.get("size"), flush=True)
    reply, fds = bus.call_with_unix_fd_list_sync("org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
        iface, "OpenPipeWireRemote", v("(oa{sv})", (session, {})), None, Gio.DBusCallFlags.NONE, -1, None, None)
    fd = fds.get(reply.unpack()[0])
    Gst.init(None)
    pipe = Gst.parse_launch(f"pipewiresrc fd={fd} path={node} num-buffers=20 always-copy=true ! "
                            "videoconvert ! fakesink name=sink signal-handoffs=true")
    frames = []
    pipe.get_by_name("sink").connect("handoff", lambda *a: frames.append(1))
    pipe.set_state(Gst.State.PLAYING)
    msg = pipe.get_bus().timed_pop_filtered(30 * Gst.SECOND, Gst.MessageType.EOS | Gst.MessageType.ERROR)
    pipe.set_state(Gst.State.NULL)
    print("FRAMES", len(frames), flush=True)
    if msg and msg.type == Gst.MessageType.ERROR:
        print("ERROR", msg.parse_error()[0].message, flush=True)
    # Stopping: closing the session is what a browser does when the person presses Stop sharing.
    bus.call_sync("org.freedesktop.portal.Desktop", session, "org.freedesktop.portal.Session", "Close",
                  None, None, Gio.DBusCallFlags.NONE, -1, None)
    print("STOPPED", flush=True)


def pick():
    from gi.repository import Gio, GLib
    bus = Gio.bus_get_sync(Gio.BusType.SESSION)
    v = GLib.Variant
    code, res = portal_request(bus, "OpenFile", v("(ssa{sv})", ("", "Open a lab file", {
        "handle_token": v("s", "fgpick"), "modal": v("b", True)})), "org.freedesktop.portal.FileChooser", "fgpick")
    print("PICKED", *(res.get("uris", []) if code == 0 else ["CANCELLED"]), flush=True)


def qt_pick():
    from PyQt5.QtWidgets import QApplication, QFileDialog
    app = QApplication(sys.argv)
    app.setApplicationName("fagran-lab-qt")
    path, _ = QFileDialog.getOpenFileName(None, "Open a lab file (Qt)", os.path.expanduser("~"))
    print("PICKED", path or "CANCELLED", flush=True)


def dnd(role, text=""):
    import gi
    gi.require_version("Gtk", "3.0")
    from gi.repository import Gdk, Gtk
    win = Gtk.Window(title=f"Lab drag {role}")
    win.set_default_size(320, 220)
    label = Gtk.Label(label=text or "Drop here")
    box = Gtk.EventBox()
    box.add(label)
    win.add(box)
    targets = [Gtk.TargetEntry.new("text/plain;charset=utf-8", 0, 0), Gtk.TargetEntry.new("UTF8_STRING", 0, 0)]
    if role == "source":
        box.drag_source_set(Gdk.ModifierType.BUTTON1_MASK, targets, Gdk.DragAction.COPY)
        box.connect("drag-data-get", lambda w, ctx, data, info, time: data.set_text(text, -1))
        box.connect("drag-end", lambda *a: print("DRAG-END", flush=True))
    else:
        box.drag_dest_set(Gtk.DestDefaults.ALL, targets, Gdk.DragAction.COPY)

        def received(w, ctx, x, y, data, info, time):
            print("DROPPED", data.get_text(), flush=True)
            label.set_text(data.get_text() or "")
        box.connect("drag-data-received", received)
    win.connect("destroy", Gtk.main_quit)
    win.show_all()
    print("READY", flush=True)
    Gtk.main()


if __name__ == "__main__":
    command, *rest = sys.argv[1:] or ["help"]
    if command == "share":
        share()
    elif command == "pick":
        pick()
    elif command == "qt-pick":
        qt_pick()
    elif command in ("dnd-source", "dnd-target"):
        dnd(command[4:], " ".join(rest))
    else:
        print(__doc__)
