// hyprglass: macOS-style Liquid Glass drawn by Hyprland itself.
//
// A shell (made for MacShell, any layer-shell client works) tells the plugin where its glass is: rounded rectangles inside one of its layer surfaces, with the
// look of each (refraction, blur, tint, rim ...):
//     hyprctl hyprglass set <layer namespace> <monitor> 'x,y,w,h,radius,...|x,y,w,h,radius,...'
//     hyprctl hyprglass clear <layer namespace> <monitor>
//     hyprctl hyprglass reset                 (forget everything: the shell restarted)
//     hyprctl hyprglass list
// (coordinates are logical px inside the layer surface; the full field list is in parseGlass()).
//
// The layer needs Hyprland's blur (a layer rule with blur = true). Where Hyprland would put the blurred background behind
// that layer, the plugin puts the glass instead: it is rendered from the frame Hyprland is drawing at that moment (wallpaper,
// windows, other layers, video: everything below), so it is always current and costs one GPU pass per glass layer.
// Outside the glass rectangles the background is passed through unchanged, so the layer's own pixels decide nothing but
// where Hyprland may draw. Whenever anything under a glass changes, the whole glass is redrawn (refraction reads from
// further away than the change itself).
#define WLR_USE_UNSTABLE
#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/Context.hpp>
#include <hyprland/src/render/pass/Pass.hpp>
#include <hyprland/src/render/blur/Provider.hpp>
#include <hyprland/src/render/gl/GLFramebuffer.hpp>
#include <hyprland/src/render/Texture.hpp>
#include <hyprland/src/desktop/view/WLSurface.hpp>
#include <hyprland/src/desktop/view/LayerSurface.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/state/MonitorState.hpp>
#include <hyprland/src/ipc/s1/S1.hpp>
#include <hyprland/src/protocols/core/Compositor.hpp>
#include <GLES3/gl32.h>
#include <algorithm>
#include <cmath>
#include <format>
#include <sstream>
#include <unordered_map>
#include <vector>

inline HANDLE PHANDLE = nullptr;

// ── what the shell registered ────────────────────────────────────────────────────────────────────────────────────────────
struct SGlass {
    float x = 0, y = 0, w = 0, h = 0;                                         // logical px inside the layer surface
    float radius = 16, bezel = 14, thickness = 10, dispersion = 0.25;         // shape + refraction
    float blur = 12, tint = 0.18, saturation = 1.6, dark = 1;                 // backdrop
    float rim = 0.65, grain = 0, magnify = 0, rimTint = 0;                    // light
    float ringW = 0, flatInner = 0, opacity = 1;
};
static std::unordered_map<std::string, std::vector<SGlass>> g_glass;          // "<namespace>@<monitor>" → glass
static std::unordered_map<std::string, SP<Render::GL::CGLFramebuffer>> g_out;   // output per glass layer (same keys)
constexpr int                                               MAX_GLASS = 24;

static std::string key(const std::string& ns, const std::string& mon) {
    return ns + "@" + mon;
}

static bool parseGlass(const std::string& s, SGlass& g) {
    // x,y,w,h,radius,bezel,thickness,dispersion,blur,tint,saturation,dark,rim,grain,magnify,rimTint,ringW,flatInner,opacity
    float*             f[] = {&g.x,     &g.y,    &g.w,          &g.h,    &g.radius, &g.bezel, &g.thickness, &g.dispersion, &g.blur,
                              &g.tint,  &g.saturation, &g.dark, &g.rim,  &g.grain,  &g.magnify, &g.rimTint, &g.ringW,   &g.flatInner, &g.opacity};
    std::stringstream  ss(s);
    std::string        tok;
    size_t             i = 0;
    while (std::getline(ss, tok, ',') && i < std::size(f)) {
        try {
            *f[i++] = std::stof(tok);
        } catch (...) { return false; }
    }
    g.opacity = std::clamp(g.opacity, 0.F, 1.F);
    return i >= 4 && g.w > 0 && g.h > 0 && g.opacity > 0.F;
}

static PHLMONITOR monitorByName(const std::string& n) {
    for (const auto& m : State::monitorState()->monitors())
        if (m->m_name == n)
            return m;
    return nullptr;
}

static Hyprutils::Memory::CSharedPointer<IPC::Socket1::SCommand> g_cmd;
static float                                                     g_flip = 0.F, g_dbg = 0.F;   // flip: framebuffer row 0 is the top of the monitor in Hyprland (0), debug: red = glass, blue = pass-through

