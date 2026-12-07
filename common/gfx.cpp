#include "gfx.h"

#include "log.h"

#include <cmath>
#include <cstring>

namespace {

GLuint g_bound_tex0 = 0;

// --- Vertex shaders --------------------------------------------------------

// Full-screen unit quad (0..1 -> NDC) for single-pass wallpaper.
const char *kVsWallpaper = R"(
attribute vec2 a_pos;
varying mediump vec2 v_uv;
void main() {
    v_uv = a_pos;
    gl_Position = vec4(a_pos.x * 2.0 - 1.0, 1.0 - a_pos.y * 2.0, 0.0, 1.0);
}
)";

// Axis-aligned (unrotated) quad with UV / vertical gradient coordinate.
const char *kVsPlain = R"(
attribute vec2 a_pos;
uniform vec4 u_quad;
uniform vec2 u_screen;
varying mediump vec2 v_uv;
void main() {
    vec2 p = u_quad.xy + a_pos * u_quad.zw;
    v_uv = a_pos;
    vec2 ndc = p / u_screen * 2.0 - 1.0;
    gl_Position = vec4(ndc.x, -ndc.y, 0.0, 1.0);
}
)";

// Rounded-rect quad (supports rotation and larger shadow quads).
// Outputs v_p relative to the shape's centre, v_uv (0..1), and v_bg_uv (screen 0..1).
const char *kVsRounded = R"(
attribute vec2 a_pos;
uniform vec4 u_quad;
uniform vec4 u_rect;
uniform vec2 u_screen;
uniform float u_angle;
varying highp vec2 v_p;
varying mediump vec2 v_uv;
varying mediump vec2 v_bg_uv;
void main() {
    vec2 p = u_quad.xy + a_pos * u_quad.zw;
    vec2 c = u_rect.xy + u_rect.zw * 0.5;
    v_p = p - c;
    v_uv = a_pos;
    if (u_angle != 0.0) {
        float s = sin(u_angle), k = cos(u_angle);
        p = c + mat2(k, s, -s, k) * v_p;
    }
    v_bg_uv = p / u_screen;
    vec2 ndc = v_bg_uv * 2.0 - 1.0;
    gl_Position = vec4(ndc.x, -ndc.y, 0.0, 1.0);
}
)";

// Shine quad: precomputes the normalized ellipse offset in the vertex shader.
const char *kVsShine = R"(
attribute vec2 a_pos;
uniform vec4 u_quad;
uniform vec4 u_rect;
uniform vec2 u_screen;
uniform float u_angle;
uniform vec3 u_shine;
varying highp vec2 v_p;
varying mediump vec2 v_sp;
void main() {
    vec2 p = u_quad.xy + a_pos * u_quad.zw;
    vec2 c = u_rect.xy + u_rect.zw * 0.5;
    v_p = p - c;
    v_sp = (a_pos - u_shine.xy) * vec2(1.0, u_rect.w / u_rect.z * 1.6);
    if (u_angle != 0.0) {
        float s = sin(u_angle), k = cos(u_angle);
        p = c + mat2(k, s, -s, k) * v_p;
    }
    vec2 ndc = p / u_screen * 2.0 - 1.0;
    gl_Position = vec4(ndc.x, -ndc.y, 0.0, 1.0);
}
)";

// --- Fragment shaders ------------------------------------------------------

const char *kFsWpSingle = R"(
precision mediump float;
uniform sampler2D u_tex;
uniform mediump vec3 u_night_rgb;
uniform mediump vec2 u_night_a;
uniform mediump vec2 u_dim_a;
varying mediump vec2 v_uv;
void main() {
    mediump vec3 c = texture2D(u_tex, v_uv).rgb;
    mediump float na = mix(u_night_a.x, u_night_a.y, v_uv.y);
    c = mix(c, u_night_rgb, na);
    mediump float da = mix(u_dim_a.x, u_dim_a.y, v_uv.y);
    c *= 1.0 - da;
    gl_FragColor = vec4(c, 1.0);
}
)";

const char *kFsWpMix = R"(
precision mediump float;
uniform sampler2D u_tex;
uniform sampler2D u_tex1;
uniform mediump float u_mix;
uniform mediump vec3 u_night_rgb;
uniform mediump vec2 u_night_a;
uniform mediump vec2 u_dim_a;
varying mediump vec2 v_uv;
void main() {
    mediump vec3 s = texture2D(u_tex, v_uv).rgb;
    mediump vec3 b = texture2D(u_tex1, v_uv).rgb;
    mediump vec3 c = mix(s, b, u_mix);
    mediump float na = mix(u_night_a.x, u_night_a.y, v_uv.y);
    c = mix(c, u_night_rgb, na);
    mediump float da = mix(u_dim_a.x, u_dim_a.y, v_uv.y);
    c *= 1.0 - da;
    gl_FragColor = vec4(c, 1.0);
}
)";

