#include "home.h"

#include "log.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <map>
#include <set>

#include <dirent.h>
#include <sys/stat.h>

namespace {

// Layout at 1920x1080, after tvOS.
constexpr int kCols = 6;
constexpr float kTileW = 240, kTileH = 145, kGapX = 50;
constexpr float kRadius = 24;
constexpr float kLeft = (1920 - (kCols * kTileW + (kCols - 1) * kGapX)) / 2;
constexpr float kDockTop = 820;      // tiles in the dock
constexpr float kDockPad = 34;       // glass around the dock tiles
constexpr float kGridTop = 1035;     // first grid row: its top shows below the dock
constexpr float kRowPitch = 240;     // grid rows, with room for the caption
constexpr float kFocusScale = 0.10f;
constexpr float kIconSize = 112;     // icon height inside a tile
constexpr float kIconRadius = 18;

// Springs: tvOS motion is quick but not bouncy.
constexpr float kFocusStiffness = 260, kFocusDamping = 26;
constexpr float kScrollStiffness = 140, kScrollDamping = 24;
constexpr float kSlideStiffness = 220, kSlideDamping = 26;  // tiles moving to a new slot
// Lean: the focused tile's small slide in the direction of travel, which also
// carries the shine. Slightly underdamped so it settles with life.
constexpr float kLeanStiffness = 200, kLeanDamping = 17;
constexpr float kLeanPixels = 7;
// Where the shine rests once the tile is still (0..1 of the tile), and how far
// a full lean moves it.
constexpr float kShineX = 0.5f, kShineY = -0.05f, kShineTravel = 0.55f;
constexpr float kShineStrength = 0.24f;  // on the focused tile

// Holding OK this long opens the tile menu.
constexpr uint64_t kLongPressMs = 600;
// The picked-up tile's wiggle: radians either way, and how fast.
constexpr float kWiggleAngle = 0.035f, kWiggleSpeed = 15;

// Menus (the tile menu, Home Settings).
constexpr float kMenuPad = 12, kMenuRowH = 72, kMenuRadius = 30;
constexpr float kTileMenuW = 300, kSettingsW = 820, kMenuTitleH = 92;

// The Control Center counts as running while it says so this recently (it
// does several times a second); otherwise Home loads it again, hidden, at
// most every kPreloadInterval.
constexpr uint64_t kControlAlive = 1000, kPreloadInterval = 10000;
// After launching an app, the pill stays hidden until the foreground changes,
// or this long if the launch goes nowhere.
constexpr uint64_t kLeavingTime = 3000;
// How long the launched app's tile is left out while tv/Transitions.qml draws
// it: the zoom to full screen (Home is then hidden; the time is for a launch
// that goes nowhere), and the shrink back, until the card is on the tile.
// The compositor drops the card in the frame Home says the tile is back.
constexpr uint64_t kTileOpening = 5000, kTileClosing = 700;

// Background preloading: warm up focused tiles and dock favourites while Home
// is in front, staying clear of memory pressure so memchute never reclaims apps.
constexpr uint64_t kFocusPreloadDelayMs = 180;
constexpr uint64_t kDockWarmInitialMs = 2000;
constexpr uint64_t kDockWarmStepMs = 2500;
constexpr uint64_t kPreloadCooldownMs = 30000;
constexpr int kMinMemFocusPreloadMb = 400;
constexpr int kMinMemKeyDownPreloadMb = 350;
constexpr int kMinMemDockWarmMb = 450;

int read_mem_available_mb() {
    FILE *f = std::fopen("/proc/meminfo", "r");
    if (!f) return 0;
    char line[128];
    int mb = 0;
    while (std::fgets(line, sizeof line, f)) {
        unsigned long kb = 0;
        if (std::sscanf(line, "MemAvailable: %lu kB", &kb) == 1) {
            mb = int(kb / 1024);
            break;
        }
    }
    std::fclose(f);
    return mb;
}

// Wallpapers: bundled in assets/wallpapers, plus any the user copies here.
const char *kUserWallpapers = "/var/lib/lgtv-home/wallpapers";
const char *kDefaultWallpaper = "Beach.jpg";
// Automatic appearance: night between these hours.
constexpr int kNightFrom = 19, kNightTo = 7;

Color shade(uint32_t hex, float k, float lift = 0) {
    Color c = rgb(hex);
    return {std::min(1.f, c.r * k + lift), std::min(1.f, c.g * k + lift), std::min(1.f, c.b * k + lift), 1};
}

}  // namespace

void Home::Menu::show() {
    open = true;
    anim.target = 1;
    highlight.snap(float(focus));
}

bool Home::init(int w, int h, const char *font_path, const std::string &assets) {
    w_ = w;
    h_ = h;
    assets_ = assets;

    tile_font_ = TTF_OpenFont(font_path, 30);
    label_font_ = TTF_OpenFont(font_path, 26);
    pill_font_ = TTF_OpenFont(font_path, 28);
    title_font_ = TTF_OpenFont(font_path, 40);
    if (!tile_font_ || !label_font_ || !pill_font_ || !title_font_) {
        LOG("font %s: %s", font_path, TTF_GetError());
        return false;
    }

    pill_.init(pill_font_);
    for (const char *action : {"Move", "Hide"}) {
        Menu::Row row;
        row.label = render_text(pill_font_, action);
        tile_menu_.rows.push_back(row);
    }
    settings_.title = render_text(title_font_, "Home Settings");
    for (const char *name : {"Wallpaper", "Appearance", "Show hidden apps", "Reset layout"}) {
        Menu::Row row;
        row.label = render_text(pill_font_, name);
        settings_.rows.push_back(row);
    }
    night_.target = night_now() ? 1 : 0;
    if (!shared_.open()) LOG("home: no shared state; the Control Center can't draw the pill");
    control_seq_ = shared_.control().request_seq;
    control_pointer_seq_ = shared_.control().pointer_seq;
    published_ = shared_.home();
    return true;
}

// --- Settings --------------------------------------------------------------

