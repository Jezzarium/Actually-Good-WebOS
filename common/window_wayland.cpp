#include "window.h"

#include "log.h"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <linux/input.h>
#include <poll.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-egl.h>
#include <wayland-webos-shell-client-protocol.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <xkbcommon/xkbcommon-webos-keysyms.h>
#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <vector>

namespace app {

namespace {

// Map an XKB keysym (and evdev fallback) to our logical event/keycode.
bool map_key(xkb_keysym_t sym, uint32_t evdev, EventType *special, SDL_Keycode *out_key) {
    *special = EventType::kNone;
    *out_key = 0;

    switch (sym) {
    case XKB_KEY_Up:
    case XKB_KEY_WEBOS_UP:
    case XKB_KEY_WEBOS_LOCAL_UP:
        *out_key = SDLK_UP;
        return true;
    case XKB_KEY_Down:
    case XKB_KEY_WEBOS_DOWN:
    case XKB_KEY_WEBOS_LOCAL_DOWN:
        *out_key = SDLK_DOWN;
        return true;
    case XKB_KEY_Left:
    case XKB_KEY_WEBOS_LEFT:
    case XKB_KEY_WEBOS_LOCAL_LEFT:
        *out_key = SDLK_LEFT;
        return true;
    case XKB_KEY_Right:
    case XKB_KEY_WEBOS_RIGHT:
    case XKB_KEY_WEBOS_LOCAL_RIGHT:
        *out_key = SDLK_RIGHT;
        return true;
    case XKB_KEY_Return:
    case XKB_KEY_KP_Enter:
    case XKB_KEY_WEBOS_RETURN:
    case XKB_KEY_WEBOS_LOCAL_ENTER:
        *out_key = SDLK_RETURN;
        return true;
    case XKB_KEY_Escape:
        *out_key = SDLK_ESCAPE;
        return true;
    case XKB_KEY_BackSpace:
    case XKB_KEY_XF86Back:
    case XKB_KEY_WEBOS_BACK:
        *out_key = SDLK_AC_BACK;
        return true;
    case XKB_KEY_WEBOS_EXIT:
        *special = EventType::kExitKey;
        *out_key = SDLK_AC_BACK;
        return true;
    case XKB_KEY_WEBOS_CURSOR_HIDE:
        *special = EventType::kCursorHide;
        return true;
    case XKB_KEY_WEBOS_CURSOR_SHOW:
        *special = EventType::kCursorShow;
        return true;
    case XKB_KEY_WEBOS_MEDIA_PLAY:
    case XKB_KEY_WEBOS_MEDIA_PAUSE:
    case XKB_KEY_XF86AudioPlay:
    case XKB_KEY_XF86AudioPause:
    case XKB_KEY_Pause:
        *special = EventType::kOptionsKey;
        return true;
    default:
        break;
    }

    // Fallback to raw Linux evdev codes if keymap didn't map a TV remote key.
    switch (evdev) {
    case KEY_UP: *out_key = SDLK_UP; return true;
    case KEY_DOWN: *out_key = SDLK_DOWN; return true;
    case KEY_LEFT: *out_key = SDLK_LEFT; return true;
    case KEY_RIGHT: *out_key = SDLK_RIGHT; return true;
    case KEY_ENTER:
    case KEY_KPENTER:
    case KEY_OK:
        *out_key = SDLK_RETURN;
        return true;
    case KEY_ESC: *out_key = SDLK_ESCAPE; return true;
    case KEY_BACK:
    case KEY_BACKSPACE:
    case 412:  // LG remote Back evdev code on some firmwares
        *out_key = SDLK_AC_BACK;
        return true;
    case KEY_EXIT:
        *special = EventType::kExitKey;
        *out_key = SDLK_AC_BACK;
        return true;
    case KEY_PLAY:
    case KEY_PAUSE:
    case KEY_PLAYPAUSE:
        *special = EventType::kOptionsKey;
        return true;
    default:
        return false;
    }
}

bool is_repeatable_key(SDL_Keycode key) {
    return key == SDLK_UP || key == SDLK_DOWN || key == SDLK_LEFT || key == SDLK_RIGHT;
}

}  // namespace

struct Window::Impl {
    struct Seat {
        Impl *owner = nullptr;
        wl_seat *seat = nullptr;
        wl_keyboard *keyboard = nullptr;
        wl_pointer *pointer = nullptr;
        bool kb_focused = false;
        std::string name;
    };