const char *kFsPlainFill = R"(
precision mediump float;
uniform mediump vec4 u_c0;
uniform mediump vec4 u_c1;
varying mediump vec2 v_uv;
void main() {
    gl_FragColor = mix(u_c0, u_c1, v_uv.y);
}
)";

const char *kFsPlainTex = R"(
precision mediump float;
uniform sampler2D u_tex;
uniform mediump vec4 u_c0;
varying mediump vec2 v_uv;
void main() {
    gl_FragColor = texture2D(u_tex, v_uv) * u_c0;
}
)";

const char *kFsRoundedFill = R"(
precision mediump float;
uniform highp vec2 u_half_r;
uniform highp float u_radius;
uniform mediump vec4 u_c0;
uniform mediump vec4 u_c1;
varying highp vec2 v_p;
varying mediump vec2 v_uv;
void main() {
    highp vec2 q = abs(v_p) - u_half_r;
    highp float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - u_radius;
    mediump float cover = clamp(0.5 - d, 0.0, 1.0);
    mediump vec4 c = mix(u_c0, u_c1, v_uv.y);
    gl_FragColor = vec4(c.rgb, c.a * cover);
}
)";

const char *kFsRoundedTex = R"(
precision mediump float;
uniform highp vec2 u_half_r;
uniform highp float u_radius;
uniform mediump vec4 u_c0;
uniform sampler2D u_tex;
varying highp vec2 v_p;
varying mediump vec2 v_uv;
void main() {
    highp vec2 q = abs(v_p) - u_half_r;
    highp float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - u_radius;
    mediump float cover = clamp(0.5 - d, 0.0, 1.0);
    mediump vec4 c = texture2D(u_tex, v_uv) * u_c0;
    gl_FragColor = vec4(c.rgb, c.a * cover);
}
)";

const char *kFsGlass = R"(
precision mediump float;
uniform highp vec2 u_half_r;
uniform highp float u_radius;
uniform mediump vec4 u_c0;
uniform mediump vec4 u_c1;   // x: opacity, y: dim_top, z: dim_bottom
uniform sampler2D u_tex;
varying highp vec2 v_p;
varying mediump vec2 v_bg_uv;
void main() {
    highp vec2 q = abs(v_p) - u_half_r;
    highp float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - u_radius;
    mediump float cover = clamp(0.5 - d, 0.0, 1.0);
    mediump vec3 behind = texture2D(u_tex, v_bg_uv).rgb;
    mediump vec3 rgb = mix(behind, u_c0.rgb, u_c0.a);
    rgb = min(rgb + smoothstep(-2.5, 0.0, d) * 0.10, 1.0);
    rgb *= 1.0 - mix(u_c1.y, u_c1.z, v_bg_uv.y);
    gl_FragColor = vec4(rgb, cover * u_c1.x);
}
)";

const char *kFsShadow = R"(
precision mediump float;
uniform highp vec2 u_half_r;
uniform highp float u_radius;
uniform highp float u_blur;
uniform mediump vec4 u_c0;
varying highp vec2 v_p;
void main() {
    highp vec2 q = abs(v_p) - u_half_r;
    highp float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - u_radius;
    mediump float a = 1.0 - smoothstep(-u_blur, u_blur, d);
    gl_FragColor = vec4(u_c0.rgb, u_c0.a * a * a);
}
)";

const char *kFsShine = R"(
precision mediump float;
uniform highp vec2 u_half_r;
uniform highp float u_radius;
uniform mediump float u_c1;  // shine strength
varying highp vec2 v_p;
varying mediump vec2 v_sp;
void main() {
    highp vec2 q = abs(v_p) - u_half_r;
    highp float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - u_radius;
    mediump float cover = clamp(0.5 - d, 0.0, 1.0);
    mediump float glow = exp(-dot(v_sp, v_sp) * 4.0) * u_c1;
    gl_FragColor = vec4(1.0, 1.0, 1.0, glow * cover);
}
)";

GLuint compile(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(s, sizeof log, nullptr, log);
        LOG("shader: %s", log);
    }
    return s;
}

bool supports_npot_mipmap() {
    static int cached = -1;
    if (cached < 0) {
        const char *ext = reinterpret_cast<const char *>(glGetString(GL_EXTENSIONS));
        cached = ext && (std::strstr(ext, "GL_OES_texture_npot") || std::strstr(ext, "GL_ARB_texture_non_power_of_two"))
                     ? 1
                     : 0;
    }
    return cached != 0;
}