std::vector<std::string> Home::wallpaper_names() const {
    std::set<std::string> names;
    for (const std::string &dir : {assets_ + "/wallpapers", std::string(kUserWallpapers)}) {
        DIR *d = opendir(dir.c_str());
        if (!d) continue;
        while (dirent *e = readdir(d)) {
            std::string name = e->d_name;
            if (name.empty() || name[0] == '.') continue;
            size_t dot = name.rfind('.');
            if (dot == std::string::npos) continue;
            std::string ext = name.substr(dot);
            for (char &c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
            if (ext != ".jpg" && ext != ".jpeg" && ext != ".png") continue;
            struct stat st;
            if (stat((dir + "/" + name).c_str(), &st) == 0 && S_ISREG(st.st_mode)) names.insert(name);
        }
        closedir(d);
    }
    return {names.begin(), names.end()};
}

std::string Home::wallpaper_path(const std::string &name) const {
    std::string user = std::string(kUserWallpapers) + "/" + name;
    if (FILE *f = std::fopen(user.c_str(), "rb")) {
        std::fclose(f);
        return user;
    }
    return assets_ + "/wallpapers/" + name;
}

void Home::load_wallpaper_image() {
    destroy(wallpaper_.sharp);
    destroy(wallpaper_.blurred);
    wallpaper_ = load_wallpaper(wallpaper_path(layout_.wallpaper.empty() ? kDefaultWallpaper : layout_.wallpaper),
                                w_, h_, shell::kBackdropPath);
    mark_dirty();
}

bool Home::night_now() const {
    if (layout_.appearance == "day") return false;
    if (layout_.appearance == "night") return true;
    std::time_t now = std::time(nullptr);
    std::tm local;
    localtime_r(&now, &local);
    return local.tm_hour >= kNightFrom || local.tm_hour < kNightTo;
}

void Home::open_settings() {
    refresh_settings();
    settings_.focus = 0;
    settings_.show();
}

void Home::refresh_settings() {
    auto stem = [](const std::string &file) { return file.substr(0, file.rfind('.')); };
    std::string details[4];
    // Arrows on the rows Left/Right change.
    auto choice = [](const std::string &value) { return "\u2039  " + value + "  \u203a"; };
    details[0] = choice(stem(layout_.wallpaper.empty() ? kDefaultWallpaper : layout_.wallpaper));
    details[1] = choice(layout_.appearance == "day"     ? "Always day"
                        : layout_.appearance == "night" ? "Always night"
                                                        : "Automatic");
    details[2] = layout_.hidden.empty() ? "None hidden" : std::to_string(layout_.hidden.size()) + " hidden";
    settings_.rows[0].thumb = wallpaper_.sharp;
    for (int i = 0; i < 4; i++) {
        destroy(settings_.rows[i].detail);
        if (!details[i].empty()) settings_.rows[i].detail = render_text(label_font_, details[i]);
    }
    mark_dirty();
}

void Home::settings_key(SDL_Keycode key) {
    int row = settings_.focus;
    int step = key == SDLK_LEFT ? -1 : 1;
    bool cycle = (key == SDLK_LEFT || key == SDLK_RIGHT || key == SDLK_RETURN) && row <= 1;
    if (key == SDLK_UP || key == SDLK_DOWN || key == SDLK_ESCAPE || key == SDLK_AC_BACK) {
        menu_key(settings_, key);
        return;
    }
    if (cycle) {
        auto next = [step](const std::vector<std::string> &options, const std::string &current) {
            auto it = std::find(options.begin(), options.end(), current);
            int i = it == options.end() ? 0 : int(it - options.begin());
            return options[(i + step + options.size()) % options.size()];
        };
        std::vector<std::string> names = wallpaper_names();
        if (row == 0 && !names.empty()) {
            layout_.wallpaper = next(names, layout_.wallpaper.empty() ? kDefaultWallpaper : layout_.wallpaper);
            if (layout_.wallpaper == kDefaultWallpaper) layout_.wallpaper.clear();
            load_wallpaper_image();
        } else if (row == 1) {
            layout_.appearance = next({"auto", "day", "night"}, layout_.appearance);
            night_.target = night_now() ? 1 : 0;
        }
    } else if (key == SDLK_RETURN && row == 2) {
        layout_.hidden.clear();
        rebuild_tiles();
    } else if (key == SDLK_RETURN && row == 3) {
        layout_.order.clear();
        layout_.hidden.clear();
        rebuild_tiles();
    } else {
        return;
    }
    if (row >= 2) {
        if (!layout_path_.empty()) layout_.save(layout_path_);
    } else {
        save_layout();
    }
    refresh_settings();
}

// --- Apps and layout -------------------------------------------------------

void Home::set_apps(const std::vector<App> &apps) {
    apps_ = apps;
    rebuild_tiles();
}

void Home::set_app_meta(std::map<std::string, AppMeta> meta) {
    app_meta_ = std::move(meta);
    dock_warm_index_ = 0;
    if (!next_dock_warm_ms_) next_dock_warm_ms_ = shell::now_ms() + kDockWarmInitialMs;
}

void Home::set_running_apps(std::set<std::string> running) {
    running_apps_ = std::move(running);
}

void Home::set_layout_path(const std::string &path) {
    layout_path_ = path;
    if (!layout_.load(path)) layout_ = {};
    load_wallpaper_image();
    night_.snap(night_now() ? 1 : 0);
    rebuild_tiles();
}

void Home::load_icons_now(int timeout_ms) {
    std::vector<std::string> paths;
    for (const Tile &t : tiles_) paths.push_back(t.app.icon);
    icons_.load_now(paths, timeout_ms);
    for (Tile &t : tiles_) t.cached = false;
    tile_dirty_ = true;
    mark_dirty();
}

void Home::save_layout() {
    layout_.order.clear();
    for (const Tile &t : tiles_) layout_.order.push_back(t.app.id);
    if (!layout_path_.empty()) layout_.save(layout_path_);
}

void Home::rebuild_tiles() {
    bool on_pill = row_ == kPill && !tiles_.empty();
    int pill_col = col_;
    std::string focused;
    if (!on_pill && !tiles_.empty()) focused = tiles_[tile_index(row_, col_)].app.id;

    // Keep tiles that stay, with their textures and positions, so they slide.
    std::map<std::string, Tile> old;
    for (Tile &t : tiles_) old[t.app.id] = std::move(t);
    tiles_.clear();
    for (const App &app : layout_.apply(apps_)) {
        auto it = old.find(app.id);
        if (it != old.end() && it->second.app.title == app.title) {
            tiles_.push_back(std::move(it->second));
            tiles_.back().app = app;
            old.erase(it);
            continue;
        }
        Tile t;
        t.app = app;
        t.name = render_text(tile_font_, app.title);
        t.label = render_text(label_font_, app.title);
        tiles_.push_back(std::move(t));
    }
    for (auto &entry : old) {
        destroy(entry.second.name);
        destroy(entry.second.label);
    }
    // New tiles start in their slot rather than flying in.
    for (int i = 0; i < int(tiles_.size()); i++) {
        Tile &t = tiles_[i];
        if (t.x.target == 0 && t.y.target == 0) {
            int row, col;
            index_to_slot(i, &row, &col);
            Rect r = tile_rect(row, col);
            t.x.snap(r.x);
            t.y.snap(r.y);
        }
    }

    if (tiles_.empty()) {
        moving_ = false;
        move_focus(kPill, on_pill ? pill_col : 0, 0, 0);
        return;
    }
    int row = 0, col = 0;
    if (on_pill) {
        row = kPill;
        col = pill_col;
    } else {
        for (int i = 0; i < int(tiles_.size()); i++) {
            if (tiles_[i].app.id == focused) index_to_slot(i, &row, &col);
        }
    }
    row_ = col_ = -2;  // force a fresh focus, not a bump
    move_focus(row, col, 0, 0, !on_pill);
    for (Tile &t : tiles_) {
        t.focus.snap(t.focus.target);
        t.cached = false;
    }
    tile_dirty_ = true;
    mark_dirty();
}

int Home::dock_count() const { return std::min<int>(kCols, int(tiles_.size())); }

int Home::row_count() const {
    if (tiles_.empty()) return 0;
    int grid = int(tiles_.size()) - dock_count();
    return 1 + (grid + kCols - 1) / kCols;
}

int Home::row_length(int row) const {
    if (row == kPill) return Pill::kButtons;
    if (row == 0) return dock_count();
    int first = dock_count() + (row - 1) * kCols;
    return std::clamp(int(tiles_.size()) - first, 0, kCols);
}

int Home::tile_index(int row, int col) const {
    return row == 0 ? col : dock_count() + (row - 1) * kCols + col;
}

void Home::index_to_slot(int index, int *row, int *col) const {
    if (index < kCols) {
        *row = 0;
        *col = index;
    } else {
        *row = 1 + (index - kCols) / kCols;
        *col = (index - kCols) % kCols;
    }
}

Rect Home::tile_rect(int row, int col) const {
    float y = row == 0 ? kDockTop : kGridTop + (row - 1) * kRowPitch;
    return {kLeft + col * (kTileW + kGapX), y, kTileW, kTileH};
}

void Home::set_status(const std::string &message) {
    destroy(status_);
    if (!message.empty()) status_ = render_text(pill_font_, message);
    mark_dirty();
}

// --- Focus and keys --------------------------------------------------------

void Home::move_focus(int row, int col, int dx, int dy, bool scroll) {
    row = std::clamp(row, kPill, row_count() - 1);
    col = std::clamp(col, 0, row_length(row) - 1);
    if (row == row_ && col == col_ && (dx || dy)) {
        // Nowhere to go: bump toward the edge and back.
        if (row != kPill) {
            Tile &t = tiles_[tile_index(row, col)];
            t.lean_x.v += dx * 9;
            t.lean_y.v += dy * 9;
            mark_dirty();
        }
        return;
    }
    if (row != row_ || col != col_) interrupt_tile_close();
    mark_dirty();
    tile_dirty_ = true;
    if (row != kPill) {
        // The new tile settles in from the side focus came from.
        Tile &t = tiles_[tile_index(row, col)];
        t.lean_x.snap(-dx);
        t.lean_y.snap(-dy);
        t.lean_x.target = t.lean_y.target = 0;
    }
    row_ = row;
    col_ = col;
    if (row == 0) dock_col_ = col;
    if (row >= 0 && !tiles_.empty()) {
        focus_settled_at_ms_ = shell::now_ms() + kFocusPreloadDelayMs;
        focus_preloaded_ = false;
    } else {
        focus_preloaded_ = true;
    }

    for (Tile &t : tiles_) t.focus.target = 0;
    if (row != kPill) tiles_[tile_index(row, col)].focus.target = 1;
    for (int i = 0; i < Pill::kButtons; i++) pill_focus_[i].target = row == kPill && col == i ? 1 : 0;

    if (!scroll) return;
    // The first grid row rises to y 300; later rows keep the focused row in view.
    float target = 0;
    if (row >= 1) {
        float top = kGridTop + (row - 1) * kRowPitch;
        target = std::max(kGridTop - 300, top - 540);
    }
    scroll_.target = target;
    grid_.target = row >= 1 ? 1 : 0;
}

std::vector<float> Home::scroll_stops() const {
    // The same resting places the D-pad scrolls to, one per row.
    std::vector<float> stops{0};
    for (int row = 1; row < row_count(); row++) {
        float top = kGridTop + (row - 1) * kRowPitch;
        float stop = std::max(kGridTop - 300, top - 540);
        if (stop > stops.back() + 1) stops.push_back(stop);
    }
    return stops;
}

void Home::key_down(SDL_Keycode key, bool repeat) {
    if (pointer_) {
        // Back to the D-pad: scroll to wherever focus is.
        pointer_ = false;
        if (row_ >= 1 || scroll_.target > 0) move_focus(row_, col_, 0, 0);
    }
    if (key == SDLK_RETURN) {
        if (!repeat) {
            holding_ = true;
            held_long_ = hold_pointer_ = false;
            hold_start_ms_ = shell::now_ms();
            // Start a silent preload while OK is pressed (~180 ms before key_up),
            // giving a head start without affecting the 600 ms long-press menu.
            if (row_ >= 0 && !tiles_.empty() && !moving_ && !tile_menu_.open && !settings_.open) {
                maybe_preload(tiles_[tile_index(row_, col_)].app.id, kMinMemKeyDownPreloadMb);
            }
        }
        return;
    }
    press(key);
}

void Home::key_up(SDL_Keycode key) {
    if (key != SDLK_RETURN || !holding_ || hold_pointer_) return;
    holding_ = false;
    if (!held_long_) press(SDLK_RETURN);
}

void Home::press(SDL_Keycode key) {
    if (settings_.open) {
        settings_key(key);
        return;
    }
    if (tile_menu_.open) {
        if (menu_key(tile_menu_, key) == MenuResult::kChosen) {
            if (tile_menu_.focus == 0) {
                moving_ = true;
                wiggle_.target = 1;
            } else if (row_ != kPill && !tiles_.empty()) {
                int idx = tile_index(row_, col_);
                layout_.hidden.push_back(tiles_[idx].app.id);
                destroy(tiles_[idx].name);
                destroy(tiles_[idx].label);
                tiles_.erase(tiles_.begin() + idx);
                save_layout();
                rebuild_tiles();
            }
        }
        return;
    }
    if (moving_) {
        move_key(key);
        return;
    }
    switch (key) {
    case SDLK_LEFT: move_focus(row_, col_ - 1, -1, 0); break;
    case SDLK_RIGHT: move_focus(row_, col_ + 1, 1, 0); break;
    case SDLK_UP: move_focus(row_ - 1, row_ == 0 ? 0 : col_, 0, -1); break;
    case SDLK_DOWN: move_focus(row_ + 1, row_ == kPill ? dock_col_ : col_, 0, 1); break;
    case SDLK_ESCAPE:
    case SDLK_AC_BACK:
        if (row_ >= 1) move_focus(0, dock_col_, 0, -1);
        break;
    case SDLK_RETURN: activate(); break;
    default: LOG("home: key %d", int(key)); break;
    }
}

void Home::activate() {
    if (row_ == kPill && col_ == Pill::kSettings) {
        open_settings();
    } else if (row_ == kPill) {
        request(col_ == Pill::kControl ? shell::kOpenPanel : shell::kOpenInputs);
    } else if (!tiles_.empty()) {
        // Hide the tile and dispatch the async Luna launch immediately so SAM
        // runs in parallel with rendering Home's tile-less frame (~5-16 ms).
        launched_ = tiles_[tile_index(row_, col_)].app.id;
        launches_++;
        tile_closing_ = false;
        tile_interrupted_ = false;
        hide_tile(kTileOpening);
        tile_dirty_ = true;
        publish_tile();
        launch_app(launched_);
    }
}

void Home::long_press() {
    if (row_ == kPill || moving_ || tile_menu_.open || settings_.open || tiles_.empty()) return;
    tile_menu_.focus = 0;
    tile_menu_.show();
    mark_dirty();
}

void Home::move_key(SDL_Keycode key) {
    int n = int(tiles_.size());
    int i = tile_index(row_, col_), j = i, dx = 0, dy = 0;
    switch (key) {
    case SDLK_LEFT: j = i - 1, dx = -1; break;
    case SDLK_RIGHT: j = i + 1, dx = 1; break;
    case SDLK_UP:
        dy = -1;
        if (row_ == 1) j = std::min(col_, kCols - 1);  // into the dock, at the same column
        else if (row_ > 1) j = i - kCols;
        break;
    case SDLK_DOWN:
        dy = 1;
        if (row_ == 0) j = std::min(n - 1, kCols + col_);
        else if (row_ < row_count() - 1) j = std::min(n - 1, i + kCols);
        break;
    case SDLK_RETURN:
    case SDLK_ESCAPE:
    case SDLK_AC_BACK:
        moving_ = false;
        wiggle_.target = 0;
        save_layout();
        return;
    default: return;
    }
    if (j < 0 || j >= n || j == i) {
        Tile &t = tiles_[i];
        t.lean_x.v += dx * 9;
        t.lean_y.v += dy * 9;
        mark_dirty();
        return;
    }
    Tile t = std::move(tiles_[i]);
    tiles_.erase(tiles_.begin() + i);
    tiles_.insert(tiles_.begin() + j, std::move(t));
    int row, col;
    index_to_slot(j, &row, &col);
    row_ = col_ = -2;
    move_focus(row, col, 0, 0);
}

// --- Pointer ---------------------------------------------------------------

bool Home::hit_tile(float x, float y, int *row, int *col) const {
    for (int r = 0; r < row_count(); r++) {
        for (int c = 0; c < row_length(r); c++) {
            Rect t = tile_rect(r, c);
            t.y -= scroll_.x;
            if (t.contains(x, y)) {
                *row = r;
                *col = c;
                return true;
            }
        }
    }
    return false;
}

void Home::pointer_move(float x, float y) {
    pointer_ = true;
    px_ = x;
    py_ = y;
    if (settings_.open) return menu_pointer(settings_, x, y);
    if (tile_menu_.open) return menu_pointer(tile_menu_, x, y);
    if (moving_) return;
    int row, col;
    // The Control Center takes the pointer over the pill (its input region);
    // this is for when it can't.
    int which = pill_.hit(x, y);
    if (grid_.x < 0.5f && which >= 0) {
        if (row_ != kPill || col_ != which) move_focus(kPill, which, 0, 0, false);
    } else if (hit_tile(x, y, &row, &col) && (row != row_ || col != col_)) {
        move_focus(row, col, 0, 0, false);
    }
}

void Home::pointer_hidden() {
    pointer_ = false;
    rehover_ = false;
}

void Home::options() { long_press(); }

void Home::pointer_down() {
    holding_ = hold_pointer_ = true;
    held_long_ = false;
    hold_start_ms_ = shell::now_ms();
    int row, col;
    if (!moving_ && !tile_menu_.open && !settings_.open && hit_tile(px_, py_, &row, &col)) {
        maybe_preload(tiles_[tile_index(row, col)].app.id, kMinMemKeyDownPreloadMb);
    }
}

void Home::pointer_up() {
    if (!holding_ || !hold_pointer_) return;
    holding_ = false;
    if (held_long_) return;
    // A click.
    for (Menu *m : {&settings_, &tile_menu_}) {
        if (!m->open) continue;
        if (!m->rect.contains(px_, py_)) m->hide();
        else if (menu_hit(*m, px_, py_) >= 0) press(SDLK_RETURN);
        return;
    }
    if (moving_) return press(SDLK_RETURN);  // drop
    int row, col;
    bool on_button = row_ == kPill && pill_.hit(px_, py_) == col_;
    bool over_tile = hit_tile(px_, py_, &row, &col) && row == row_ && col == col_;
    if (on_button || over_tile) activate();
}

void Home::wheel(int steps) {
    if (settings_.open || tile_menu_.open || moving_) {
        press(steps > 0 ? SDLK_UP : SDLK_DOWN);
        return;
    }
    // One row per step, snapping to the D-pad's resting places; focus goes to
    // whatever is under the pointer once the page settles.
    std::vector<float> stops = scroll_stops();
    int nearest = 0;
    for (int i = 0; i < int(stops.size()); i++) {
        if (std::abs(stops[i] - scroll_.target) < std::abs(stops[nearest] - scroll_.target)) nearest = i;
    }
    int next = std::clamp(nearest - steps, 0, int(stops.size()) - 1);
    if (stops[next] != scroll_.target) {
        interrupt_tile_close();
        tile_dirty_ = true;
        mark_dirty();
    }
    scroll_.target = stops[next];
    grid_.target = next > 0 ? 1 : 0;
    rehover_ = pointer_;
}

// --- Menus -----------------------------------------------------------------

Home::MenuResult Home::menu_key(Menu &m, SDL_Keycode key) {
    int n = int(m.rows.size());
    switch (key) {
    case SDLK_UP:
    case SDLK_DOWN: {
        int next = m.focus + (key == SDLK_DOWN ? 1 : -1);
        if (next >= 0 && next < n) {
            m.focus = next;
            m.highlight.target = float(next);
        } else {
            m.highlight.v += (key == SDLK_DOWN ? 4 : -4);  // bump at the ends
        }
        mark_dirty();
        return MenuResult::kNone;
    }
    case SDLK_RETURN:
        m.hide();
        mark_dirty();
        return MenuResult::kChosen;
    case SDLK_ESCAPE:
    case SDLK_AC_BACK:
    case SDLK_LEFT:
        m.hide();
        mark_dirty();
        return MenuResult::kClosed;
    default: return MenuResult::kNone;
    }
}

int Home::menu_hit(const Menu &m, float x, float y) const {
    if (!m.rect.contains(x, y)) return -1;
    float header = m.title.id ? kMenuTitleH : 0;
    int i = int(std::floor((y - m.rect.y - header - kMenuPad) / kMenuRowH));
    return i >= 0 && i < int(m.rows.size()) ? i : -1;
}

void Home::menu_pointer(Menu &m, float x, float y) {
    int i = menu_hit(m, x, y);
    if (i >= 0 && i != m.focus) {
        m.focus = i;
        m.highlight.target = float(i);
        mark_dirty();
    }
}

void Home::draw_menu(Painter &p, Menu &m, float x, float y, float width) {
    float a = std::clamp(m.anim.x, 0.f, 1.f);
    if (a < 0.01f) return;
    // Drops in a little as it opens, on whole pixels: text inside is rounded to
    // pixels too, and a sub-pixel offset while the spring settles made it flicker
    // between two rows.
    float header = m.title.id ? kMenuTitleH : 0;
    Rect panel{x, std::round(y - 18 * (1 - a)), width, header + 2 * kMenuPad + m.rows.size() * kMenuRowH};
    m.rect = panel;
    p.shadow(panel, kMenuRadius, 40, rgb(0x000000, 0.45f), a, a >= 0.999f);
    p.glass(panel, kMenuRadius, rgb(0x0b1016, 0.45f), a);
    if (m.title.id) {
        p.text(std::round(panel.x + kMenuPad + 26), std::round(panel.y + (header - m.title.h) / 2 + 8), m.title,
               rgb(0xffffff), a);
    }
    float top = panel.y + header;

    Rect highlight{panel.x + kMenuPad, top + kMenuPad + m.highlight.x * kMenuRowH, panel.w - 2 * kMenuPad,
                   kMenuRowH};
    p.fill(highlight, kMenuRadius - kMenuPad, rgb(0xffffff), rgb(0xffffff), a);

    for (size_t i = 0; i < m.rows.size(); i++) {
        const Menu::Row &row = m.rows[i];
        float ry = top + kMenuPad + i * kMenuRowH;
        // How much the highlight covers this row: text turns dark under it.
        float lit = std::clamp(1 - std::abs(m.highlight.x - float(i)), 0.f, 1.f);
        Color text = {1 - 0.9f * lit, 1 - 0.9f * lit, 1 - 0.88f * lit, 1};
        float tx = panel.x + kMenuPad + 26;
        p.text(std::round(tx), std::round(ry + (kMenuRowH - row.label.h) / 2), row.label, text, a);
        float right = panel.x + panel.w - kMenuPad - 26;
        if (row.thumb.id) {
            Rect thumb{right - 96, ry + (kMenuRowH - 54) / 2, 96, 54};
            p.image(thumb, 8, row.thumb, {1, 1, 1, 1}, a);
            right = thumb.x - 18;
        }
        if (row.detail.id) {
            Color dim = {text.r, text.g, text.b, 0.6f};
            p.text(std::round(right - row.detail.w), std::round(ry + (kMenuRowH - row.detail.h) / 2), row.detail,
                   dim, a);
        }
    }
}

// --- The Control Center ----------------------------------------------------

void Home::request(shell::Request r) {
    published_.request = r;
    published_.request_seq++;
    published_.request_ms = shell::now_ms();
    publish();
    // It picks the request up within a frame or two; if it isn't running,
    // launching it starts it, and it reads the request as it starts.
    uint64_t alive = shared_.control().alive_ms;
    uint64_t now = shell::now_ms();
    if ((!alive || shell::since(now, alive) > kControlAlive) && on_launch) on_launch(shell::kControlAppId, "", false);
}

void Home::launch_app(const std::string &app_id) {
    // The pill (the Control Center's window) would otherwise linger over the
    // new app until the foreground changes; it goes now.
    leaving_until_ = shell::now_ms() + kLeavingTime;
    leaving_written_ = shell::mtime_ns(shell::kForegroundPath);
    publish();
    running_apps_.insert(app_id);
    bool no_splash = false;
    auto it = app_meta_.find(app_id);
    if (it != app_meta_.end()) no_splash = it->second.no_splash;
    if (on_launch) on_launch(app_id, "", no_splash);
}

bool Home::maybe_preload(const std::string &app_id, int min_mem_mb) {
    if (!on_preload || app_id.empty()) return false;
    auto it = app_meta_.find(app_id);
    if (it == app_meta_.end() || it->second.preload_mode.empty()) return false;
    if (running_apps_.count(app_id)) return false;
    uint64_t now = shell::now_ms();
    auto pit = preloaded_at_ms_.find(app_id);
    if (pit != preloaded_at_ms_.end() && shell::since(now, pit->second) < kPreloadCooldownMs) return false;
    int avail = read_mem_available_mb();
    if (avail > 0 && avail < min_mem_mb) return false;
    preloaded_at_ms_[app_id] = now;
    running_apps_.insert(app_id);
    LOG("home: preload %s (%s, avail=%dMB)", app_id.c_str(), it->second.preload_mode.c_str(), avail);
    on_preload(app_id, it->second.preload_mode);
    return true;
}

void Home::update_preloads(bool animating) {
    if (!foreground_home_ || !focused_ || !published_.front || leaving_until_ || moving_ ||
        tile_menu_.open || settings_.open || tiles_.empty() || app_meta_.empty()) {
        return;
    }
    uint64_t now = shell::now_ms();
    if (!focus_preloaded_ && row_ >= 0 && now >= focus_settled_at_ms_) {
        focus_preloaded_ = true;
        maybe_preload(tiles_[tile_index(row_, col_)].app.id, kMinMemFocusPreloadMb);
        return;
    }
    if (!animating && next_dock_warm_ms_ && now >= next_dock_warm_ms_) {
        int dock = dock_count();
        while (dock_warm_index_ < dock) {
            const std::string &id = tiles_[dock_warm_index_++].app.id;
            if (maybe_preload(id, kMinMemDockWarmMb)) {
                next_dock_warm_ms_ = now + kDockWarmStepMs;
                return;
            }
        }
        next_dock_warm_ms_ = 0;
    }
}

bool Home::front() {
    long long prev_written = fg_.written;
    fg_.update();
    if (fg_.written != prev_written) foreground_home_ = fg_.is_home();
    if (leaving_until_ && (fg_.written != leaving_written_ || shell::now_ms() > leaving_until_)) leaving_until_ = 0;
    return foreground_home_ && !leaving_until_;
}

void Home::watch_control() {
    shell::ControlState c = shared_.control();
    if (c.request_seq != control_seq_) {
        control_seq_ = c.request_seq;
        if (c.request == shell::kOpenHomeSettings && !settings_.open) {
            tile_menu_.hide();
            move_focus(kPill, Pill::kSettings, 0, 0, false);
            open_settings();
        } else if (c.request == shell::kFocusPill && c.request_arg >= 0 && c.request_arg < Pill::kButtons) {
            // Where focus was in the pill when the Control Center closed.
            move_focus(kPill, c.request_arg, 0, 0, false);
        }
    }
    // Its pointer coming onto a pill button moves focus there, as Home's own would.
    if (c.pointer_seq != control_pointer_seq_) {
        control_pointer_seq_ = c.pointer_seq;
        bool menus = tile_menu_.open || settings_.open || moving_;
        if (c.pointer_button >= 0 && c.pointer_button < Pill::kButtons && !menus && grid_.x < 0.5f) {
            pointer_ = true;
            move_focus(kPill, c.pointer_button, 0, 0, false);
        }
    }
    // Keep it loaded: it draws the pill. Only reload while Home actually has
    // focus: another overlay (LG Settings, Home Chooser, etc.) closes Control
    // Center and takes focus, and reloading Control Center would dismiss it.
    uint64_t now = shell::now_ms();
    if (shared_.is_open() && (!c.alive_ms || shell::since(now, c.alive_ms) > kControlAlive) &&
        (!preloaded_ms_ || shell::since(now, preloaded_ms_) > kPreloadInterval) && focused_ && published_.front &&
        on_launch) {
        LOG("home: the Control Center isn't running; loading it");
        preloaded_ms_ = now;
        // A launch reaching a copy that is running after all must not open it.
        published_.preload_ms = now;
        publish();
        on_launch(shell::kControlAppId, R"({"hidden":true})", false);
    }
}

void Home::publish() {
    published_.alive_ms = shell::now_ms();
    published_.front = front();
    published_.pill_alpha = 1 - std::clamp(grid_.x, 0.f, 1.f);
    for (int i = 0; i < Pill::kButtons; i++) published_.pill_focus[i] = pill_focus_[i].x;
    shared_.set_home(published_);
}

// --- Frame -----------------------------------------------------------------

void Home::update(float dt) {
    time_ += dt;
    // The frame just drawn has the tile again (after the swap: the compositor
    // sees that frame before this).
    if (tile_back_ && on_tile_back) {
        std::string msg = (tile_interrupted_ ? "cut:" : "") + std::to_string(++tile_backs_);
        tile_interrupted_ = false;
        on_tile_back(msg);
    }
    tile_back_ = false;
    bool left_out = !launched_.empty() && shell::now_ms() < tile_hidden_until_;
    if (tile_left_out_ && !left_out) {
        tile_back_ = true;
        tile_closing_ = false;
        mark_dirty(2);
    }
    tile_left_out_ = left_out;
    if (icons_.upload_ready()) {
        for (Tile &t : tiles_) t.cached = false;
        tile_dirty_ = true;
        mark_dirty();
    }

    if (holding_ && !held_long_) {
        int row, col;
        bool on_focus = !hold_pointer_ || (hit_tile(px_, py_, &row, &col) && row == row_ && col == col_);
        if (shell::since(shell::now_ms(), hold_start_ms_) >= kLongPressMs && on_focus) {
            held_long_ = true;
            long_press();
        }
    }
    if (rehover_ && std::abs(scroll_.x - scroll_.target) < 2 && std::abs(scroll_.v) < 20) {
        rehover_ = false;
        pointer_move(px_, py_);
    }

    bool animating = false;
    auto step_px = [&](Spring &s, float stiff, float damp) {
        if (s.step(dt, stiff, damp, 0.05f, 0.5f)) animating = true;
    };
    auto step_unit = [&](Spring &s, float stiff, float damp) {
        if (s.step(dt, stiff, damp)) animating = true;
    };

    for (int i = 0; i < int(tiles_.size()); i++) {
        Tile &t = tiles_[i];
        int row, col;
        index_to_slot(i, &row, &col);
        Rect slot = tile_rect(row, col);
        t.x.target = slot.x;
        t.y.target = slot.y;
        step_px(t.x, kSlideStiffness, kSlideDamping);
        step_px(t.y, kSlideStiffness, kSlideDamping);

        // While the pointer rests on the focused tile, it leans toward it.
        float lx = 0, ly = 0;
        bool menus = tile_menu_.open || settings_.open;
        if (pointer_ && !menus && !moving_ && row == row_ && col == col_) {
            Rect r = slot;
            r.y -= scroll_.x;
            if (r.contains(px_, py_)) {
                lx = std::clamp((px_ - (r.x + r.w / 2)) / (r.w / 2), -1.f, 1.f) * 0.8f;
                ly = std::clamp((py_ - (r.y + r.h / 2)) / (r.h / 2), -1.f, 1.f) * 0.8f;
            }
        }
        t.lean_x.target = lx;
        t.lean_y.target = ly;
        step_unit(t.focus, kFocusStiffness, kFocusDamping);
        step_unit(t.lean_x, kLeanStiffness, kLeanDamping);
        step_unit(t.lean_y, kLeanStiffness, kLeanDamping);
    }
    for (Spring &s : pill_focus_) step_unit(s, kFocusStiffness, kFocusDamping);
    for (Menu *m : {&tile_menu_, &settings_}) {
        step_unit(m->anim, kFocusStiffness, kFocusDamping);
        step_unit(m->highlight, kFocusStiffness, kFocusDamping);
    }
    step_unit(wiggle_, kFocusStiffness, kFocusDamping);
    if (moving_ && wiggle_.x > 0.001f) animating = true;
    step_unit(night_, kScrollStiffness * 0.3f, kScrollDamping * 0.6f);  // a slow fade
    step_px(scroll_, kScrollStiffness, kScrollDamping);
    step_unit(grid_, kScrollStiffness, kScrollDamping);
    if (pill_.refresh_clock()) {
        float nt = night_now() ? 1.f : 0.f;
        if (night_.target != nt) {
            night_.target = nt;
            mark_dirty();
        }
    }
    watch_control();
    publish();
    update_preloads(animating);
    publish_tile();
    // Don't burn GPU rendering when hidden behind another app (unless we still
    // need to present the tile-less frame right after launching).
    bool allow_render = foreground_home_ || leaving_until_ != 0;
    needs_render_ = allow_render && (animating || dirty_ > 0 || tile_back_);
    if (needs_render_ && dirty_ > 0) dirty_--;
}

void Home::focus_gained() {
    focused_ = true;
    holding_ = false;
    // Back from the app last opened from a tile: the file still names it
    // (settings-key writes Home's id a moment later), and the compositor is
    // shrinking it into the tile.
    front();
    if (!launched_.empty() && fg_.id == launched_) {
        tile_closing_ = true;
        tile_interrupted_ = false;
        hide_tile(kTileClosing);
    }
    // Force foreground_home_ true until the foreground file catches up, and
    // redraw immediately so the tile-less frame hits the compositor at once.
    foreground_home_ = true;
    dock_warm_index_ = 0;
    next_dock_warm_ms_ = shell::now_ms() + kDockWarmInitialMs;
    if (on_refresh_running) on_refresh_running();
    mark_dirty(2);
}

void Home::focus_lost() {
    focused_ = false;
    holding_ = false;
    held_long_ = false;
    hold_start_ms_ = 0;
}

void Home::hide_tile(uint64_t ms) {
    tile_hidden_until_ = shell::now_ms() + ms;
    tile_left_out_ = true;  // from the next frame, not the next update
    mark_dirty(2);
}

void Home::interrupt_tile_close() {
    if (!tile_closing_) return;
    tile_closing_ = false;
    tile_hidden_until_ = 0;
    tile_interrupted_ = true;
    mark_dirty(2);
}

bool Home::tile_hidden(int index) const { return tile_left_out_ && tiles_[index].app.id == launched_; }

void Home::tile_colors(const Tile &t, Color *top, Color *bottom) const {
    uint32_t color = t.app.color;
    bool seamless = icons_.edge_color(t.app.icon, &color);
    // A gentle vertical gradient, flat where it has to meet the icon's edge.
    *top = seamless ? rgb(color) : shade(color, 1.15f, 0.06f);
    *bottom = seamless ? rgb(color) : shade(color, 0.85f);
}

std::string Home::tile_json(int index) {
    const Tile &t = tiles_[index];
    int row, col;
    index_to_slot(index, &row, &col);
    Rect slot = tile_rect(row, col);
    slot.y -= scroll_.target;
    float k = 1 + kFocusScale * t.focus.target;
    Rect s = slot.scaled(k);
    Color top, bottom;
    tile_colors(t, &top, &bottom);
    auto hex = [](Color c) {
        char buf[8];
        std::snprintf(buf, sizeof buf, "#%02x%02x%02x", int(std::lround(c.r * 255)), int(std::lround(c.g * 255)),
                      int(std::lround(c.b * 255)));
        return std::string(buf);
    };
    // Ids and paths come from LG's app list: no quotes or backslashes to escape.
    Texture icon = icons_.get(t.app.icon);
    float ih = icon.id ? kIconSize * k : 0, iw = icon.id ? ih * icon.w / icon.h : 0;
    char json[512];
    std::snprintf(json, sizeof json,
                  R"({"n":%d,"id":"%s","x":%.1f,"y":%.1f,"w":%.1f,"h":%.1f,"r":%.1f,"top":"%s","bottom":"%s",)"
                  R"("icon":"%s","iw":%.1f,"ih":%.1f,"ir":%.1f,"sx":%.2f,"sy":%.2f,"shine":%.2f,"shadow":%.2f})",
                  launches_, t.app.id.c_str(), s.x, s.y, s.w, s.h, kRadius * k, hex(top).c_str(),
                  hex(bottom).c_str(), icon.id ? t.app.icon.c_str() : "", iw, ih, kIconRadius * k, kShineX, kShineY,
                  kShineStrength * t.focus.target, t.focus.target);
    return json;
}

void Home::publish_tile() {
    if (!tile_dirty_ || launched_.empty() || !on_tile) return;
    tile_dirty_ = false;
    std::string json;
    for (int i = 0; i < int(tiles_.size()); i++) {
        if (tiles_[i].app.id == launched_) json = tile_json(i);
    }
    if (json.empty()) {
        launched_.clear();  // hidden or uninstalled
    }
    if (json == tile_sent_) return;
    tile_sent_ = json;
    on_tile(json);
}

void Home::draw_tile(Painter &p, int index) {
    if (tile_hidden(index)) return;
    Tile &tile = tiles_[index];
    int row, col;
    index_to_slot(index, &row, &col);
    float f = std::max(0.f, tile.focus.x);
    Rect r{tile.x.x, tile.y.x - scroll_.x, kTileW, kTileH};
    if (r.y > h_ + 40 || r.y + r.h < -80) return;
    bool picked = moving_ && row == row_ && col == col_;
    float k = 1 + kFocusScale * f + (picked ? 0.04f * wiggle_.x : 0);
    Rect s = r.scaled(k);
    s.x += tile.lean_x.x * kLeanPixels * f;
    s.y += tile.lean_y.x * kLeanPixels * f;
    if (picked) p.set_rotation(kWiggleAngle * wiggle_.x * std::sin(time_ * kWiggleSpeed));

    if (f > 0.01f) {
        Rect shadow = s;
        shadow.y += 16 * f;
        p.shadow(shadow, kRadius, 30, rgb(0x000000, 0.55f), f);
    }
    // The shine moves with the lean and rests once the tile is still.
    float sx = kShineX + tile.lean_x.x * kShineTravel, sy = kShineY + tile.lean_y.x * kShineTravel;
    if (!tile.cached) {
        tile.icon = icons_.get(tile.app.icon);
        tile_colors(tile, &tile.top, &tile.bottom);
        tile.cached = true;
    }
    float radius = kRadius * k;
    p.fill(s, radius, tile.top, tile.bottom);

    if (tile.icon.id) {
        float ih = kIconSize * k, iw = ih * tile.icon.w / tile.icon.h;
        Rect r_icon{s.x + (s.w - iw) / 2, s.y + (s.h - ih) / 2, iw, ih};
        p.image(r_icon, kIconRadius * k, tile.icon);
    } else {
        Rect name{s.x + (s.w - tile.name.w * k) / 2, s.y + (s.h - tile.name.h * k) / 2, tile.name.w * k,
                  tile.name.h * k};
        p.image(name, 0, tile.name, rgb(0xffffff));
    }
    // Over the icon too, so the whole tile catches the light like a sheet of glass.
    p.shine(s, radius, sx, sy, kShineStrength * f);
    p.set_rotation(0);

    if (row >= 1 && f > 0.005f) {
        p.text(std::round(r.x + (r.w - tile.label.w) / 2), std::round(s.y + s.h + 14), tile.label,
               rgb(0xffffff, 0.95f), f);
    }
}

void Home::render(Painter &p) {
    float g = std::clamp(grid_.x, 0.f, 1.f);
    float n = std::clamp(night_.x, 0.f, 1.f);
    p.set_backdrop(wallpaper_.blurred);
    // Wallpaper: single opaque pass combining sharp/blurred crossfade, night
    // tint and grid dimming (no blending, no redundant full-screen passes).
    p.wallpaper(wallpaper_.sharp, wallpaper_.blurred, g,
                rgb(0x050a1a, 0.45f), rgb(0x050a1a, 0.55f), n,
                0.35f, 0.45f, g);

    // Glass dock behind the first row, dimmed with the wallpaper in the grid;
    // smoky rather than milky at night. Skipped once scrolled off screen.
    Rect first = tile_rect(0, 0), last = tile_rect(0, kCols - 1);
    Rect dock{first.x - kDockPad, first.y - kDockPad - scroll_.x, last.x + last.w - first.x + 2 * kDockPad,
              kTileH + 2 * kDockPad};
    if (dock.y + dock.h + 40 > 0 && dock.y - 40 < h_) {
        p.shadow(dock, 46, 40, rgb(0x000000, 0.25f), 1.f, true);
        Color glass = mix(rgb(0xffffff, 0.12f), rgb(0x0b1016, 0.40f), n);
        p.glass(dock, 46, glass, 1.f, 0.35f * g, 0.45f * g);
    }

    // Unfocused tiles first, so the focused one is drawn over its neighbours.
    int focused = row_ == kPill || tiles_.empty() ? -1 : tile_index(row_, col_);
    for (int i = 0; i < int(tiles_.size()); i++) {
        if (i != focused) draw_tile(p, i);
    }
    if (focused >= 0) draw_tile(p, focused);
    // No apps: why, in the middle of the dock.
    if (tiles_.empty() && status_.id) {
        p.text(std::round(dock.x + (dock.w - status_.w) / 2), std::round(dock.y + (dock.h - status_.h) / 2), status_,
               rgb(0xffffff), 1 - g);
    }

    // Menus over everything, with the screen dimmed behind them.
    // (The pill is the Control Center's, above this window: it isn't dimmed.)
    float dim = std::max(std::clamp(tile_menu_.anim.x, 0.f, 1.f), std::clamp(settings_.anim.x, 0.f, 1.f));
    if (dim > 0.01f) {
        p.fill({0, 0, float(w_), float(h_)}, 0, rgb(0x000000, 0.30f), rgb(0x000000, 0.30f), dim);
        // The tile being edited stays bright above the dimming.
        if (tile_menu_.anim.x > 0.01f && focused >= 0) draw_tile(p, focused);
    }
    if (focused >= 0) {
        // Below the tile, or above it when there's no room.
        Rect t{tiles_[focused].x.x, tiles_[focused].y.x - scroll_.x, kTileW, kTileH};
        float mh = 2 * kMenuPad + tile_menu_.rows.size() * kMenuRowH;
        int row, col;
        index_to_slot(focused, &row, &col);
        float my = t.y + t.h + (row >= 1 ? 72 : 28);  // clear of the caption in the grid
        if (my + mh > h_ - 20) my = t.y - 28 - mh;
        draw_menu(p, tile_menu_, t.x, my, kTileMenuW);
    }
    // Drops from the pill's corner, like Inputs and the Control Center.
    Rect pill = pill_.rect();
    draw_menu(p, settings_, pill.x + pill.w - kSettingsW, pill.y + pill.h + 14, kSettingsW);
}
