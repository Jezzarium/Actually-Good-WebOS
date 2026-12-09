#pragma once

// Drawing primitives on GLES2: specialized shaders for wallpaper compositing,
// plain/rounded fills and textures, frosted glass, soft shadows and highlights.

#include <SDL_opengles2.h>
#include <SDL_ttf.h>

#include <cstdint>
#include <string>

struct Color {
    float r, g, b, a;
};

// 0xRRGGBB plus alpha.
inline Color rgb(uint32_t hex, float a = 1) {
    return {((hex >> 16) & 0xff) / 255.f, ((hex >> 8) & 0xff) / 255.f, (hex & 0xff) / 255.f, a};
}

inline Color mix(Color a, Color b, float t) {
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t};
}

struct Rect {
    float x, y, w, h;

    // Scaled about its centre.
    Rect scaled(float s) const {
        return {x + w * (1 - s) / 2, y + h * (1 - s) / 2, w * s, h * s};
    }
    Rect inset(float d) const { return {x + d, y + d, w - 2 * d, h - 2 * d}; }
    bool contains(float px, float py) const { return px >= x && px < x + w && py >= y && py < y + h; }
};

struct Texture {
    GLuint id = 0;
    int w = 0, h = 0;
};

// pixels: RGBA, 8 bits per channel, rows top first.
// mipmap: generate mipmaps (when supported) for sharper, cache-friendly downscaling.
Texture upload_rgba(const void *pixels, int w, int h, bool mipmap = false);
void destroy(Texture &t);

// White text, to be tinted when drawn.
Texture render_text(TTF_Font *font, const std::string &text);

class Painter {
public:
    bool init(int screen_w, int screen_h);

    // The blurred wallpaper that glass shows through.
    void set_backdrop(const Texture &blurred) { backdrop_ = blurred; }
    // Rotates everything drawn after it about each shape's centre, until reset to 0.
    void set_rotation(float radians);

    // Single-pass opaque wallpaper: crossfades sharp and blurred, applies the
    // night tint gradient and the grid dimming gradient with blending disabled.
    void wallpaper(const Texture &sharp, const Texture &blurred, float blur_mix,
                   Color night_top, Color night_bottom, float night_mix,
                   float dim_top, float dim_bottom, float dim_mix);

    void fill(Rect r, float radius, Color top, Color bottom, float opacity = 1);
    // A soft white highlight centred at (sx, sy), in 0..1 of the rect, drawn
    // over whatever is already there (tile and icon alike).
    void shine(Rect r, float radius, float sx, float sy, float strength);
    void image(Rect r, float radius, const Texture &t, Color tint = {1, 1, 1, 1}, float opacity = 1);
    // Text texture at its natural size with its top-left at (x, y).
    void text(float x, float y, const Texture &t, Color color, float opacity = 1);
    // Frosted glass: the blurred wallpaper behind r, mixed toward tint by tint.a.
    // dim_top/dim_bottom apply a vertical black dimming factor (matching the
    // wallpaper's grid dim so no separate full-screen pass is needed).
    void glass(Rect r, float radius, Color tint, float opacity = 1,
               float dim_top = 0, float dim_bottom = 0);
    // Opaque dark glass inside a faint light rim, used over apps where no
    // blurred backdrop is available.
    void dark_glass(Rect r, float radius, float opacity = 1);
    // Soft shadow of the rounded rect r, spread over blur pixels on each side.
    // hollow: skip the opaque inner rectangle (safe when an opaque un-offset
    // shape of the same rect and radius is drawn over the shadow).
    void shadow(Rect r, float radius, float blur, Color color, float opacity = 1, bool hollow = false);

private:
    struct Prog {
        GLuint id = 0;
        GLint u_quad = -1, u_rect = -1, u_screen = -1, u_angle = -1;
        GLint u_half_r = -1, u_radius = -1, u_c0 = -1, u_c1 = -1;
        GLint u_tex = -1, u_tex1 = -1, u_blur = -1, u_shine = -1;
        GLint u_mix = -1, u_night_rgb = -1, u_night_a = -1, u_dim_a = -1;
        float angle = 0;
    };

    bool build_prog(Prog &p, const char *vs, const char *fs);
    void use(Prog &p);
    void set_blend(bool enable);
    void bind_tex(GLuint id);
    void set_angle_uniform(Prog &p);
    void set_rounded_uniforms(Prog &p, Rect r, float radius);

    int screen_w_ = 0, screen_h_ = 0;
    float angle_ = 0;
    bool blend_ = true;
    GLuint cur_prog_ = 0;
    Texture backdrop_;

    Prog wp_single_, wp_mix_;
    Prog plain_fill_, plain_tex_;
    Prog rounded_fill_, rounded_tex_;
    Prog glass_, shadow_, shine_;
};