    wl_display *display = nullptr;
    wl_registry *registry = nullptr;
    wl_compositor *compositor = nullptr;
    std::vector<Seat *> seats;
    wl_webos_shell *webos_shell = nullptr;
    wl_surface *surface = nullptr;
    wl_surface *cursor_surface = nullptr;
    wl_webos_shell_surface *shell_surface = nullptr;
    wl_egl_window *egl_window = nullptr;

    EGLDisplay egl_display = EGL_NO_DISPLAY;
    EGLConfig egl_config = nullptr;
    EGLContext egl_context = EGL_NO_CONTEXT;
    EGLSurface egl_surface = EGL_NO_SURFACE;

    xkb_context *xkb_ctx = nullptr;
    xkb_keymap *xkb_keymap_obj = nullptr;
    xkb_state *xkb_state_obj = nullptr;

    int width = 1920;
    int height = 1080;
    float pointer_x = 0;
    float pointer_y = 0;

    // Client-side key repeat driven by compositor repeat_info.
    int32_t repeat_rate = 25;    // keys/sec (0 disables)
    int32_t repeat_delay = 400;  // ms before first repeat
    bool repeat_active = false;
    uint32_t repeat_evdev = 0;
    SDL_Keycode repeat_key = 0;
    uint64_t repeat_next_ms = 0;

    std::deque<Event> queue;

    void push(const Event &e) { queue.push_back(e); }

    bool any_kb_focused() const {
        for (const Seat *s : seats) {
            if (s->kb_focused) return true;
        }
        return false;
    }

    void check_repeat() {
        if (!repeat_active || repeat_rate <= 0) return;
        uint64_t now = monotonic_ms();
        if (now < repeat_next_ms) return;
        Event e;
        e.type = EventType::kKeyDown;
        e.key = repeat_key;
        e.repeat = true;
        push(e);
        uint64_t interval = uint64_t(std::max<int32_t>(1, 1000 / repeat_rate));
        repeat_next_ms = now + interval;
    }

    int clamp_timeout_for_repeat(int timeout_ms) const {
        if (!repeat_active || repeat_rate <= 0) return timeout_ms;
        uint64_t now = monotonic_ms();
        int until = now >= repeat_next_ms ? 0 : int(std::min<uint64_t>(repeat_next_ms - now, INT_MAX));
        return timeout_ms < 0 ? until : std::min(timeout_ms, until);
    }

    // --- Wayland listeners -------------------------------------------------

    static void kb_enter(void *data, wl_keyboard *, uint32_t, wl_surface *, wl_array *) {
        auto *s = static_cast<Seat *>(data);
        Impl *self = s->owner;
        if (s->kb_focused) return;
        bool was_any = self->any_kb_focused();
        s->kb_focused = true;
        if (!was_any) {
            Event e;
            e.type = EventType::kFocusGained;
            self->push(e);
        }
    }

    static void kb_leave(void *data, wl_keyboard *, uint32_t, wl_surface *) {
        auto *s = static_cast<Seat *>(data);
        Impl *self = s->owner;
        if (!s->kb_focused) return;
        s->kb_focused = false;
        if (!self->any_kb_focused()) {
            self->repeat_active = false;
            Event e;
            e.type = EventType::kFocusLost;
            self->push(e);
        }
    }