static IPC::Socket1::SResponse onCommand(const IPC::Socket1::SRequest& req) {
    std::stringstream        ss(req.command);
    std::vector<std::string> a;
    for (std::string t; ss >> t;)
        a.push_back(t);
    if (!a.empty() && a[0] == "hyprglass")
        a.erase(a.begin());
    if (a.empty() || a[0] == "list") {
        std::string out;
        for (const auto& [k, v] : g_glass)
            out += std::format("{}: {} glass\n", k, v.size());
        return out.empty() ? std::string("no glass registered\n") : out;
    }
    if (a[0] == "reset") {   // a shell (re)starting: forget everything it registered before
        g_glass.clear();
        for (const auto& m : State::monitorState()->monitors())
            g_pHyprRenderer->damageMonitor(m);
        return std::string("ok");
    }
    if (a[0] == "debug" && a.size() >= 2) {
        g_dbg = std::atof(a[1].c_str());
        for (const auto& m : State::monitorState()->monitors())
            g_pHyprRenderer->damageMonitor(m);
        return std::string("ok");
    }
    if (a[0] == "flip" && a.size() >= 2) {
        g_flip = std::atof(a[1].c_str());
        for (const auto& m : State::monitorState()->monitors())
            g_pHyprRenderer->damageMonitor(m);
        return std::string("ok");
    }
    if ((a[0] == "set" || a[0] == "clear") && a.size() >= 3) {
        const auto K = key(a[1], a[2]);
        if (a[0] == "clear") {
            g_glass.erase(K);
            g_out.erase(K);   // its output buffer is a monitor-sized texture: give it back
        }
        else if (a.size() < 4)
            g_glass[K] = {};   // the layer is the shell's, with no glass showing right now: keep its background unblurred
        else {
            std::vector<SGlass> v;
            std::stringstream   rs(a[3]);
            // glass separated by '|' (';' separates commands in a hyprctl batch)
            for (std::string r; std::getline(rs, r, '|') && (int)v.size() < MAX_GLASS;) {
                SGlass g;
                if (parseGlass(r, g))
                    v.push_back(g);
            }
            g_glass[K] = std::move(v);
        }
        if (const auto M = monitorByName(a[2]))
            g_pHyprRenderer->damageMonitor(M);
        return std::string("ok");
    }
    return std::string("usage: hyprglass set <namespace> <monitor> x,y,w,h,radius,bezel,thickness,dispersion,blur,tint,saturation,dark,rim,grain,magnify,rimTint,ringW,flatInner,opacity[|...] | clear <namespace> <monitor> | reset | list\n");
}

// glass of a mapped layer on monitor M, in that monitor's pixels (top-left origin)
struct SPlaced {
    CBox                       surface;   // the layer, monitor px
    const std::vector<SGlass>* glass = nullptr;
};
static std::vector<SPlaced> placedOn(const PHLMONITOR& M) {
    std::vector<SPlaced> out;
    if (g_glass.empty())
        return out;
    for (const auto& lvl : M->m_layerSurfaceLayers) {
        for (const auto& lr : lvl) {
            const auto L = lr.lock();
            if (!L || !L->mapped())
                continue;
            const auto it = g_glass.find(key(L->m_namespace, M->m_name));
            if (it == g_glass.end())
                continue;
            CBox b = L->m_geometry;
            b.translate(-M->m_position).scale(M->m_scale);
            out.push_back({b, &it->second});
        }
    }
    return out;
}

static float reach(const SGlass& g) {   // how far outside its rectangle a glass reads the background, logical px
    return g.thickness * 3.F + g.blur * 2.F + 8.F;
}

// ── hook 1: anything under a glass changed → redraw the whole glass ─────────────────────────────────────────────────────
static CFunctionHook* g_hkPass = nullptr;
using FnPass                   = CRegion (*)(Render::CRenderPass*, Render::CRenderContext&, const CRegion&);

static CRegion hkPassRender(Render::CRenderPass* self, Render::CRenderContext& ctx, const CRegion& damage) {
    const auto M = ctx.m_data.pMonitor.lock();
    if (!M || damage.empty() || g_glass.empty())
        return ((FnPass)g_hkPass->m_original)(self, ctx, damage);
    CRegion more = damage.copy();
    bool    grew = false;
    for (const auto& p : placedOn(M)) {
        for (const auto& g : *p.glass) {
            const float r = reach(g) * M->m_scale;
            CBox        b = {p.surface.x + g.x * M->m_scale - r, p.surface.y + g.y * M->m_scale - r, g.w * M->m_scale + 2 * r, g.h * M->m_scale + 2 * r};
            if (!CRegion{damage}.intersect(b).empty()) {
                more.add(b);
                grew = true;
            }
        }
    }
    if (grew)
        more.intersect(CBox{{}, M->m_transformedSize});
    return ((FnPass)g_hkPass->m_original)(self, ctx, grew ? more : damage);
}

