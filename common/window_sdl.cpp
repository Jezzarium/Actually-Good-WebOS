#include "window.h"

#include "log.h"

#include <SDL.h>

#include <climits>
#include <time.h>
#include <unistd.h>

namespace app {

namespace {

bool translate_sdl(const SDL_Event &se, Event &out) {
    out = Event{};
    switch (se.type) {
    case SDL_QUIT:
        out.type = EventType::kQuit;
        return true;
    case SDL_KEYDOWN:
    case SDL_KEYUP: {
        if (se.key.keysym.scancode == SDL_SCANCODE_PAUSE) {
            if (se.type == SDL_KEYDOWN && !se.key.repeat) {
                out.type = EventType::kOptionsKey;
                return true;
            }
            return false;
        }
        out.type = se.type == SDL_KEYDOWN ? EventType::kKeyDown : EventType::kKeyUp;
        out.key = se.key.keysym.sym;
        out.repeat = se.key.repeat != 0;
        return true;
    }
    case SDL_WINDOWEVENT:
        if (se.window.event == SDL_WINDOWEVENT_FOCUS_GAINED) {
            out.type = EventType::kFocusGained;
            return true;
        }
        if (se.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
            out.type = EventType::kFocusLost;
            return true;
        }
        if (se.window.event == SDL_WINDOWEVENT_LEAVE) {
            out.type = EventType::kPointerLeave;
            return true;
        }
        return false;
    case SDL_MOUSEMOTION:
        out.type = EventType::kPointerMove;
        out.x = float(se.motion.x);
        out.y = float(se.motion.y);
        return true;
    case SDL_MOUSEBUTTONDOWN:
    case SDL_MOUSEBUTTONUP:
        if (se.button.button != SDL_BUTTON_LEFT) return false;
        out.type = se.type == SDL_MOUSEBUTTONDOWN ? EventType::kPointerDown : EventType::kPointerUp;
        out.x = float(se.button.x);
        out.y = float(se.button.y);
        return true;
    case SDL_MOUSEWHEEL:
        if (!se.wheel.y) return false;
        out.type = EventType::kWheel;
        out.wheel_y = se.wheel.y;
        return true;
    default:
        return false;
    }
}

}  // namespace

struct Window::Impl {
    SDL_Window *window = nullptr;
    SDL_GLContext gl = nullptr;
    int width = 1920;
    int height = 1080;
};

Window::Window() : impl_(new Impl()) {}
Window::~Window() {
    destroy();
    delete impl_;
}

bool Window::create(const WindowOptions &opts) {
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
        LOG("window: SDL_Init: %s", SDL_GetError());
        return false;
    }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    if (opts.alpha) SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);

    impl_->window = SDL_CreateWindow(opts.title ? opts.title : "App", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                                     opts.width, opts.height, SDL_WINDOW_OPENGL);
    if (!impl_->window) {
        LOG("window: SDL_CreateWindow: %s", SDL_GetError());
        return false;
    }
    impl_->gl = SDL_GL_CreateContext(impl_->window);
    if (!impl_->gl) {
        LOG("window: SDL_GL_CreateContext: %s", SDL_GetError());
        return false;
    }
    SDL_GL_SetSwapInterval(1);
    SDL_GL_GetDrawableSize(impl_->window, &impl_->width, &impl_->height);
    return true;
}

void Window::destroy() {
    if (!impl_) return;
    if (impl_->gl) SDL_GL_DeleteContext(impl_->gl);
    if (impl_->window) SDL_DestroyWindow(impl_->window);
    impl_->gl = nullptr;
    impl_->window = nullptr;
    SDL_Quit();
}

void Window::drawable_size(int *w, int *h) const {
    if (w) *w = impl_->width;
    if (h) *h = impl_->height;
}

bool Window::set_property(const char *, const char *, bool) { return false; }
bool Window::set_input_region(int, int, int, int) { return false; }
void Window::set_fullscreen() {}

bool Window::poll_event(Event &out) {
    SDL_Event se;
    while (SDL_PollEvent(&se)) {
        if (translate_sdl(se, out)) return true;
    }
    return false;
}

bool Window::wait_event(Event &out, int timeout_ms) {
    SDL_Event se;
    if (SDL_WaitEventTimeout(&se, timeout_ms)) {
        if (translate_sdl(se, out)) return true;
        return poll_event(out);
    }
    return false;
}

void Window::swap() {
    if (impl_->window) SDL_GL_SwapWindow(impl_->window);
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