bool is_pot(int v) { return v > 0 && (v & (v - 1)) == 0; }

}  // namespace

Texture upload_rgba(const void *pixels, int w, int h, bool mipmap) {
    Texture t;
    t.w = w;
    t.h = h;
    glGenTextures(1, &t.id);
    glBindTexture(GL_TEXTURE_2D, t.id);
    g_bound_tex0 = t.id;
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    bool use_mip = mipmap && ((is_pot(w) && is_pot(h)) || supports_npot_mipmap());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, use_mip ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    if (use_mip) glGenerateMipmap(GL_TEXTURE_2D);
    return t;
}

void destroy(Texture &t) {
    if (t.id) {
        if (g_bound_tex0 == t.id) g_bound_tex0 = 0;
        glDeleteTextures(1, &t.id);
    }
    t = {};
}

Texture render_text(TTF_Font *font, const std::string &text) {
    SDL_Surface *s = TTF_RenderUTF8_Blended(font, text.c_str(), SDL_Color{255, 255, 255, 255});
    if (!s) return {};
    // ABGR8888 is R, G, B, A in memory on little-endian: what GL_RGBA wants.
    SDL_Surface *rgba = SDL_ConvertSurfaceFormat(s, SDL_PIXELFORMAT_ABGR8888, 0);
    SDL_FreeSurface(s);
    if (!rgba) return {};
    Texture t;
    if (rgba->pitch == rgba->w * 4) {
        t = upload_rgba(rgba->pixels, rgba->w, rgba->h);
    }
    SDL_FreeSurface(rgba);
    return t;
}

bool Painter::build_prog(Prog &p, const char *vs, const char *fs) {
    GLuint v = compile(GL_VERTEX_SHADER, vs);
    GLuint f = compile(GL_FRAGMENT_SHADER, fs);
    p.id = glCreateProgram();
    glAttachShader(p.id, v);
    glAttachShader(p.id, f);
    glBindAttribLocation(p.id, 0, "a_pos");
    glLinkProgram(p.id);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint linked = 0;
    glGetProgramiv(p.id, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[1024];
        glGetProgramInfoLog(p.id, sizeof log, nullptr, log);
        LOG("link: %s", log);
        return false;
    }
    p.u_quad = glGetUniformLocation(p.id, "u_quad");
    p.u_rect = glGetUniformLocation(p.id, "u_rect");
    p.u_screen = glGetUniformLocation(p.id, "u_screen");
    p.u_angle = glGetUniformLocation(p.id, "u_angle");
    p.u_half_r = glGetUniformLocation(p.id, "u_half_r");
    p.u_radius = glGetUniformLocation(p.id, "u_radius");
    p.u_c0 = glGetUniformLocation(p.id, "u_c0");
    p.u_c1 = glGetUniformLocation(p.id, "u_c1");
    p.u_tex = glGetUniformLocation(p.id, "u_tex");
    p.u_tex1 = glGetUniformLocation(p.id, "u_tex1");
    p.u_blur = glGetUniformLocation(p.id, "u_blur");
    p.u_shine = glGetUniformLocation(p.id, "u_shine");
    p.u_mix = glGetUniformLocation(p.id, "u_mix");
    p.u_night_rgb = glGetUniformLocation(p.id, "u_night_rgb");
    p.u_night_a = glGetUniformLocation(p.id, "u_night_a");
    p.u_dim_a = glGetUniformLocation(p.id, "u_dim_a");

    glUseProgram(p.id);
    if (p.u_screen >= 0) glUniform2f(p.u_screen, float(screen_w_), float(screen_h_));
    if (p.u_tex >= 0) glUniform1i(p.u_tex, 0);
    if (p.u_tex1 >= 0) glUniform1i(p.u_tex1, 1);
    if (p.u_angle >= 0) glUniform1f(p.u_angle, 0.f);
    cur_prog_ = p.id;
    return true;
}