// ── GL ────────────────────────────────────────────────────────────────────────────────────────────────────────────────────
static const char* VERT = R"(#version 300 es
void main() {
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";

// The glass. One pass over the layer's box; each pixel finds the pane it belongs to (nearest rounded rectangle) and models it
// as a slab of glass whose edge rounds off like a quarter circle:
//   shape    rounded-rectangle distance → inward depth t → superellipse edge height h(t) (flat top, steep rim) → normal
//   optics   per-channel Snell refraction through that normal (three indices of refraction: dispersion), optional lens
//            magnification toward the centre, then a smooth blur read from the frame's mip chain (cubic B-spline taps)
//   material vibrance, tint toward the pane's base colour (stronger over bright backdrops so text stays readable)
//   light    crisp rim hairline + glow lit from the top left (and weaker from the opposite side), Fresnel at the rim, ring
//   finish   grain + dither, anti-aliased coverage, pane opacity
static const char* FRAG = R"(#version 300 es
precision highp float;
uniform sampler2D sharpTex;   // the frame as drawn so far
uniform sampler2D blurTex;    // a copy of it with a mip chain
uniform float maxLod;         // last mip level of blurTex (0: no chain, sharp only)
uniform vec2  fbSize;
uniform float flipY;          // 1: framebuffer row 0 is the bottom of the monitor
uniform float scale;
uniform float dbg;
uniform int   count;
uniform vec4  R[24];          // pane rect, monitor px (top-left origin)
uniform vec4  P0[24];         // radius, bezel, thickness, dispersion   (lengths in monitor px)
uniform vec4  P1[24];         // blur, tint, saturation, dark
uniform vec4  P2[24];         // rim, grain, magnify, rimTint
uniform vec4  P3[24];         // ringW, flatInner, opacity
out vec4 fragColor;

const vec3  LUMA = vec3(0.2126, 0.7152, 0.0722);
const float IOR  = 1.52;      // crown glass

vec2 uvOf(vec2 m) { return vec2(m.x, flipY > 0.5 ? fbSize.y - m.y : m.y) / fbSize; }

vec3 sharp(vec2 m) { return texture(sharpTex, clamp(uvOf(m), vec2(0.0), vec2(1.0))).rgb; }

// one mip level read through a cubic B-spline (4 bilinear taps): smooth, no box-filter blockiness
vec3 level(vec2 m, float lv) {
    vec2 ts = vec2(textureSize(blurTex, int(lv)));
    vec2 st = clamp(uvOf(m), vec2(0.0), vec2(1.0)) * ts - 0.5;
    vec2 i  = floor(st);
    vec2 f  = st - i;
    vec2 f2 = f * f, f3 = f2 * f;
    vec2 w0 = (1.0 - 3.0 * f + 3.0 * f2 - f3) / 6.0;
    vec2 w1 = (4.0 - 6.0 * f2 + 3.0 * f3) / 6.0;
    vec2 w2 = (1.0 + 3.0 * f + 3.0 * f2 - 3.0 * f3) / 6.0;
    vec2 w3 = f3 / 6.0;
    vec2 a  = w0 + w1, b = w2 + w3;
    vec2 p0 = (i - 0.5 + w1 / a) / ts;
    vec2 p1 = (i + 1.5 + w3 / b) / ts;
    return a.y * (a.x * textureLod(blurTex, p0, lv).rgb + b.x * textureLod(blurTex, vec2(p1.x, p0.y), lv).rgb)
         + b.y * (a.x * textureLod(blurTex, vec2(p0.x, p1.y), lv).rgb + b.x * textureLod(blurTex, p1, lv).rgb);
}

// the backdrop at m, blurred to about `r` px (sigma ~ 0.6 r), blending two levels for in-between radii
vec3 backdrop(vec2 m, float r) {
    if (r < 0.75 || maxLod < 0.5)
        return sharp(m);
    float L  = clamp(log2(r * 0.92), 0.0, maxLod);
    float l0 = floor(L);
    float l1 = min(l0 + 1.0, maxLod);
    vec3  c0 = level(m, l0);
    return (L - l0) > 0.01 ? mix(c0, level(m, l1), L - l0) : c0;
}

float hash(vec2 p) { p = fract(p * vec2(443.897, 441.423)); p += dot(p, p.yx + 19.19); return fract((p.x + p.y) * p.x); }

float roundRect(vec2 p, vec2 hs, float r) {
    vec2 d = abs(p) - hs + r;
    return length(max(d, 0.0)) + min(max(d.x, d.y), 0.0) - r;
}

// outward direction of the nearest edge
vec2 edgeDir(vec2 p, vec2 hs, float r) {
    vec2 d = abs(p) - hs + r;
    vec2 s = sign(p + 1e-6);
    if (d.x > 0.0 && d.y > 0.0) return normalize(d) * s;
    return d.x > d.y ? vec2(s.x, 0.0) : vec2(0.0, s.y);
}

vec2 refractShift(vec3 n, float ior, float depth) {
    vec3 rd = refract(vec3(0.0, 0.0, -1.0), n, 1.0 / ior);
    return rd.xy / max(-rd.z, 0.25) * depth;
}

void main() {
    vec2 m = vec2(gl_FragCoord.x, flipY > 0.5 ? fbSize.y - gl_FragCoord.y : gl_FragCoord.y);

    int   k  = -1;
    float sd = 1e9;
    for (int i = 0; i < 24; ++i) {
        if (i >= count) break;
        vec2  hs = R[i].zw * 0.5;
        float s  = roundRect(m - R[i].xy - hs, hs, min(P0[i].x, min(hs.x, hs.y)));
        if (s < sd) { sd = s; k = i; }
    }
    vec3 under = sharp(m);
    if (dbg > 0.5) { fragColor = vec4(k >= 0 && sd < 1.0 ? vec3(1.0, 0.0, 0.0) : vec3(0.0, 0.0, 1.0), 1.0); return; }
    if (k < 0 || sd > 1.0) { fragColor = vec4(under, 1.0); return; }

    vec2  hs      = R[k].zw * 0.5;
    vec2  c       = R[k].xy + hs;
    vec2  p       = m - c;
    float radius  = min(P0[k].x, min(hs.x, hs.y));
    float bezel   = max(P0[k].y, 1.0), thickness = P0[k].z, disp = P0[k].w;
    float blurR   = P1[k].x, tintAmt = P1[k].y, sat = P1[k].z, dark = P1[k].w;
    float rim     = P2[k].x, grain = P2[k].y, magnify = P2[k].z, rimTint = P2[k].w;
    float ringW   = P3[k].x, flatInner = clamp(P3[k].y, 0.0, 1.0), opacity = P3[k].z;

    // ── shape: depth inside the pane, height of the rounded edge, surface normal ──
    float t  = max(-sd, 0.0);
    vec2  g  = edgeDir(p, hs, radius);
    float u  = clamp(t / bezel, 0.0, 1.0);          // 0 at the rim, 1 where the top turns flat
    float v  = 1.0 - u;
    // superellipse edge (exponent 3): the top stays flat almost to the rim and the glass then drops off steeply, so all the
    // bending happens in a narrow band at the edge, the way liquid glass looks, instead of a lens-like dome
    float v3 = v * v * v;
    float h  = pow(max(1.0 - v3, 0.0), 1.0 / 3.0);
    float sl = min(v * v / max(pow(max(1.0 - v3, 1e-4), 2.0 / 3.0), 1e-3), 7.0);
    vec3  n  = normalize(vec3(g * sl, 1.0));

    // ── optics ──
    vec2  q  = c + p * (1.0 - magnify);              // lens: the flat top magnifies toward the centre
    float depth = thickness;
    vec2  sG = refractShift(n, IOR, depth);
    vec3  col;
    if (disp * depth * sl < 0.15) {
        col = backdrop(q + sG, blurR);
    } else {
        vec2 sR = refractShift(n, IOR - disp * 0.6, depth);
        vec2 sB = refractShift(n, IOR + disp * 0.6, depth);
        col = vec3(backdrop(q + sR, blurR).r, backdrop(q + sG, blurR).g, backdrop(q + sB, blurR).b);
    }

    // lensing concentrates light: where the rim drops off steeply it gathers a wider strip of the backdrop into a narrow
    // band, which is why a liquid-glass edge glows rather than just distorting
    col *= 1.0 + 0.22 * smoothstep(0.12, 1.0, sl / 7.0) * step(0.5, thickness);

    // ── material ──
    float l      = dot(col, LUMA);
    float chroma = max(col.r, max(col.g, col.b)) - min(col.r, min(col.g, col.b));
    col = max(mix(vec3(l), col, mix(1.0, sat, 1.0 - chroma * 0.6)), 0.0);   // vibrance: dull colours gain the most
    // legibility: what surrounds this pixel decides how much tint it needs
    float around = dot(maxLod > 4.5 ? level(c + p * 0.85, 5.0) : col, LUMA);
    float need   = mix(0.8 + 0.5 * around, 1.3 - 0.5 * around, 1.0 - dark);
    vec3  baseC  = mix(vec3(0.985, 0.985, 0.99), vec3(0.065, 0.065, 0.075), dark);
    col = mix(col, baseC, clamp(tintAmt * need, 0.0, 0.95));
    col += (1.0 - dark) * 0.025;                     // light glass is a touch milky

    // ── light ──
    // A crisp lit rim, not a lit dome: a hairline just inside the edge plus a short glow, brightest where the edge faces the
    // key light (top left) and again, weaker, on the opposite edge, the way light runs around a liquid-glass pane.
    vec2  key  = normalize(vec2(-0.5, -0.85));
    float f    = dot(g, key);
    float lit  = 0.22 + 0.78 * pow(max(f, 0.0), 1.4) + 0.5 * pow(max(-f, 0.0), 2.0);
    vec3  hiC  = mix(vec3(1.0), clamp(backdrop(q, blurR + 6.0) * 1.6 + 0.15, 0.0, 1.0), rimTint);
    float hair = exp(-t / (1.0 * scale));
    float glow = exp(-t / (4.5 * scale)) * 0.12;
    float fres = pow(1.0 - n.z, 3.0) * 0.30;          // only where the edge actually drops off
    col  = mix(col, hiC, clamp(fres * rim, 0.0, 1.0));
    col += hiC * (hair * 0.85 + glow) * lit * rim;
    col *= 1.0 - (1.0 - flatInner) * 0.08 * (1.0 - h);
    if (ringW > 0.0)
        col = mix(col, hiC, (1.0 - smoothstep(ringW, ringW + scale, t)) * (0.45 + 0.4 * clamp(f * 0.5 + 0.5, 0.0, 1.0)));

    // ── finish ──
    float nz = hash(gl_FragCoord.xy) + hash(gl_FragCoord.xy + 31.7) - 1.0;
    col += nz * (grain + 1.0 / 255.0);
    float cov = clamp(0.5 - sd, 0.0, 1.0);
    fragColor = vec4(mix(under, clamp(col, 0.0, 1.0), cov * opacity), 1.0);
}
)";