    static void kb_keymap(void *data, wl_keyboard *, uint32_t format, int32_t fd, uint32_t size) {
        auto *s = static_cast<Seat *>(data);
        Impl *self = s->owner;
        if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || size == 0) {
            close(fd);
            return;
        }
        char *map = static_cast<char *>(mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0));
        close(fd);
        if (map == MAP_FAILED) return;
        if (self->xkb_state_obj) {
            xkb_state_unref(self->xkb_state_obj);
            self->xkb_state_obj = nullptr;
        }
        if (self->xkb_keymap_obj) {
            xkb_keymap_unref(self->xkb_keymap_obj);
            self->xkb_keymap_obj = nullptr;
        }
        if (self->xkb_ctx) {
            self->xkb_keymap_obj = xkb_keymap_new_from_string(self->xkb_ctx, map, XKB_KEYMAP_FORMAT_TEXT_V1,
                                                              XKB_KEYMAP_COMPILE_NO_FLAGS);
            if (self->xkb_keymap_obj) self->xkb_state_obj = xkb_state_new(self->xkb_keymap_obj);
        }
        munmap(map, size);
    }

    static void kb_key(void *data, wl_keyboard *, uint32_t, uint32_t, uint32_t key, uint32_t state) {
        auto *s = static_cast<Seat *>(data);
        Impl *self = s->owner;
        bool pressed = state == WL_KEYBOARD_KEY_STATE_PRESSED;
        xkb_keysym_t sym = XKB_KEY_NoSymbol;
        if (self->xkb_state_obj) sym = xkb_state_key_get_one_sym(self->xkb_state_obj, key + 8);

        EventType special = EventType::kNone;
        SDL_Keycode mapped = 0;
        if (!map_key(sym, key, &special, &mapped)) {
            if (pressed) LOG("window: unmapped key evdev=%u sym=0x%x", key, unsigned(sym));
            return;
        }

        if (special == EventType::kCursorHide || special == EventType::kCursorShow) {
            if (pressed) {
                Event e;
                e.type = special;
                self->push(e);
            }
            return;
        }
        if (special == EventType::kOptionsKey) {
            if (pressed) {
                Event e;
                e.type = EventType::kOptionsKey;
                self->push(e);
            }
            return;
        }
        if (special == EventType::kExitKey) {
            if (pressed) {
                Event e;
                e.type = EventType::kExitKey;
                e.key = mapped;
                self->push(e);
            } else {
                Event e;
                e.type = EventType::kKeyUp;
                e.key = mapped;
                self->push(e);
            }
            return;
        }

        if (pressed) {
            Event e;
            e.type = EventType::kKeyDown;
            e.key = mapped;
            e.repeat = false;
            self->push(e);

            bool repeats = self->xkb_keymap_obj ? xkb_keymap_key_repeats(self->xkb_keymap_obj, key + 8)
                                                : is_repeatable_key(mapped);
            if (repeats && is_repeatable_key(mapped) && self->repeat_rate > 0) {
                self->repeat_active = true;
                self->repeat_evdev = key;
                self->repeat_key = mapped;
                self->repeat_next_ms = monotonic_ms() + uint64_t(std::max<int32_t>(50, self->repeat_delay));
            } else if (self->repeat_active && self->repeat_evdev == key) {
                self->repeat_active = false;
            }
        } else {
            if (self->repeat_active && self->repeat_evdev == key) self->repeat_active = false;
            Event e;
            e.type = EventType::kKeyUp;
            e.key = mapped;
            self->push(e);
        }
    }

    static void kb_modifiers(void *data, wl_keyboard *, uint32_t, uint32_t depressed, uint32_t latched, uint32_t locked,
                             uint32_t group) {
        auto *s = static_cast<Seat *>(data);
        Impl *self = s->owner;
        if (self->xkb_state_obj) xkb_state_update_mask(self->xkb_state_obj, depressed, latched, locked, 0, 0, group);
    }

    static void kb_repeat_info(void *data, wl_keyboard *, int32_t rate, int32_t delay) {
        auto *s = static_cast<Seat *>(data);
        Impl *self = s->owner;
        self->repeat_rate = rate;
        self->repeat_delay = delay;
    }

    static void ptr_enter(void *data, wl_pointer *pointer, uint32_t serial, wl_surface *, wl_fixed_t sx,
                          wl_fixed_t sy) {
        auto *self = static_cast<Impl *>(data);
        // webOS LSM convention: hotspot (255, 255) on a non-null cursor surface
        // selects Qt::ArrowCursor (native Magic Remote pointer). Passing a null
        // surface makes QWaylandPointerPrivate zero the hotspot and hide it.
        if (self->cursor_surface) {
            wl_pointer_set_cursor(pointer, serial, self->cursor_surface, 255, 255);
        }
        self->pointer_x = float(wl_fixed_to_double(sx));
        self->pointer_y = float(wl_fixed_to_double(sy));
        Event e;
        e.type = EventType::kPointerMove;
        e.x = self->pointer_x;
        e.y = self->pointer_y;
        self->push(e);
    }

    static void ptr_leave(void *data, wl_pointer *, uint32_t, wl_surface *) {
        auto *self = static_cast<Impl *>(data);
        Event e;
        e.type = EventType::kPointerLeave;
        self->push(e);
    }

    static void ptr_motion(void *data, wl_pointer *, uint32_t, wl_fixed_t sx, wl_fixed_t sy) {
        auto *self = static_cast<Impl *>(data);
        self->pointer_x = float(wl_fixed_to_double(sx));
        self->pointer_y = float(wl_fixed_to_double(sy));
        Event e;
        e.type = EventType::kPointerMove;
        e.x = self->pointer_x;
        e.y = self->pointer_y;
        self->push(e);
    }

    static void ptr_button(void *data, wl_pointer *, uint32_t, uint32_t, uint32_t button, uint32_t state) {
        auto *self = static_cast<Impl *>(data);
        if (button != BTN_LEFT) return;
        Event e;
        e.type = state == WL_POINTER_BUTTON_STATE_PRESSED ? EventType::kPointerDown : EventType::kPointerUp;
        e.x = self->pointer_x;
        e.y = self->pointer_y;
        self->push(e);
    }

    static void ptr_axis(void *data, wl_pointer *, uint32_t, uint32_t axis, wl_fixed_t value) {
        auto *self = static_cast<Impl *>(data);
        if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
        double v = wl_fixed_to_double(value);
        if (v == 0.0) return;
        // Wayland vertical axis: positive = scroll down; our convention: positive = up.
        Event e;
        e.type = EventType::kWheel;
        e.wheel_y = v < 0.0 ? 1 : -1;
        self->push(e);
    }

    static void ptr_frame(void *, wl_pointer *) {}
    static void ptr_axis_source(void *, wl_pointer *, uint32_t) {}
    static void ptr_axis_stop(void *, wl_pointer *, uint32_t, uint32_t) {}
    static void ptr_axis_discrete(void *, wl_pointer *, uint32_t, int32_t) {}

    static void seat_capabilities(void *data, wl_seat *wl_s, uint32_t caps) {
        auto *s = static_cast<Seat *>(data);
        Impl *self = s->owner;
        static const wl_keyboard_listener kKeyboardListener = {
            kb_keymap, kb_enter, kb_leave, kb_key, kb_modifiers, kb_repeat_info,
        };
        static const wl_pointer_listener kPointerListener = {
            ptr_enter, ptr_leave, ptr_motion, ptr_button, ptr_axis,
            ptr_frame, ptr_axis_source, ptr_axis_stop, ptr_axis_discrete,
        };

        bool has_kb = (caps & WL_SEAT_CAPABILITY_KEYBOARD) != 0;
        if (has_kb && !s->keyboard) {
            s->keyboard = wl_seat_get_keyboard(wl_s);
            if (s->keyboard) wl_keyboard_add_listener(s->keyboard, &kKeyboardListener, s);
        } else if (!has_kb && s->keyboard) {
            if (s->kb_focused) {
                s->kb_focused = false;
                if (!self->any_kb_focused()) {
                    self->repeat_active = false;
                    Event e;
                    e.type = EventType::kFocusLost;
                    self->push(e);
                }
            }
            wl_keyboard_destroy(s->keyboard);
            s->keyboard = nullptr;
        }

        bool has_ptr = (caps & WL_SEAT_CAPABILITY_POINTER) != 0;
        if (has_ptr && !s->pointer) {
            s->pointer = wl_seat_get_pointer(wl_s);
            if (s->pointer) wl_pointer_add_listener(s->pointer, &kPointerListener, self);
        } else if (!has_ptr && s->pointer) {
            wl_pointer_destroy(s->pointer);
            s->pointer = nullptr;
        }
    }

    static void seat_name(void *data, wl_seat *, const char *name) {
        auto *s = static_cast<Seat *>(data);
        s->name = name ? name : "";
    }

    static void shell_state_changed(void *, wl_webos_shell_surface *, uint32_t) {}
    static void shell_position_changed(void *, wl_webos_shell_surface *, int32_t, int32_t) {}
    static void shell_close(void *data, wl_webos_shell_surface *) {
        auto *self = static_cast<Impl *>(data);
        Event e;
        e.type = EventType::kQuit;
        self->push(e);
    }
    static void shell_exposed(void *, wl_webos_shell_surface *, wl_array *) {}
    static void shell_state_about_to_change(void *, wl_webos_shell_surface *, uint32_t) {}
    static void shell_addon_status_changed(void *, wl_webos_shell_surface *, uint32_t) {}

    static void reg_global(void *data, wl_registry *reg, uint32_t name, const char *iface, uint32_t version) {
        auto *self = static_cast<Impl *>(data);
        if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
            self->compositor =
                static_cast<wl_compositor *>(wl_registry_bind(reg, name, &wl_compositor_interface, std::min(version, 4u)));
        } else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
            auto *s = new Seat();
            s->owner = self;
            s->seat = static_cast<wl_seat *>(wl_registry_bind(reg, name, &wl_seat_interface, std::min(version, 5u)));
            static const wl_seat_listener kSeatListener = {seat_capabilities, seat_name};
            if (s->seat) wl_seat_add_listener(s->seat, &kSeatListener, s);
            self->seats.push_back(s);
        } else if (std::strcmp(iface, wl_webos_shell_interface.name) == 0) {
            self->webos_shell = static_cast<wl_webos_shell *>(
                wl_registry_bind(reg, name, &wl_webos_shell_interface, std::min(version, 1u)));
        }
    }

    static void reg_remove(void *, wl_registry *, uint32_t) {}

    bool pump(int timeout_ms) {
        check_repeat();
        if (!queue.empty()) return true;

        if (!display) return false;
        if (wl_display_dispatch_pending(display) < 0) {
            Event e;
            e.type = EventType::kQuit;
            push(e);
            return true;
        }
        check_repeat();
        if (!queue.empty()) return true;

        bool need_flush = false;
        while (wl_display_flush(display) < 0) {
            if (errno == EAGAIN) {
                need_flush = true;
                break;
            }
            Event e;
            e.type = EventType::kQuit;
            push(e);
            return true;
        }

        if (wl_display_prepare_read(display) == 0) {
            pollfd pfd{};
            pfd.fd = wl_display_get_fd(display);
            pfd.events = short(POLLIN | (need_flush ? POLLOUT : 0));
            int wait = clamp_timeout_for_repeat(timeout_ms);
            int r = ::poll(&pfd, 1, wait);
            if (r > 0 && (pfd.revents & POLLIN)) {
                wl_display_read_events(display);
            } else {
                wl_display_cancel_read(display);
            }
            if (r > 0 && (pfd.revents & POLLOUT)) wl_display_flush(display);
        }
        if (wl_display_dispatch_pending(display) < 0) {
            Event e;
            e.type = EventType::kQuit;
            push(e);
            return true;
        }
        check_repeat();
        return !queue.empty();
    }
};

