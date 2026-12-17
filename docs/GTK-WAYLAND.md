# GTK 3 and the native Stillo compositor

The GTK fork plan lists M4 through M7 as compositor dependencies. These
implementations run in `stillo-core --backend wayland` with wlroots 0.20.
They require no replacement of the host GTK packages.

## What the two sides exchange

| Item | Implementation | Policy |
| --- | --- | --- |
| M4 · Activation | GTK launch contexts and window presentation use `xdg_activation_v1`. Stillo serves it in `src/wayland/activation.c`. | A focused client can transfer focus with a seat serial. Tokens are consumed once and expire after 30 seconds. Stillo keeps its short allowances after a panel action or app handoff. A layer role alone grants no authority. Locking clears outstanding tokens and recent actions. |
| M5 · Text input | GTK's Wayland input module uses `zwp_text_input_manager_v3`. Stillo relays preedit, commits, surrounding text, deletions and candidate rectangles to an explicitly selected `input-method-v2` client. | The seat follows keyboard focus. Hidden, sensitive, password and PIN fields bypass the input method. A locked session bypasses it too. |
| M6 · Decorations | GDK creates an `xdg-decoration` role before the initial toplevel commit. Stillo applies the acknowledged mode and uses its existing window controls, drag targets and resize edges. | GTK draws its own frame by default. Set `GTK_CSD=0` for a conventional GTK window with a Stillo title bar. Explicit title bars and undecorated windows stay client-managed. Fullscreen hides the server frame. |
| M7 · Frame timing | wlroots scene surfaces supply `wp_presentation` events. GDK matches each surface commit with a frame and converts monotonic timestamps to microseconds. | `wl_surface.frame` still throttles rendering. Estimated presentation times apply only without a compatible presentation clock. Discarded commits have no presentation timestamp. A zero refresh interval falls back to the output rate, then 60 Hz. |

Stillo also advertises cursor-shape v2. Themes that lack `dnd-ask` or
`all-resize` fall back to `help` or `move`.

### Input method selection

By default Stillo advertises text-input v3 to apps and grants no input
method access. Set `STILLO_INPUT_METHOD_EXE` **before the compositor starts**
to the absolute path of a trusted native input method executable. Launch
that program separately in the session. Use an executable dedicated to the
input method, never a shared interpreter or general-purpose launcher.
Stillo checks the peer UID and compares the executable's device and inode
with the identity recorded at startup. Replacing the binary requires a
session restart. Only a client matching this selection can bind the
input-method and virtual-keyboard managers. Only the active method's
connection may return unhandled keys to the focused client.

## Reproduce the headless checks

From the GTK fork checkout, point the scripts at an existing desktop Meson
build and a separate build of the GTK fork. These are build directories,
not installation prefixes.

```sh
stillo/tests/check-protocols "$desktop_build" "$gtk_build"
stillo/tests/check-protocols "$desktop_build" "$gtk_build" \
    "$wlroots_source/protocol/input-method-unstable-v2.xml"
GDK_GL=always LIBGL_ALWAYS_SOFTWARE=1 \
    stillo/tests/check-protocols "$desktop_build" "$gtk_build" \
    "$wlroots_source/protocol/input-method-unstable-v2.xml"
stillo/tests/check-wayland-input "$desktop_build" "$gtk_build"
```

The runner gives each test a private runtime directory, D-Bus session,
headless Pixman output and synthetic keyboard. Stillo honors
`STILLO_TEST_NO_SHELL=1` only with the headless backend and no device
session. This suppresses the shell, autostart and session restore in the
test. The test clients load libraries from the GTK build.

`check-protocols` exercises both frame modes, maximize, restore and
fullscreen. It compares a completed GDK timestamp with the corresponding
Wayland feedback, checks that a background client cannot raise itself,
then passes focus between two independent Wayland connections using a
key-generated launch token. A separate connection locks and unlocks the
private display with `ext-session-lock-v1`. A second token from the same
key event must have lost its authority after unlock.

The test checks that ordinary clients cannot see either privileged input
global. Passing the optional protocol XML builds a synthetic input method.
A test key reaches a password entry unchanged and produces **é** in a
normal entry. The fixture checks preedit delivery, a candidate rectangle,
a rendered candidate frame and deactivation while the display is locked.
The XML comes with the wlroots sources and may be absent from installed
development headers. The `GDK_GL=always` variant covers the implicit
Wayland surface commit performed by EGL.

## Follow-up verification

| Ticket | Remaining acceptance check |
| --- | --- |
| M4 | In a full VM session open a link from an Xwayland app, use a panel notification and reactivate a minimized browser. Check that a token issued before locking cannot raise a window after unlock. |
| M5 | Run a real input-method-v2 engine through composition, candidate selection, focus changes and mixed-scale outputs. Run `./vm/check-lock` and check that the method receives no lock-screen input. |
| M6 | Exercise title-bar drag, resize and close across outputs and compare Xorg and Xwayland frames. Check a third-party compositor that refuses a requested decoration mode. GDK currently acknowledges the compositor decision without rebuilding an already realized title bar. |
| M7 | On real hardware compare frame pacing across refresh rates and variable-refresh outputs. A headless presentation timestamp exercises protocol delivery only. |