struct SGL {
    GLuint prog = 0, vao = 0;
    GLint  uDbg, uSharp, uBlur, uMaxLod, uFb, uFlip, uScale, uCount, uR, uP0, uP1, uP2, uP3;
    bool   failed = false;
} g_gl;

static GLuint compile(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048] = {};
        glGetShaderInfoLog(s, sizeof(log), nullptr, log);
        HyprlandAPI::addNotification(PHANDLE, std::format("[hyprglass] shader: {}", log), CHyprColor{1, 0.3, 0.3, 1}, 15000);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static bool ensureGL() {
    if (g_gl.prog)
        return true;
    if (g_gl.failed)
        return false;
    GLuint v = compile(GL_VERTEX_SHADER, VERT), f = compile(GL_FRAGMENT_SHADER, FRAG);
    if (!v || !f) {
        g_gl.failed = true;
        return false;
    }
    g_gl.prog = glCreateProgram();
    glAttachShader(g_gl.prog, v);
    glAttachShader(g_gl.prog, f);
    glLinkProgram(g_gl.prog);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok = 0;
    glGetProgramiv(g_gl.prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        g_gl.failed = true;
        glDeleteProgram(g_gl.prog);
        g_gl.prog = 0;
        return false;
    }
    glGenVertexArrays(1, &g_gl.vao);
    g_gl.uDbg   = glGetUniformLocation(g_gl.prog, "dbg");
    g_gl.uSharp = glGetUniformLocation(g_gl.prog, "sharpTex");
    g_gl.uBlur  = glGetUniformLocation(g_gl.prog, "blurTex");
    g_gl.uMaxLod = glGetUniformLocation(g_gl.prog, "maxLod");
    g_gl.uFb    = glGetUniformLocation(g_gl.prog, "fbSize");
    g_gl.uFlip  = glGetUniformLocation(g_gl.prog, "flipY");
    g_gl.uScale = glGetUniformLocation(g_gl.prog, "scale");
    g_gl.uCount = glGetUniformLocation(g_gl.prog, "count");
    g_gl.uR     = glGetUniformLocation(g_gl.prog, "R");
    g_gl.uP0    = glGetUniformLocation(g_gl.prog, "P0");
    g_gl.uP1    = glGetUniformLocation(g_gl.prog, "P1");
    g_gl.uP2    = glGetUniformLocation(g_gl.prog, "P2");
    g_gl.uP3    = glGetUniformLocation(g_gl.prog, "P3");
    return true;
}