bool Painter::init(int screen_w, int screen_h) {
    screen_w_ = screen_w;
    screen_h_ = screen_h;
    if (!build_prog(wp_sharp_, kVsWallpaper, kFsWpSingle) ||
        !build_prog(wp_blur_, kVsWallpaper, kFsWpSingle) ||
        !build_prog(wp_mix_, kVsWallpaper, kFsWpMix) ||
        !build_prog(plain_fill_, kVsPlain, kFsPlainFill) ||
        !build_prog(plain_tex_, kVsPlain, kFsPlainTex) ||
        !build_prog(rounded_fill_, kVsRounded, kFsRoundedFill) ||
        !build_prog(rounded_tex_, kVsRounded, kFsRoundedTex) ||
        !build_prog(glass_, kVsRounded, kFsGlass) ||
        !build_prog(shadow_, kVsRounded, kFsShadow) ||
        !build_prog(shine_, kVsShine, kFsShine)) {
        return false;
    }

    static const float verts[] = {0, 0, 1, 0, 0, 1, 1, 1};
    GLuint vbo;
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof verts, verts, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);

    glViewport(0, 0, screen_w, screen_h);
    glEnable(GL_BLEND);
    blend_ = true;
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    return true;
}

void Painter::use(Prog &p) {
    if (cur_prog_ != p.id) {
        glUseProgram(p.id);
        cur_prog_ = p.id;
    }
}

void Painter::set_blend(bool enable) {
    if (blend_ != enable) {
        if (enable) glEnable(GL_BLEND);
        else glDisable(GL_BLEND);
        blend_ = enable;
    }
}

void Painter::bind_tex(GLuint id) {
    if (g_bound_tex0 != id) {
        glBindTexture(GL_TEXTURE_2D, id);
        g_bound_tex0 = id;
    }
}

void Painter::set_angle_uniform(Prog &p) {
    if (p.u_angle >= 0 && p.angle != angle_) {
        glUniform1f(p.u_angle, angle_);
        p.angle = angle_;
    }
}

void Painter::set_rotation(float radians) { angle_ = radians; }

void Painter::wallpaper(const Texture &sharp, const Texture &blurred, float blur_mix,
                        Color night_top, Color night_bottom, float night_mix,
                        float dim_top, float dim_bottom, float dim_mix) {
    if (!sharp.id && !blurred.id) return;
    set_blend(false);
    float na0 = night_top.a * night_mix, na1 = night_bottom.a * night_mix;
    float da0 = dim_top * dim_mix, da1 = dim_bottom * dim_mix;

    if (blur_mix <= 0.001f || !blurred.id) {
        use(wp_sharp_);
        glUniform3f(wp_sharp_.u_night_rgb, night_top.r, night_top.g, night_top.b);
        glUniform2f(wp_sharp_.u_night_a, na0, na1);
        glUniform2f(wp_sharp_.u_dim_a, da0, da1);
        bind_tex(sharp.id);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    } else if (blur_mix >= 0.999f || !sharp.id) {
        use(wp_blur_);
        glUniform3f(wp_blur_.u_night_rgb, night_top.r, night_top.g, night_top.b);
        glUniform2f(wp_blur_.u_night_a, na0, na1);
        glUniform2f(wp_blur_.u_dim_a, da0, da1);
        bind_tex(blurred.id);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    } else {
        use(wp_mix_);
        glUniform1f(wp_mix_.u_mix, blur_mix);
        glUniform3f(wp_mix_.u_night_rgb, night_top.r, night_top.g, night_top.b);
        glUniform2f(wp_mix_.u_night_a, na0, na1);
        glUniform2f(wp_mix_.u_dim_a, da0, da1);
        bind_tex(sharp.id);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, blurred.id);
        glActiveTexture(GL_TEXTURE0);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    set_blend(true);
}