Window::Window() : impl_(new Impl()) {}
Window::~Window() {
    destroy();
    delete impl_;
}

bool Window::create(const WindowOptions &opts) {
    impl_->width = opts.width;
    impl_->height = opts.height;
    impl_->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);

    impl_->display = wl_display_connect(nullptr);
    if (!impl_->display) {
        LOG("window: wl_display_connect failed");
        return false;
    }
    impl_->registry = wl_display_get_registry(impl_->display);
    static const wl_registry_listener kRegListener = {Impl::reg_global, Impl::reg_remove};
    wl_registry_add_listener(impl_->registry, &kRegListener, impl_);
    wl_display_roundtrip(impl_->display);
    wl_display_roundtrip(impl_->display);

    if (!impl_->compositor || !impl_->webos_shell) {
        LOG("window: missing Wayland globals (compositor=%p webos_shell=%p)",
            static_cast<void *>(impl_->compositor), static_cast<void *>(impl_->webos_shell));
        return false;
    }

    impl_->surface = wl_compositor_create_surface(impl_->compositor);
    if (!impl_->surface) {
        LOG("window: wl_compositor_create_surface failed");
        return false;
    }
    impl_->cursor_surface = wl_compositor_create_surface(impl_->compositor);
    impl_->shell_surface = wl_webos_shell_get_shell_surface(impl_->webos_shell, impl_->surface);
    if (!impl_->shell_surface) {
        LOG("window: wl_webos_shell_get_shell_surface failed");
        return false;
    }
    static const wl_webos_shell_surface_listener kShellListener = {
        Impl::shell_state_changed, Impl::shell_position_changed,       Impl::shell_close,
        Impl::shell_exposed,       Impl::shell_state_about_to_change, Impl::shell_addon_status_changed,
    };
    wl_webos_shell_surface_add_listener(impl_->shell_surface, &kShellListener, impl_);

    const char *app_id = opts.app_id ? opts.app_id : std::getenv("APP_ID");
    if (app_id && *app_id) wl_webos_shell_surface_set_property(impl_->shell_surface, "appId", app_id);
    const char *display_id = std::getenv("DISPLAY_ID");
    wl_webos_shell_surface_set_property(impl_->shell_surface, "displayAffinity",
                                        (display_id && *display_id) ? display_id : "0");
    if (opts.title && *opts.title) wl_webos_shell_surface_set_property(impl_->shell_surface, "title", opts.title);
    wl_webos_shell_surface_set_property(impl_->shell_surface, "_WEBOS_WINDOW_TYPE",
                                        opts.overlay ? "_WEBOS_WINDOW_TYPE_OVERLAY" : "_WEBOS_WINDOW_TYPE_CARD");
    if (opts.back_exit_keys) {
        wl_webos_shell_surface_set_property(impl_->shell_surface, "_WEBOS_ACCESS_POLICY_KEYS_BACK", "true");
        wl_webos_shell_surface_set_property(impl_->shell_surface, "_WEBOS_ACCESS_POLICY_KEYS_EXIT", "true");
    }
    if (opts.keep_on_app_switch) {
        wl_webos_shell_surface_set_property(impl_->shell_surface, "keepWindowOnAppSwitch", "true");
    }
    if (opts.start_hidden) {
        wl_webos_shell_surface_set_property(impl_->shell_surface, "windowPosX", "1920");
    }
    wl_webos_shell_surface_set_state(impl_->shell_surface, WL_WEBOS_SHELL_SURFACE_STATE_FULLSCREEN);
    wl_display_flush(impl_->display);

    impl_->egl_window = wl_egl_window_create(impl_->surface, opts.width, opts.height);
    if (!impl_->egl_window) {
        LOG("window: wl_egl_window_create failed");
        return false;
    }

    impl_->egl_display = eglGetDisplay(reinterpret_cast<EGLNativeDisplayType>(impl_->display));
    if (impl_->egl_display == EGL_NO_DISPLAY || !eglInitialize(impl_->egl_display, nullptr, nullptr)) {
        LOG("window: eglInitialize failed (0x%x)", eglGetError());
        return false;
    }
    if (!eglBindAPI(EGL_OPENGL_ES_API)) {
        LOG("window: eglBindAPI failed (0x%x)", eglGetError());
        return false;
    }

    const EGLint cfg_attribs[] = {
        EGL_SURFACE_TYPE,    EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE,        8,
        EGL_GREEN_SIZE,      8,
        EGL_BLUE_SIZE,       8,
        EGL_ALPHA_SIZE,      opts.alpha ? 8 : 0,
        EGL_NONE,
    };
    EGLint num_configs = 0;
    if (!eglChooseConfig(impl_->egl_display, cfg_attribs, &impl_->egl_config, 1, &num_configs) || num_configs < 1) {
        LOG("window: eglChooseConfig failed (0x%x)", eglGetError());
        return false;
    }

    const EGLint ctx_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    impl_->egl_context = eglCreateContext(impl_->egl_display, impl_->egl_config, EGL_NO_CONTEXT, ctx_attribs);
    if (impl_->egl_context == EGL_NO_CONTEXT) {
        LOG("window: eglCreateContext failed (0x%x)", eglGetError());
        return false;
    }

    impl_->egl_surface = eglCreateWindowSurface(impl_->egl_display, impl_->egl_config,
                                                reinterpret_cast<EGLNativeWindowType>(impl_->egl_window), nullptr);
    if (impl_->egl_surface == EGL_NO_SURFACE) {
        LOG("window: eglCreateWindowSurface failed (0x%x)", eglGetError());
        return false;
    }

    if (!eglMakeCurrent(impl_->egl_display, impl_->egl_surface, impl_->egl_surface, impl_->egl_context)) {
        LOG("window: eglMakeCurrent failed (0x%x)", eglGetError());
        return false;
    }
    eglSwapInterval(impl_->egl_display, 1);

    EGLint ew = opts.width, eh = opts.height;
    eglQuerySurface(impl_->egl_display, impl_->egl_surface, EGL_WIDTH, &ew);
    eglQuerySurface(impl_->egl_display, impl_->egl_surface, EGL_HEIGHT, &eh);
    if (ew > 0 && eh > 0) {
        impl_->width = ew;
        impl_->height = eh;
    }
    return true;
}