// The backdrop the blur reads: a copy of the frame with a mip chain, per monitor. Each glass blurs by its own radius from
// it (Hyprland's own blur is one global size for everything, far stronger than a glass wants: it made the glass matte).
struct SMip {
    GLuint tex = 0, fbo = 0, readFbo = 0;
    int    w = 0, h = 0, levels = 1;
};
static std::unordered_map<std::string, SMip> g_mip;

static bool fillMip(SMip& mp, GLuint srcTex, int w, int h, const CBox& area) {
    if (!mp.tex || mp.w != w || mp.h != h) {
        if (mp.tex)
            glDeleteTextures(1, &mp.tex);
        if (!mp.fbo)
            glGenFramebuffers(1, &mp.fbo);
        if (!mp.readFbo)
            glGenFramebuffers(1, &mp.readFbo);
        int levels = 1;
        for (int m = std::max(w, h); m > 1; m >>= 1)
            levels++;
        levels    = std::min(levels, 8);
        mp.levels = levels;
        glGenTextures(1, &mp.tex);
        glBindTexture(GL_TEXTURE_2D, mp.tex);
        glTexStorage2D(GL_TEXTURE_2D, levels, GL_RGBA16F, w, h);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, levels - 1);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, mp.fbo);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, mp.tex, 0);
        if (glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            glDeleteTextures(1, &mp.tex);
            mp.tex = 0;
            return false;
        }
        mp.w = w;
        mp.h = h;
        // the first fill copies everything
        glBindFramebuffer(GL_READ_FRAMEBUFFER, mp.readFbo);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, srcTex, 0);
        glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, mp.readFbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, srcTex, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, mp.fbo);
    const int x0 = std::clamp((int)std::floor(area.x), 0, w), y0 = std::clamp((int)std::floor(area.y), 0, h);
    const int x1 = std::clamp((int)std::ceil(area.x + area.w), 0, w), y1 = std::clamp((int)std::ceil(area.y + area.h), 0, h);
    if (x1 > x0 && y1 > y0)
        glBlitFramebuffer(x0, y0, x1, y1, x0, y0, x1, y1, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    glBindTexture(GL_TEXTURE_2D, mp.tex);
    glGenerateMipmap(GL_TEXTURE_2D);
    return true;
}