void Painter::fill(Rect r, float radius, Color top, Color bottom, float opacity) {
    if (opacity <= 0.001f) return;
    set_blend(true);
    if (radius <= 0.01f && angle_ == 0.f) {
        use(plain_fill_);
        glUniform4f(plain_fill_.u_quad, r.x, r.y, r.w, r.h);
        glUniform4f(plain_fill_.u_c0, top.r, top.g, top.b, top.a * opacity);
        glUniform4f(plain_fill_.u_c1, bottom.r, bottom.g, bottom.b, bottom.a * opacity);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        return;
    }
    use(rounded_fill_);
    set_angle_uniform(rounded_fill_);
    glUniform4f(rounded_fill_.u_quad, r.x, r.y, r.w, r.h);
    glUniform4f(rounded_fill_.u_rect, r.x, r.y, r.w, r.h);
    glUniform2f(rounded_fill_.u_half_r, r.w * 0.5f - radius, r.h * 0.5f - radius);
    glUniform1f(rounded_fill_.u_radius, radius);
    glUniform4f(rounded_fill_.u_c0, top.r, top.g, top.b, top.a * opacity);
    glUniform4f(rounded_fill_.u_c1, bottom.r, bottom.g, bottom.b, bottom.a * opacity);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void Painter::shine(Rect r, float radius, float sx, float sy, float strength) {
    if (strength <= 0.001f) return;
    set_blend(true);
    use(shine_);
    set_angle_uniform(shine_);
    glUniform4f(shine_.u_quad, r.x, r.y, r.w, r.h);
    glUniform4f(shine_.u_rect, r.x, r.y, r.w, r.h);
    glUniform2f(shine_.u_half_r, r.w * 0.5f - radius, r.h * 0.5f - radius);
    glUniform1f(shine_.u_radius, radius);
    glUniform3f(shine_.u_shine, sx, sy, strength);
    glUniform1f(shine_.u_c1, strength);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void Painter::image(Rect r, float radius, const Texture &t, Color tint, float opacity) {
    if (!t.id || opacity <= 0.001f) return;
    set_blend(true);
    if (radius <= 0.01f && angle_ == 0.f) {
        use(plain_tex_);
        glUniform4f(plain_tex_.u_quad, r.x, r.y, r.w, r.h);
        glUniform4f(plain_tex_.u_c0, tint.r, tint.g, tint.b, tint.a * opacity);
        bind_tex(t.id);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        return;
    }
    use(rounded_tex_);
    set_angle_uniform(rounded_tex_);
    glUniform4f(rounded_tex_.u_quad, r.x, r.y, r.w, r.h);
    glUniform4f(rounded_tex_.u_rect, r.x, r.y, r.w, r.h);
    glUniform2f(rounded_tex_.u_half_r, r.w * 0.5f - radius, r.h * 0.5f - radius);
    glUniform1f(rounded_tex_.u_radius, radius);
    glUniform4f(rounded_tex_.u_c0, tint.r, tint.g, tint.b, tint.a * opacity);
    bind_tex(t.id);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void Painter::text(float x, float y, const Texture &t, Color color, float opacity) {
    image({x, y, float(t.w), float(t.h)}, 0, t, color, opacity);
}

void Painter::glass(Rect r, float radius, Color tint, float opacity, float dim_top, float dim_bottom) {
    if (!backdrop_.id || opacity <= 0.001f) return;
    set_blend(true);
    use(glass_);
    set_angle_uniform(glass_);
    glUniform4f(glass_.u_quad, r.x, r.y, r.w, r.h);
    glUniform4f(glass_.u_rect, r.x, r.y, r.w, r.h);
    glUniform2f(glass_.u_half_r, r.w * 0.5f - radius, r.h * 0.5f - radius);
    glUniform1f(glass_.u_radius, radius);
    glUniform4f(glass_.u_c0, tint.r, tint.g, tint.b, tint.a);
    glUniform4f(glass_.u_c1, opacity, dim_top, dim_bottom, 0.f);
    bind_tex(backdrop_.id);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

void Painter::shadow(Rect r, float radius, float blur, Color color, float opacity, bool hollow) {
    if (opacity <= 0.001f) return;
    set_blend(true);
    use(shadow_);
    set_angle_uniform(shadow_);
    glUniform4f(shadow_.u_rect, r.x, r.y, r.w, r.h);
    glUniform2f(shadow_.u_half_r, r.w * 0.5f - radius, r.h * 0.5f - radius);
    glUniform1f(shadow_.u_radius, radius);
    glUniform1f(shadow_.u_blur, blur);
    glUniform4f(shadow_.u_c0, color.r, color.g, color.b, color.a * opacity);

    Rect quad{r.x - blur, r.y - blur, r.w + 2 * blur, r.h + 2 * blur};
    float inset = radius + 1.f;
    if (hollow && angle_ == 0.f && r.w > 2 * inset + 4 && r.h > 2 * inset + 4) {
        // Draw 4 non-overlapping strips around the opaque interior so Mali
        // doesn't shade hundreds of thousands of occluded shadow fragments.
        float ix0 = r.x + inset, iy0 = r.y + inset;
        float ix1 = r.x + r.w - inset, iy1 = r.y + r.h - inset;
        float qx1 = quad.x + quad.w, qy1 = quad.y + quad.h;
        // Top strip
        glUniform4f(shadow_.u_quad, quad.x, quad.y, quad.w, iy0 - quad.y);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        // Bottom strip
        glUniform4f(shadow_.u_quad, quad.x, iy1, quad.w, qy1 - iy1);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        // Left strip
        glUniform4f(shadow_.u_quad, quad.x, iy0, ix0 - quad.x, iy1 - iy0);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        // Right strip
        glUniform4f(shadow_.u_quad, ix1, iy0, qx1 - ix1, iy1 - iy0);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        return;
    }
    glUniform4f(shadow_.u_quad, quad.x, quad.y, quad.w, quad.h);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}
