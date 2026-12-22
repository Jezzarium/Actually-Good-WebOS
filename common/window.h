#pragma once

// Window, GLES2 context and input abstraction:
// - On webOS (LGTV_WEBOS): direct Wayland + EGL + wl_webos_shell, using only
//   public platform protocols (no libSDL2 windowing or struct-offset hacks).
// - On desktop: SDL2 window + GLES2 context for local Home development.

#include <SDL_keycode.h>

#include <cstdint>
#include <string>

namespace app {

enum class EventType {
    kNone,
    kQuit,
    kKeyDown,
    kKeyUp,
    kFocusGained,
    kFocusLost,
    kPointerMove,
    kPointerDown,
    kPointerUp,
    kPointerLeave,
    kWheel,
    kCursorHide,
    kCursorShow,
    kOptionsKey,  // Play / Pause on the remote
    kExitKey,     // Exit on the remote (Control Center closes; Home treats as Back)
};

struct Event {
    EventType type = EventType::kNone;
    SDL_Keycode key = 0;
    bool repeat = false;
    float x = 0, y = 0;
    int wheel_y = 0;  // positive: up
};

struct WindowOptions {
    const char *app_id = nullptr;
    const char *title = "App";
    int width = 1920;
    int height = 1080;
    bool overlay = false;
    bool alpha = false;
    bool start_hidden = false;
    bool keep_on_app_switch = false;
    bool back_exit_keys = true;
};

class Window {
public:
    Window();
    ~Window();
    Window(const Window &) = delete;
    Window &operator=(const Window &) = delete;

    bool create(const WindowOptions &opts);
    void destroy();

    void drawable_size(int *w, int *h) const;
    bool set_property(const char *name, const char *value, bool flush = true);
    bool set_input_region(int x, int y, int w, int h);
    void set_fullscreen();

    bool poll_event(Event &out);
    bool wait_event(Event &out, int timeout_ms);
    void swap();

private:
    struct Impl;
    Impl *impl_ = nullptr;
};

// Directory containing the running executable (with trailing slash), or "./".
std::string exe_dir();
// Monotonic clock in nanoseconds / milliseconds.
uint64_t monotonic_ns();
uint64_t monotonic_ms();
void sleep_ms(int ms);

}  // namespace app