void Window::destroy() {
    if (!impl_) return;
    if (impl_->egl_display != EGL_NO_DISPLAY) {
        eglMakeCurrent(impl_->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (impl_->egl_surface != EGL_NO_SURFACE) eglDestroySurface(impl_->egl_display, impl_->egl_surface);
        if (impl_->egl_context != EGL_NO_CONTEXT) eglDestroyContext(impl_->egl_display, impl_->egl_context);
        eglTerminate(impl_->egl_display);
    }
    impl_->egl_surface = EGL_NO_SURFACE;
    impl_->egl_context = EGL_NO_CONTEXT;
    impl_->egl_display = EGL_NO_DISPLAY;

    if (impl_->egl_window) wl_egl_window_destroy(impl_->egl_window);
    if (impl_->shell_surface) wl_webos_shell_surface_destroy(impl_->shell_surface);
    if (impl_->cursor_surface) wl_surface_destroy(impl_->cursor_surface);
    if (impl_->surface) wl_surface_destroy(impl_->surface);
    for (Impl::Seat *s : impl_->seats) {
        if (s->keyboard) wl_keyboard_destroy(s->keyboard);
        if (s->pointer) wl_pointer_destroy(s->pointer);
        if (s->seat) wl_seat_destroy(s->seat);
        delete s;
    }
    impl_->seats.clear();
    if (impl_->webos_shell) wl_webos_shell_destroy(impl_->webos_shell);
    if (impl_->compositor) wl_compositor_destroy(impl_->compositor);
    if (impl_->registry) wl_registry_destroy(impl_->registry);
    if (impl_->display) wl_display_disconnect(impl_->display);
    if (impl_->xkb_state_obj) xkb_state_unref(impl_->xkb_state_obj);
    if (impl_->xkb_keymap_obj) xkb_keymap_unref(impl_->xkb_keymap_obj);
    if (impl_->xkb_ctx) xkb_context_unref(impl_->xkb_ctx);

    impl_->egl_window = nullptr;
    impl_->shell_surface = nullptr;
    impl_->cursor_surface = nullptr;
    impl_->surface = nullptr;
    impl_->webos_shell = nullptr;
    impl_->compositor = nullptr;
    impl_->registry = nullptr;
    impl_->display = nullptr;
    impl_->xkb_state_obj = nullptr;
    impl_->xkb_keymap_obj = nullptr;
    impl_->xkb_ctx = nullptr;
}

void Window::drawable_size(int *w, int *h) const {
    if (w) *w = impl_->width;
    if (h) *h = impl_->height;
}

bool Window::set_property(const char *name, const char *value, bool flush) {
    if (!impl_->shell_surface || !impl_->display || !name || !value) return false;
    wl_webos_shell_surface_set_property(impl_->shell_surface, name, value);
    if (flush) wl_display_flush(impl_->display);
    return true;
}

bool Window::set_input_region(int x, int y, int w, int h) {
    if (!impl_->compositor || !impl_->surface || !impl_->display) return false;
    wl_region *region = wl_compositor_create_region(impl_->compositor);
    if (!region) return false;
    if (w > 0 && h > 0) wl_region_add(region, x, y, w, h);
    wl_surface_set_input_region(impl_->surface, region);
    wl_region_destroy(region);
    wl_surface_commit(impl_->surface);
    wl_display_flush(impl_->display);
    return true;
}

void Window::set_fullscreen() {
    if (!impl_->shell_surface || !impl_->display) return;
    wl_webos_shell_surface_set_state(impl_->shell_surface, WL_WEBOS_SHELL_SURFACE_STATE_FULLSCREEN);
    wl_display_flush(impl_->display);
}

bool Window::poll_event(Event &out) {
    if (!impl_->pump(0)) return false;
    out = impl_->queue.front();
    impl_->queue.pop_front();
    return true;
}

bool Window::wait_event(Event &out, int timeout_ms) {
    if (!impl_->pump(timeout_ms)) return false;
    out = impl_->queue.front();
    impl_->queue.pop_front();
    return true;
}

void Window::swap() {
    if (impl_->egl_display != EGL_NO_DISPLAY && impl_->egl_surface != EGL_NO_SURFACE) {
        eglSwapBuffers(impl_->egl_display, impl_->egl_surface);
    }
}

std::string exe_dir() {
    char buf[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return "./";
    buf[n] = '\0';
    std::string path(buf);
    size_t slash = path.find_last_of('/');
    return slash == std::string::npos ? "./" : path.substr(0, slash + 1);
}

uint64_t monotonic_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ULL + uint64_t(ts.tv_nsec);
}

uint64_t monotonic_ms() { return monotonic_ns() / 1000000ULL; }

void sleep_ms(int ms) {
    if (ms <= 0) return;
    timespec ts{ms / 1000, long(ms % 1000) * 1000000L};
    nanosleep(&ts, nullptr);
}

}  // namespace app