// ── hook 2: the blurred background of a glass layer becomes the glass ────────────────────────────────────────────────────
static CFunctionHook* g_hkBlur = nullptr;
using FnBlur = SP<Render::IFramebuffer> (*)(Render::IHyprRenderer*, Render::CRenderContext&, float, const CRegion&, const Render::SBlurContext&);

static PHLLS layerOf(Render::CRenderContext& ctx) {
    const auto RES = ctx.m_data.surface.lock();
    if (!RES)
        return nullptr;
    const auto WL = Desktop::View::CWLSurface::fromResource(RES);
    if (!WL)
        return nullptr;
    const auto V = WL->view();
    return V ? Desktop::View::CLayerSurface::fromView(V) : nullptr;
}

static SP<Render::IFramebuffer> hkBlurMain(Render::IHyprRenderer* self, Render::CRenderContext& ctx, float strength, const CRegion& damage, const Render::SBlurContext& c) {
    const auto orig = (FnBlur)g_hkBlur->m_original;
    const auto M    = ctx.m_data.pMonitor.lock();
    const auto L    = (M && !g_glass.empty()) ? layerOf(ctx) : nullptr;
    const auto it   = L ? g_glass.find(key(L->m_namespace, M->m_name)) : g_glass.end();
    if (!L || it == g_glass.end() || !c.patternBox || !ensureGL())
        return orig(self, ctx, strength, damage, c);

    const auto& glass = it->second;
    const CBox  SURF  = *c.patternBox;   // the layer, monitor px
    const float S     = M->m_scale;

    const auto SHARPFB = !ctx.m_backdropCaptures.empty() && ctx.m_backdropCaptures.back().framebuffer ? ctx.m_backdropCaptures.back().framebuffer : ctx.m_data.currentFB;
    if (!SHARPFB || !SHARPFB->getTexture())
        return orig(self, ctx, strength, damage, c);

    // blur everything the glass can read, not only the damaged part. A layer of the shell with no glass showing needs no blur
    // at all: its background is only passed through.
    CRegion                  need = damage.copy();
    if (!glass.empty()) {
        for (const auto& g : glass) {
            const float r = reach(g) * S;
            need.add(CBox{SURF.x + g.x * S - r, SURF.y + g.y * S - r, g.w * S + 2 * r, g.h * S + 2 * r});
        }
        need.intersect(CBox{{}, M->m_transformedSize});
    }
    const auto REF = SHARPFB;

    // one output per layer (not per monitor): two glass layers on a monitor never share pixels
    auto& OUT   = g_out[it->first];
    bool  fresh = false;
    if (!OUT)
        OUT = makeShared<Render::GL::CGLFramebuffer>("hyprglass");
    if (!OUT->isAllocated() || OUT->m_size != REF->m_size || OUT->m_drmFormat != REF->m_drmFormat) {
        OUT->alloc(REF->m_size.x, REF->m_size.y, REF->m_drmFormat);
        fresh = true;   // its contents are undefined: fill the layer's whole box this time
    }
    OUT->setImageDescription(REF->imageDescription());

    // uniforms
    const int          N = std::min<int>(glass.size(), MAX_GLASS);
    std::vector<float> R(4 * N), P0(4 * N), P1(4 * N), P2(4 * N), P3(4 * N);
    for (int i = 0; i < N; i++) {
        const auto& g = glass[i];
        float       r[4]  = {(float)SURF.x + g.x * S, (float)SURF.y + g.y * S, g.w * S, g.h * S};
        float       p0[4] = {g.radius * S, g.bezel * S, g.thickness * S, g.dispersion};
        float       p1[4] = {g.blur * S, g.tint, g.saturation, g.dark};
        float       p2[4] = {g.rim, g.grain, g.magnify, g.rimTint};
        float       p3[4] = {g.ringW * S, g.flatInner, g.opacity, 0};
        std::copy(r, r + 4, &R[4 * i]);
        std::copy(p0, p0 + 4, &P0[4 * i]);
        std::copy(p1, p1 + 4, &P1[4 * i]);
        std::copy(p2, p2 + 4, &P2[4 * i]);
        std::copy(p3, p3 + 4, &P3[4 * i]);
    }

    // save the GL state Hyprland relies on, draw, restore it exactly
    GLint     prevProg, prevVao, prevDrawFb, prevReadFb, prevActive, prevTex0, prevTex1, prevViewport[4], prevBlendSrcRGB, prevBlendDstRGB, prevBlendSrcA, prevBlendDstA;
    GLboolean prevScissor = glIsEnabled(GL_SCISSOR_TEST), prevBlend = glIsEnabled(GL_BLEND), prevStencil = glIsEnabled(GL_STENCIL_TEST);
    GLint     prevScissorBox[4];
    glGetIntegerv(GL_CURRENT_PROGRAM, &prevProg);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &prevVao);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prevDrawFb);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prevReadFb);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActive);
    glGetIntegerv(GL_VIEWPORT, prevViewport);
    glGetIntegerv(GL_SCISSOR_BOX, prevScissorBox);
    glGetIntegerv(GL_BLEND_SRC_RGB, &prevBlendSrcRGB);
    glGetIntegerv(GL_BLEND_DST_RGB, &prevBlendDstRGB);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &prevBlendSrcA);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &prevBlendDstA);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex0);
    glActiveTexture(GL_TEXTURE1);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex1);

    // Hyprland's scissor may still be on (clipped to some damage): it would clip our copies and leave the rest of the
    // backdrop copy undefined (black patches in the glass). Off for the copies; the draw sets its own below.
    glDisable(GL_SCISSOR_TEST);
    GLuint blurSrc = SHARPFB->getTexture()->m_texID;
    int    maxLod  = 0;
    if (!glass.empty()) {
        auto& mp = g_mip[M->m_name];
        if (fillMip(mp, SHARPFB->getTexture()->m_texID, (int)SHARPFB->m_size.x, (int)SHARPFB->m_size.y, need.getExtents())) {
            blurSrc = mp.tex;
            maxLod  = mp.levels - 1;
        }
    }

    glBindFramebuffer(GL_FRAMEBUFFER, OUT->getFBID());
    glViewport(0, 0, OUT->m_size.x, OUT->m_size.y);
    glDisable(GL_BLEND);
    glDisable(GL_STENCIL_TEST);
    // only the part of the layer's box that Hyprland will draw this frame is ever read back
    glEnable(GL_SCISSOR_TEST);
    {
        CBox sc = fresh ? SURF : need.getExtents().intersection(SURF);
        if (sc.empty())
            sc = SURF;
        const int sx = std::floor(sc.x), sw = std::ceil(sc.w) + 2, sh = std::ceil(sc.h) + 2;
        const int sy = g_flip > 0.5F ? (int)OUT->m_size.y - (int)std::floor(sc.y) - sh : (int)std::floor(sc.y);
        glScissor(sx, sy, sw, sh);
    }
    glUseProgram(g_gl.prog);
    glBindVertexArray(g_gl.vao);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, SHARPFB->getTexture()->m_texID);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, blurSrc);
    glUniform1i(g_gl.uSharp, 0);
    glUniform1i(g_gl.uBlur, 1);
    glUniform1f(g_gl.uMaxLod, (float)maxLod);
    glUniform2f(g_gl.uFb, OUT->m_size.x, OUT->m_size.y);
    glUniform1f(g_gl.uFlip, g_flip);
    glUniform1f(g_gl.uScale, S);
    glUniform1f(g_gl.uDbg, g_dbg);
    glUniform1i(g_gl.uCount, N);
    glUniform4fv(g_gl.uR, N, R.data());
    glUniform4fv(g_gl.uP0, N, P0.data());
    glUniform4fv(g_gl.uP1, N, P1.data());
    glUniform4fv(g_gl.uP2, N, P2.data());
    glUniform4fv(g_gl.uP3, N, P3.data());
    glDrawArrays(GL_TRIANGLES, 0, 3);

    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, prevTex1);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, prevTex0);
    glActiveTexture(prevActive);
    glBindVertexArray(prevVao);
    glUseProgram(prevProg);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, prevDrawFb);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, prevReadFb);
    glViewport(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);
    glScissor(prevScissorBox[0], prevScissorBox[1], prevScissorBox[2], prevScissorBox[3]);
    if (!prevScissor)
        glDisable(GL_SCISSOR_TEST);
    if (prevBlend)
        glEnable(GL_BLEND);
    if (prevStencil)
        glEnable(GL_STENCIL_TEST);
    glBlendFuncSeparate(prevBlendSrcRGB, prevBlendDstRGB, prevBlendSrcA, prevBlendDstA);

    return OUT;
}

// ── plugin ──────────────────────────────────────────────────────────────────────────────────────────────────────────────
APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

static CFunctionHook* hookByName(const std::string& name, const std::string& mustContain, void* fn) {
    for (auto& f : HyprlandAPI::findFunctionsByName(PHANDLE, name)) {
        if (!f.demangled.contains(mustContain))
            continue;
        auto* h = HyprlandAPI::createFunctionHook(PHANDLE, f.address, fn);
        if (h && h->hook())
            return h;
        return nullptr;
    }
    return nullptr;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    PHANDLE = handle;
    if (std::string(__hyprland_api_get_hash()) != std::string(__hyprland_api_get_client_hash())) {
        HyprlandAPI::addNotification(PHANDLE, "[hyprglass] built for another Hyprland version: rebuild it", CHyprColor{1.0, 0.2, 0.2, 1.0}, 8000);
        throw std::runtime_error("[hyprglass] version mismatch");
    }

    g_hkBlur = hookByName("blurMainFramebuffer", "IHyprRenderer::blurMainFramebuffer(", (void*)&hkBlurMain);
    g_hkPass = hookByName("render", "Render::CRenderPass::render(Render::CRenderContext&", (void*)&hkPassRender);
    if (!g_hkBlur || !g_hkPass)
        HyprlandAPI::addNotification(PHANDLE, "[hyprglass] could not hook the renderer: no glass", CHyprColor{1.0, 0.6, 0.2, 1.0}, 8000);

    g_cmd = HyprlandAPI::registerHyprCtlCommand(PHANDLE, IPC::Socket1::SCommand{.name = "hyprglass", .match = IPC::Socket1::COMMAND_MATCH_PREFIX, .handler = onCommand});
    return {"hyprglass", "macOS-style Liquid Glass behind shell surfaces, drawn by Hyprland", "Valtterios", "0.1"};
}

APICALL EXPORT void PLUGIN_EXIT() {
    g_glass.clear();
    g_out.clear();
    if (g_gl.prog)
        glDeleteProgram(g_gl.prog);
    if (g_gl.vao)
        glDeleteVertexArrays(1, &g_gl.vao);
    g_gl = {};
}
