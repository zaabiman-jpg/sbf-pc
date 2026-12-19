#include <math.h>
/**
 * PowerVR2 OpenGL Renderer
 *
 * Renders PVR2 triangle lists using OpenGL 3.3 core.
 * Currently renders colored triangles without texturing.
 */

#include "hal/pvr2.h"
#include "recompiler/sh4_cpu.h"
#include "platform/platform.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#ifdef HAS_OPENGL

#include <GL/glew.h>

static GLuint g_shader;
static GLuint g_vao;
static GLuint g_vbo;
static GLint  g_uniform_screen_size;
static int    g_width = 640;
static int    g_height = 480;
/* PC picture settings. The game draws a 640x480 picture; it is rendered
 * into an offscreen buffer `scale` times that size (render_scale), and with
 * widescreen = 1 the buffer is 16:9: the 640-wide picture sits in the middle
 * and whatever the game draws past its left and right edges shows in the
 * margins (2D overlays stay 4:3). pvr2_render_to_window then fits the
 * buffer into the window. g_width x g_height is the buffer's size. */
static int    g_scale = 1, g_wide = 0;
static int    g_auto_scale = 0;   /* render_scale = auto */
static float  g_lw = 640.0f;          /* logical width: 640, or 853.3 */
static GLuint g_fbo, g_fbo_col, g_fbo_depth;
static GLuint g_shot_fbo, g_shot_col;
static GLint  g_u_xoff;
/* Vertex shader: PVR2 screen-space coords → NDC */
static const char *vert_shader_src =
    "#version 330 core\n"
    "layout(location = 0) in vec3 aPos;\n"
    "layout(location = 1) in vec2 aUV;\n"
    "layout(location = 2) in vec4 aColor;\n"
    "layout(location = 3) in vec4 aOffset;\n"
    "out vec4 vColor;\n"
    "out vec4 vOffset;\n"
    "out float vInvW;\n"
    "out vec2 vUV;\n"
    "uniform vec2 uScreenSize;\n"    /* logical size: 640 or 853.3 by 480 */
    "uniform float uXOff;\n"         /* (logical width - 640) / 2 */
    "void main() {\n"
        "    float x = ((aPos.x + uXOff) / uScreenSize.x) * 2.0 - 1.0;\n"
    "    float y = 1.0 - (aPos.y / uScreenSize.y) * 2.0;\n"
    /* z is 1/w: bigger is nearer. Map it to a depth that shrinks as it
     * grows, so GL's 'less' means the PVR's 'greater'. */
    "    float iw = max(aPos.z, 1e-9);\n"
    "    float z = 1.0 - iw / (iw + 1.0);\n"
    /* Give GL the real w (1/z), so texture coordinates and colours are
     * interpolated perspective-correct, as the PVR does. With w = 1 they were
     * interpolated linearly across the screen: a big polygon reaching towards
     * the camera (the lake surface, whose near corners lie millions of pixels
     * off screen) had its texture smeared into bright streaks and swimming as
     * the camera moved. The fragment shader takes 1/w from gl_FragCoord.w. */
    "    float w = 1.0 / iw;\n"
    "    gl_Position = vec4(x * w, y * w, (z * 2.0 - 1.0) * w, w);\n"
    "    vColor = aColor;\n"
    "    vOffset = aOffset;\n"
    "    vInvW = iw;\n"
    "    vUV = aUV;\n"
    "}\n";

/* Fragment shader: the PVR's texture/shading instructions. */
static const char *frag_shader_src =
    "#version 330 core\n"
    "in vec4 vColor;\n"
    "in vec2 vUV;\n"
    "in vec4 vOffset;\n"
    "in float vInvW;\n"
    "out vec4 FragColor;\n"
    "uniform int uOffset;\n"      /* PCW offset bit: add the specular colour */
    "uniform int uFogMode;\n"     /* TSP 23:22 - 0 table, 1 vertex, 2 none, 3 table mode 2 */
    "uniform vec3 uFogTableCol;\n"
    "uniform vec3 uFogVertCol;\n"
    "uniform float uFogDensity;\n"
    "uniform float uDepthScale;\n"
    "uniform float uFogTable[128];\n"
    "uniform float uFogTableLo[128];\n"
    "float fog_table() {\n"
    "    float x = clamp(gl_FragCoord.w * uFogDensity, 1.0, 255.9999);\n"
    "    float e = floor(log2(x));\n"
    "    float m = x / exp2(e) - 1.0;\n"
    "    float i = clamp(e * 16.0 + m * 16.0, 0.0, 127.999);\n"
    /* Each entry holds two values, bits 15-8 at its start and 7-0 at its
     * end; the PVR interpolates between the two of the same entry. */
    "    int k = int(floor(i));\n"
    "    return mix(uFogTable[k], uFogTableLo[k], fract(i));\n"
    "}\n"
    "uniform sampler2D uTex;\n"
    "uniform int uTextured;\n"     /* 0/1 */
    "uniform int uShading;\n"      /* 0 decal, 1 modulate, 2 decal alpha, 3 modulate alpha */
    "uniform int uUseAlpha;\n"     /* TSP 'use alpha': vertex alpha counts */
    "uniform int uIgnoreTexA;\n"   /* TSP 'ignore texture alpha' */
    "uniform float uAlphaRef;\n"   /* punch-through cutoff, <0 for none */
    "uniform vec4 uUVXform;\n"    /* uv * xy + zw: a rendered frame used as a texture */
    "void main() {\n"
    "    vec4 col = clamp(vColor, 0.0, 1.0);\n"   /* the PVR keeps 8-bit colours: intensity x face colour saturates */
    "    if (uUseAlpha == 0) col.a = 1.0;\n"
    "    vec4 o = col;\n"
    "    if (uTextured != 0) {\n"
    "        vec4 t = texture(uTex, vUV * uUVXform.xy + uUVXform.zw);\n"
    "        if (uIgnoreTexA != 0) t.a = 1.0;\n"
    "        if (uShading == 0)      o = t;\n"
    "        else if (uShading == 1) o = vec4(t.rgb * col.rgb, t.a);\n"
    "        else if (uShading == 2) o = vec4(mix(col.rgb, t.rgb, t.a), col.a);\n"
    "        else                    o = t * col;\n"
    "    }\n"
    "    if (uOffset != 0 && uTextured != 0) o.rgb = min(o.rgb + clamp(vOffset.rgb, 0.0, 1.0), 1.0);\n"
    "    if (uAlphaRef >= 0.0 && o.a < uAlphaRef) discard;\n"
    "    if (uFogMode == 0) o.rgb = mix(o.rgb, uFogTableCol, fog_table());\n"
    "    else if (uFogMode == 1 && uOffset != 0) o.rgb = mix(o.rgb, uFogVertCol, clamp(vOffset.a, 0.0, 1.0));\n"
    "    else if (uFogMode == 3) o = vec4(uFogTableCol, fog_table());\n"
    "    FragColor = o;\n"
    /* Depth is 1/w squeezed into 0..1, in a float buffer: near 0 that keeps
     * layers whose 1/w differs by 4e-8 apart (the 2D menus rely on it). */
    "    gl_FragDepth = min(gl_FragCoord.w / (gl_FragCoord.w + 1.0) * uDepthScale, 1.0);\n"
    "}\n";

/* Uniforms of the polygon shader. */
static GLint g_u_tex, g_u_textured, g_u_shading, g_u_use_alpha, g_u_ignore_ta, g_u_alpha_ref;
static GLint g_u_uvx;
static GLint g_u_offset, g_u_fog_mode, g_u_fog_tcol, g_u_fog_vcol, g_u_fog_density, g_u_fog_table, g_u_fog_table_lo;
static GLint g_u_depth_scale = -1;
static int g_no_fog = -1;

/* ---- texture cache ------------------------------------------------------ */

#define TEX_CACHE 512
static struct {
    uint32_t tsp_key, tcw;
    uint64_t hash;
    GLuint id;
    unsigned last_frame;
} g_tex[TEX_CACHE];
static unsigned g_frame_no;
static uint8_t *g_tex_buf;

/* Only the TSP bits that change the decoded image take part in the key. */
#define TSP_IMAGE_BITS 0x3Fu

static GLuint texture_for(uint32_t tsp, uint32_t tcw) {
    uint32_t key = tsp & TSP_IMAGE_BITS;
    int free_slot = -1, oldest = 0;
    for (int i = 0; i < TEX_CACHE; i++) {
        if (g_tex[i].id && g_tex[i].tcw == tcw && g_tex[i].tsp_key == key) {
            /* Check the bytes once per frame; textures get rewritten in
             * place, palettes especially. */
            if (g_tex[i].last_frame != g_frame_no) {
                uint64_t h = pvr2_tex_hash(tsp, tcw);
                g_tex[i].last_frame = g_frame_no;
                if (h != g_tex[i].hash) {
                    int w, hh;
                    if (pvr2_tex_decode(tsp, tcw, g_tex_buf, &w, &hh)) {
                        glBindTexture(GL_TEXTURE_2D, g_tex[i].id);
                        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, hh, 0,
                                     GL_RGBA, GL_UNSIGNED_BYTE, g_tex_buf);
                    }
                    g_tex[i].hash = h;
                }
            }
            return g_tex[i].id;
        }
        if (!g_tex[i].id) { if (free_slot < 0) free_slot = i; }
        else if (g_tex[i].last_frame < g_tex[oldest].last_frame) oldest = i;
    }
    int s = free_slot >= 0 ? free_slot : oldest;
    if (!g_tex[s].id) glGenTextures(1, &g_tex[s].id);
    g_tex[s].tcw = tcw;
    g_tex[s].tsp_key = key;
    g_tex[s].last_frame = g_frame_no;
    g_tex[s].hash = pvr2_tex_hash(tsp, tcw);
    int w = 8, hh = 8;
    glBindTexture(GL_TEXTURE_2D, g_tex[s].id);
    if (pvr2_tex_decode(tsp, tcw, g_tex_buf, &w, &hh)) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, hh, 0, GL_RGBA, GL_UNSIGNED_BYTE, g_tex_buf);
        /* DCRECOMP_TEXDUMP=dir: write the first textures out as PPMs. */
        static int dumped = 0; const char *dir = getenv("DCRECOMP_TEXDUMP");
        if (dir && dumped < 40) {
            char path[512];
            snprintf(path, sizeof path, "%s/tex%02d_%08X_%08X_%dx%d.ppm", dir, dumped++, tcw, tsp, w, hh);
            FILE *f = fopen(path, "wb");
            if (f) {
                fprintf(f, "P6\n%d %d\n255\n", w, hh);
                for (int k = 0; k < w * hh; k++) {
                    /* alpha over magenta, so transparency shows */
                    int a = g_tex_buf[k * 4 + 3];
                    unsigned char px[3] = {
                        (unsigned char)((g_tex_buf[k*4] * a + 255 * (255 - a)) / 255),
                        (unsigned char)((g_tex_buf[k*4+1] * a) / 255),
                        (unsigned char)((g_tex_buf[k*4+2] * a + 255 * (255 - a)) / 255) };
                    fwrite(px, 1, 3, f);
                }
                fclose(f);
            }
        }
    }
    return g_tex[s].id;
}

static GLenum blend_factor(uint32_t f, int is_src) {
    switch (f & 7) {
    case 0: return GL_ZERO;
    case 1: return GL_ONE;
    case 2: return is_src ? GL_DST_COLOR : GL_SRC_COLOR;            /* "other colour" */
    case 3: return is_src ? GL_ONE_MINUS_DST_COLOR : GL_ONE_MINUS_SRC_COLOR;
    case 4: return GL_SRC_ALPHA;
    case 5: return GL_ONE_MINUS_SRC_ALPHA;
    case 6: return GL_DST_ALPHA;
    default: return GL_ONE_MINUS_DST_ALPHA;
    }
}

/* ISP depth compare, in PVR terms (on 1/w). Depth grows with 1/w (see the
 * fragment shader), so the compares are the same in GL. */
static GLenum depth_func(uint32_t isp) {
    switch ((isp >> 29) & 7) {
    case 0: return GL_NEVER;
    case 1: return GL_LESS;
    case 2: return GL_EQUAL;
    case 3: return GL_LEQUAL;
    case 4: return GL_GREATER;
    case 5: return GL_NOTEQUAL;
    case 6: return GL_GEQUAL;
    default: return GL_ALWAYS;
    }
}

/* ---- rendered frames used as textures -----------------------------------
 * A game can texture from a frame the PVR rendered earlier (SBF's Continue
 * screen shows the last game frame behind the countdown). The frame only
 * exists in GL here, so after each render it is copied into a texture,
 * keyed by the address it was rendered to (FB_W_SOF1); a polygon whose
 * texture address falls inside that frame samples the copy instead. */
#define RTT_SLOTS 4
static struct { uint32_t addr, stride, height, sig, fmt; GLuint tex; unsigned frame; int written; } g_rtt[RTT_SLOTS];

/* A sample of the VRAM under a frame. The renderer never writes VRAM, so if
 * this changes the game has put something else there (a texture upload)
 * and the copy no longer stands for those bytes. */
static uint32_t rtt_sig(uint32_t base, uint32_t len) {
    const uint8_t *vram = sh4_get_vram_ptr();
    uint32_t h = 2166136261u;
    if (!vram) return 0;
    for (uint32_t k = 0; k < 256; k++) {
        uint32_t o = (base + (len / 256) * k) & (DC_VRAM_SIZE - 4);
        h = (h ^ *(const uint32_t *)(vram + o)) * 16777619u;
    }
    return h;
}

static void rtt_capture(void) {
    uint32_t addr = dc_hw_peek_reg(0x005F8060) & 0x00FFFFFF;
    uint32_t stride = (dc_hw_peek_reg(0x005F804C) & 0x1FF) * 8;
    if (!stride) stride = 640 * 2;
    int s = -1, old = 0;
    for (int i = 0; i < RTT_SLOTS; i++) {
        if (g_rtt[i].tex && g_rtt[i].addr == addr) { s = i; break; }
        if (!g_rtt[i].tex) { if (s < 0) s = i; }
        else if (g_rtt[i].frame < g_rtt[old].frame) old = i;
    }
    if (s < 0) s = old;
    if (!g_rtt[s].tex) glGenTextures(1, &g_rtt[s].tex);
    g_rtt[s].addr = addr; g_rtt[s].stride = stride; g_rtt[s].height = 480;
    g_rtt[s].frame = g_frame_no;
    g_rtt[s].sig = rtt_sig(addr, stride * 480);
    g_rtt[s].fmt = dc_hw_peek_reg(0x005F8048) & 7;   /* FB_W_CTRL pixel format */
    g_rtt[s].written = 0;
    sh4_vram32_hook_armed = 1;   /* CPU reads of this frame go through fb_read_hook */
    glBindTexture(GL_TEXTURE_2D, g_rtt[s].tex);
    /* the 640x480 picture only, without widescreen margins */
    glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (int)((g_lw - 640.0f) / 2 * g_scale), 0,
                     640 * g_scale, 480 * g_scale, 0);
}

/* What the CPU reads from the 32-bit VRAM area inside a rendered frame: the
 * frame in FB_W_CTRL's pixel format, as the PVR would have written it. Made
 * on the first such read after the frame was drawn and kept beside VRAM, so
 * nothing the game stored there (textures share those bytes in this model)
 * is overwritten. SBF's Continue? screen copies the last game frame so. */
static GLuint g_wb_read_fbo, g_wb_fbo, g_wb_col;
static uint8_t *g_fb_shadow[RTT_SLOTS];
static void fb_shadow_fill(int i) {
    uint32_t st = g_rtt[i].stride;
    if (!g_fb_shadow[i]) g_fb_shadow[i] = (uint8_t *)malloc(1024 * 4 * 480);
    if (!g_fb_shadow[i] || st > 1024 * 4) return;
    if (!g_wb_fbo) {
        glGenFramebuffers(1, &g_wb_read_fbo);
        glGenFramebuffers(1, &g_wb_fbo);
        glGenTextures(1, &g_wb_col);
        glBindTexture(GL_TEXTURE_2D, g_wb_col);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 640, 480, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glBindFramebuffer(GL_FRAMEBUFFER, g_wb_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_wb_col, 0);
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_wb_read_fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_rtt[i].tex, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_wb_fbo);
    glBlitFramebuffer(0, 0, 640 * g_scale, 480 * g_scale, 0, 0, 640, 480, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_wb_fbo);
    static unsigned char px[640 * 480 * 4];
    glReadPixels(0, 0, 640, 480, GL_RGBA, GL_UNSIGNED_BYTE, px);
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    int fmt = (int)g_rtt[i].fmt, bpp = (fmt == 4) ? 3 : (fmt >= 5) ? 4 : 2;
    memset(g_fb_shadow[i], 0, (size_t)st * 480);
    for (int y = 0; y < 480; y++) {
        const unsigned char *row = px + (size_t)(479 - y) * 640 * 4;
        uint8_t *out = g_fb_shadow[i] + (size_t)y * st;
        for (int x = 0; x < 640 && (uint32_t)(x * bpp + bpp) <= st; x++) {
            unsigned r = row[x * 4], g = row[x * 4 + 1], b = row[x * 4 + 2];
            uint32_t v;
            switch (fmt) {
            case 0: v = ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3); break;
            case 1: v = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3); break;
            case 2: v = 0xF000u | ((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4); break;
            case 3: v = 0x8000u | ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3); break;
            default: v = 0xFF000000u | (r << 16) | (g << 8) | b; break;
            }
            for (int k = 0; k < bpp; k++) out[x * bpp + k] = (uint8_t)(v >> (8 * k));
        }
    }
    static int logged = 0;
    if (logged < 4) { logged++; printf("[PVR2] game reads its frame at %06X back; copied out of the renderer\n", g_rtt[i].addr); }
}
static const uint8_t *fb_read_hook(uint32_t off32) {
    for (int i = 0; i < RTT_SLOTS; i++) {
        if (!g_rtt[i].tex) continue;
        uint32_t base = g_rtt[i].addr & (DC_VRAM_SIZE - 1), len = g_rtt[i].stride * 480;
        if (off32 < base || off32 >= base + len) continue;
        if (!g_rtt[i].written) { fb_shadow_fill(i); g_rtt[i].written = 1; }
        return g_fb_shadow[i] ? g_fb_shadow[i] + (off32 - base) : NULL;
    }
    return NULL;
}
/* The copy of the frame that a texture at `tcw` reads from, or 0. Sets the
 * shader's UV transform: game UVs are over a texW x texH texture laid on
 * the frame at (x0, y0); the copy covers the 640x480 frame, bottom row
 * first. */
static GLuint rtt_lookup(uint32_t tsp, uint32_t tcw) {
    uint32_t a = (tcw & 0x1FFFFF) << 3;
    for (int i = 0; i < RTT_SLOTS; i++) {
        if (!g_rtt[i].tex) continue;
        uint32_t base = g_rtt[i].addr, end = base + g_rtt[i].stride * g_rtt[i].height;
        if (a != base) continue;   /* only a texture placed on the frame itself */
        if (rtt_sig(base, end - base) != g_rtt[i].sig) { g_rtt[i].addr = 0xFFFFFFFFu; continue; }
        uint32_t off = a - base;
        float x0 = (float)((off % g_rtt[i].stride) / 2), y0 = (float)(off / g_rtt[i].stride);
        float tw = (float)(8u << ((tsp >> 3) & 7)), th = (float)(8u << (tsp & 7));
        float fw = (float)(g_rtt[i].stride / 2), fh = (float)g_rtt[i].height;
        glUniform4f(g_u_uvx, tw / fw, -th / fh, x0 / fw, 1.0f - y0 / fh);
        static int logged = 0;
        if (logged < 4 && getenv("DCRECOMP_FBTEXLOG")) {
            logged++;
            printf("[FBTEX] texture %06X (%gx%g) reads frame %06X at %g,%g\n", a, tw, th, base, x0, y0);
        }
        return g_rtt[i].tex;
    }
    return 0;
}

/* Set GL state for one run of vertices sharing a polygon header. */
static void apply_state(const PVR2RenderVertex *v, int list) {
    uint32_t pcw = v->pcw, tsp = v->tsp, tcw = v->tcw, isp = v->isp;
    int textured = (pcw >> 3) & 1;
    glUniform1i(g_u_textured, textured);
    glUniform1i(g_u_shading, (int)((tsp >> 6) & 3));
    glUniform1i(g_u_use_alpha, (int)((tsp >> 20) & 1));
    glUniform1i(g_u_ignore_ta, (int)((tsp >> 19) & 1));
    { static int nooff = -1; if (nooff < 0) nooff = getenv("DCRECOMP_NO_OFFSET") ? 1 : 0;
      glUniform1i(g_u_offset, nooff ? 0 : (int)((pcw >> 2) & 1)); }
    { static int mask = -1; if (mask < 0) { const char *e = getenv("DCRECOMP_FOGOFF"); mask = e ? (int)strtol(e, NULL, 0) : 0; }
      int fm = (int)((tsp >> 22) & 3);
      glUniform1i(g_u_fog_mode, g_no_fog || (mask >> fm & 1) || (mask & 16 && list == PVR2_LIST_TRANS) ? 2 : fm); }
    if (list == PVR2_LIST_PUNCHTHRU)
        glUniform1f(g_u_alpha_ref, (float)(dc_hw_peek_reg(0x005F811C) & 0xFF) / 255.0f);
    else
        glUniform1f(g_u_alpha_ref, -1.0f);

    if (textured) {
        glActiveTexture(GL_TEXTURE0);
        GLuint ft = rtt_lookup(tsp, tcw);
        if (ft) glBindTexture(GL_TEXTURE_2D, ft);
        else {
            glUniform4f(g_u_uvx, 1.0f, 1.0f, 0.0f, 0.0f);
            glBindTexture(GL_TEXTURE_2D, texture_for(tsp, tcw));
        }
        GLint filt = ((tsp >> 13) & 3) ? GL_LINEAR : GL_NEAREST;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt);
        /* flip U/V: bits 18/17; clamp U/V: bits 16/15. */
        GLint ws = ((tsp >> 16) & 1) ? GL_CLAMP_TO_EDGE : ((tsp >> 18) & 1) ? GL_MIRRORED_REPEAT : GL_REPEAT;
        GLint wt = ((tsp >> 15) & 1) ? GL_CLAMP_TO_EDGE : ((tsp >> 17) & 1) ? GL_MIRRORED_REPEAT : GL_REPEAT;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, ws);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wt);
    }

    if (list == PVR2_LIST_TRANS) {
        glEnable(GL_BLEND);
        glBlendFunc(blend_factor(tsp >> 29, 1), blend_factor(tsp >> 26, 0));
        glDepthMask(GL_FALSE);
    } else {
        glDisable(GL_BLEND);
        glDepthMask(((isp >> 26) & 1) ? GL_FALSE : GL_TRUE);
    }
    glDepthFunc(depth_func(isp));
    /* Culling, ISP bits 28-27: 2 drops triangles of negative area, 3 of
     * positive (strips keep their winding: odd triangles are swapped in the
     * TA). SBF draws the lake surface twice, an opaque copy that culls from
     * above and a 55% see-through copy; with no culling the opaque copy hid
     * everything under the water (the piles, the lure's lower hook, the lake
     * bed), so the lake looked solid cyan from the boat. Mode 1 (cull tiny
     * triangles) is not done. DCRECOMP_NO_CULL=1 turns culling off. */
    { static int nocull = -1; if (nocull < 0) nocull = getenv("DCRECOMP_NO_CULL") ? 1 : 0;
      uint32_t cm = (isp >> 27) & 3;
      if (nocull || cm < 2) glDisable(GL_CULL_FACE);
      else { glEnable(GL_CULL_FACE); glCullFace(cm == 2 ? GL_FRONT : GL_BACK); } }
    /* SBF draws the lake surface twice: opaque, then a see-through copy
     * over it, triangulated differently. Their depths differ by rounding,
     * so with a 'greater' compare the copy won on some pixels and lost on
     * others, changing from frame to frame (the flicker under water). A
     * translucent polygon is pulled forward by 0.2% of its depth, so a copy
     * lying on an opaque surface always passes; real occluders are far
     * further in front than that. */
    { static float tb = -1.0f; if (tb < 0.0f) { const char *e = getenv("DCRECOMP_TRANS_DEPTH_BIAS"); tb = e ? (float)atof(e) : 0.002f; }
      uint32_t cmp = (isp >> 29) & 7;
      glUniform1f(g_u_depth_scale, (list == PVR2_LIST_TRANS && (cmp == 4 || cmp == 6)) ? 1.0f + tb : 1.0f); }
}

static GLuint compile_shader(GLenum type, const char *source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);

    GLint ok;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(shader, sizeof(log), NULL, log);
        fprintf(stderr, "[PVR2] Shader compile error: %s\n", log);
    }
    return shader;
}

int pvr2_render_init(int width, int height) {
    g_width = width;
    g_height = height;

    /* Initialize GLEW */
    glewExperimental = GL_TRUE;
    GLenum err = glewInit();
    if (err != GLEW_OK) {
        fprintf(stderr, "[PVR2] GLEW init failed: %s\n", glewGetErrorString(err));
        return -1;
    }
    /* Clear any GL error from glewInit */
    while (glGetError() != GL_NO_ERROR) {}

    printf("[PVR2] OpenGL %s (%s)\n",
           glGetString(GL_VERSION), glGetString(GL_RENDERER));

    /* Create shader program */
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vert_shader_src);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, frag_shader_src);

    g_shader = glCreateProgram();
    glAttachShader(g_shader, vs);
    glAttachShader(g_shader, fs);
    glLinkProgram(g_shader);

    GLint ok;
    glGetProgramiv(g_shader, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetProgramInfoLog(g_shader, sizeof(log), NULL, log);
        fprintf(stderr, "[PVR2] Shader link error: %s\n", log);
        return -1;
    }

    glDeleteShader(vs);
    glDeleteShader(fs);

    g_uniform_screen_size = glGetUniformLocation(g_shader, "uScreenSize");
    g_u_tex        = glGetUniformLocation(g_shader, "uTex");
    g_u_textured   = glGetUniformLocation(g_shader, "uTextured");
    g_u_shading    = glGetUniformLocation(g_shader, "uShading");
    g_u_use_alpha  = glGetUniformLocation(g_shader, "uUseAlpha");
    g_u_ignore_ta  = glGetUniformLocation(g_shader, "uIgnoreTexA");
    g_u_alpha_ref  = glGetUniformLocation(g_shader, "uAlphaRef");
    g_u_offset      = glGetUniformLocation(g_shader, "uOffset");
    g_u_fog_mode    = glGetUniformLocation(g_shader, "uFogMode");
    g_u_fog_tcol    = glGetUniformLocation(g_shader, "uFogTableCol");
    g_u_fog_vcol    = glGetUniformLocation(g_shader, "uFogVertCol");
    g_u_fog_density = glGetUniformLocation(g_shader, "uFogDensity");
    g_u_depth_scale = glGetUniformLocation(g_shader, "uDepthScale");
    g_u_fog_table   = glGetUniformLocation(g_shader, "uFogTable");
    g_u_fog_table_lo = glGetUniformLocation(g_shader, "uFogTableLo");
    g_u_uvx         = glGetUniformLocation(g_shader, "uUVXform");
    g_tex_buf = (uint8_t *)malloc(1024 * 1024 * 4);

    /* Create VAO/VBO */
    glGenVertexArrays(1, &g_vao);
    glGenBuffers(1, &g_vbo);

    glBindVertexArray(g_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);

    /* Vertex layout: PVR2RenderVertex = { x,y,z, u,v, r,g,b,a } */
    /* Position (vec3) at location 0, offset 0 */
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE,
        sizeof(PVR2RenderVertex), (void*)0);
    glEnableVertexAttribArray(0);

    /* UV (vec2) at location 1, offset 12 */
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE,
        sizeof(PVR2RenderVertex), (void*)(3 * sizeof(float)));
    glEnableVertexAttribArray(1);

    /* Color (vec4) at location 2, offset 20 */
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE,
        sizeof(PVR2RenderVertex), (void*)(5 * sizeof(float)));
    glEnableVertexAttribArray(2);

    /* Offset (specular) colour, alpha = vertex fog density, at location 3 */
    glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE,
        sizeof(PVR2RenderVertex), (void*)(9 * sizeof(float)));
    glEnableVertexAttribArray(3);

    glBindVertexArray(0);

    g_u_xoff = glGetUniformLocation(g_shader, "uXOff");

    /* The offscreen picture buffer (see g_scale above). */
    /* render_scale = auto (the default): follow the window, see
     * pvr2_render_to_window. Start at 2 until the first present says more. */
    { const char *rs = platform_setting("render_scale");
      g_auto_scale = !rs || !*rs || rs[0] == 'a' || rs[0] == 'A';
      g_scale = g_auto_scale ? 2 : atoi(rs); }
    if (g_scale < 1) g_scale = 1;
    if (g_scale > 8) g_scale = 8;
    g_wide = platform_setting_int("widescreen", 0) ? 1 : 0;
    g_lw = g_wide ? 480.0f * 16.0f / 9.0f : 640.0f;
    width = (int)(g_lw * g_scale + 0.5f);
    height = 480 * g_scale;
    g_width = width; g_height = height;
    glGenTextures(1, &g_fbo_col);
    glBindTexture(GL_TEXTURE_2D, g_fbo_col);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glGenRenderbuffers(1, &g_fbo_depth);
    glBindRenderbuffer(GL_RENDERBUFFER, g_fbo_depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT32F, width, height);
    glGenFramebuffers(1, &g_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_fbo_col, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, g_fbo_depth);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "[PVR2] offscreen buffer %dx%d incomplete\n", width, height);
        return -1;
    }
    sh4_vram32_read_hook = fb_read_hook;
    printf("[PVR2] picture %dx%d (scale %d%s)\n", width, height, g_scale, g_wide ? ", 16:9" : "");

    /* Initial GL state */
    glViewport(0, 0, width, height);
    glClearColor(0.0f, 0.0f, 0.1f, 1.0f);
    glDisable(GL_CULL_FACE);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_GEQUAL);

    printf("[PVR2] Renderer initialized (%dx%d)\n", width, height);
    return 0;
}

void pvr2_render_destroy(void) {
    if (g_vbo) { glDeleteBuffers(1, &g_vbo); g_vbo = 0; }
    if (g_vao) { glDeleteVertexArrays(1, &g_vao); g_vao = 0; }
    if (g_shader) { glDeleteProgram(g_shader); g_shader = 0; }
}


/* ---- Framebuffer presentation ------------------------------------------ */

static GLuint g_fb_tex = 0;
static GLuint g_fb_shader = 0;
static GLuint g_fb_vao = 0, g_fb_vbo = 0;
static unsigned char *g_fb_pixels = NULL;
static int g_fb_logged = 0;

static const char *fb_vert_src =
    "#version 330 core\n"
    "layout(location=0) in vec2 pos;\n"
    "out vec2 uv;\n"
    "void main(){ uv = vec2((pos.x+1.0)*0.5, 1.0-(pos.y+1.0)*0.5);\n"
    "             gl_Position = vec4(pos,0.0,1.0); }\n";

static const char *fb_frag_src =
    "#version 330 core\n"
    "in vec2 uv; out vec4 frag; uniform sampler2D fb;\n"
    "void main(){ frag = texture(fb, uv); }\n";

static void fb_init(void) {
    if (g_fb_tex)
        return;
    GLuint vs = compile_shader(GL_VERTEX_SHADER, fb_vert_src);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fb_frag_src);
    g_fb_shader = glCreateProgram();
    glAttachShader(g_fb_shader, vs);
    glAttachShader(g_fb_shader, fs);
    glLinkProgram(g_fb_shader);
    glDeleteShader(vs);
    glDeleteShader(fs);

    static const float quad[] = { -1,-1,  1,-1,  -1, 1,   1,-1,  1, 1,  -1, 1 };
    glGenVertexArrays(1, &g_fb_vao);
    glGenBuffers(1, &g_fb_vbo);
    glBindVertexArray(g_fb_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_fb_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), (void *)0);

    glGenTextures(1, &g_fb_tex);
    glBindTexture(GL_TEXTURE_2D, g_fb_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

int pvr2_present_framebuffer(uint32_t fb_addr, uint32_t fb_ctrl, int width, int height) {
    const uint8_t *vram = sh4_get_vram32_ptr();   /* framebuffers are in the 32-bit area */
    if (!vram || width <= 0 || height <= 0)
        return 0;

    fb_init();
    if (!g_fb_pixels)
        g_fb_pixels = (unsigned char *)malloc(1024 * 1024 * 4);
    if (!g_fb_pixels)
        return 0;

    /* FB_R_CTRL bits 2:0 select the scanout format. */
    int fmt = (int)(fb_ctrl & 0x7);
    uint32_t base = fb_addr & 0x00FFFFFF;
    if (base >= DC_VRAM_SIZE)
        base = 0;

    int nonzero = 0;
    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            uint32_t r = 0, g = 0, b = 0;
            if (fmt == 0 || fmt == 1) {                 /* RGB555 / RGB565 */
                uint32_t off = base + (uint32_t)(y * width + x) * 2;
                if (off + 1 >= DC_VRAM_SIZE) continue;
                uint16_t p = (uint16_t)(vram[off] | (vram[off + 1] << 8));
                if (fmt == 0) {
                    r = ((p >> 10) & 0x1F) << 3;
                    g = ((p >> 5) & 0x1F) << 3;
                    b = (p & 0x1F) << 3;
                } else {
                    r = ((p >> 11) & 0x1F) << 3;
                    g = ((p >> 5) & 0x3F) << 2;
                    b = (p & 0x1F) << 3;
                }
                if (p) nonzero++;
            } else if (fmt == 2) {                      /* RGB888, 3 bytes */
                uint32_t off = base + (uint32_t)(y * width + x) * 3;
                if (off + 2 >= DC_VRAM_SIZE) continue;
                b = vram[off]; g = vram[off + 1]; r = vram[off + 2];
                if (r | g | b) nonzero++;
            } else {                                    /* 0888 / 8888 */
                uint32_t off = base + (uint32_t)(y * width + x) * 4;
                if (off + 3 >= DC_VRAM_SIZE) continue;
                b = vram[off]; g = vram[off + 1]; r = vram[off + 2];
                if (r | g | b) nonzero++;
            }
            unsigned char *px = g_fb_pixels + ((size_t)y * width + x) * 4;
            px[0] = (unsigned char)r; px[1] = (unsigned char)g;
            px[2] = (unsigned char)b; px[3] = 255;
        }
    }

    /* If the scanout window is blank, say whether VRAM holds anything at all
     * and where - during bring-up "nothing on screen" and "nothing anywhere"
     * are very different problems. */
    if (g_fb_logged < 3 && nonzero == 0) {
        size_t used = 0, first = (size_t)-1;
        for (size_t i = 0; i < DC_VRAM_SIZE; i += 4) {
            if (*(const uint32_t *)(vram + i)) {
                used++;
                if (first == (size_t)-1) first = i;
            }
        }
        printf("[PVR2] VRAM: %zu non-zero words, first at 0x%06zX\n", used, first == (size_t)-1 ? (size_t)0 : first);
    }

    if (g_fb_logged < 3) {
        g_fb_logged++;
        printf("[PVR2] present: addr 0x%06X fmt %d %dx%d, %d non-black pixels\n",
               base, fmt, width, height, nonzero);
    }

    /* Nothing in the framebuffer. Draw it anyway and we paint black over the
     * frame the tile accelerator just rendered - two presenters, one window,
     * and the empty one wins because it runs last. Leave the rendered frame
     * where it is; the caller skips its swap on a zero return. */
    if (!nonzero)
        return 0;

    glBindTexture(GL_TEXTURE_2D, g_fb_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, g_fb_pixels);

    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    glViewport((int)((g_lw - 640.0f) / 2 * g_scale), 0, 640 * g_scale, 480 * g_scale);
    glDisable(GL_DEPTH_TEST);
    glUseProgram(g_fb_shader);
    glBindVertexArray(g_fb_vao);
    glBindTexture(GL_TEXTURE_2D, g_fb_tex);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glViewport(0, 0, g_width, g_height);

    return nonzero;
}

/* Screenshots are taken at the logical size (640x480, or 853x480 in 16:9)
 * whatever render_scale is, so tools that read them see the same picture. */
static uint32_t g_prompt_frame = 0x80000000u;
int pvr2_start_prompt_shown(void) { return g_frame_no - g_prompt_frame < 90u; }

int pvr2_screenshot(const char *path) {
    int w = (int)(g_lw + 0.5f), h = 480;
    /* DCRECOMP_SHOT_FULL=1: at the render size (render_scale x 640x480);
     * =burst: only the burst.flag frames. */
    { static int full = -1; if (full < 0) { const char *e = getenv("DCRECOMP_SHOT_FULL"); full = !e ? 0 : e[0] == 'b' ? 2 : 1; }
      if (full == 1 || (full == 2 && strstr(path, ".burst"))) { w = g_width; h = g_height; } }
    /* The readback buffer follows the size asked for: full-size and 640x480
     * shots can mix, and render_scale = auto changes the full size. */
    { static int sw, sh;
      if (g_shot_fbo && (sw != w || sh != h)) {
          glBindTexture(GL_TEXTURE_2D, g_shot_col);
          glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
      }
      sw = w; sh = h; }
    if (!g_shot_fbo) {
        glGenTextures(1, &g_shot_col);
        glBindTexture(GL_TEXTURE_2D, g_shot_col);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glGenFramebuffers(1, &g_shot_fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, g_shot_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_shot_col, 0);
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_shot_fbo);
    glBlitFramebuffer(0, 0, g_width, g_height, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_shot_fbo);
    unsigned char *px = (unsigned char *)malloc((size_t)w * h * 3);
    if (!px) { glBindFramebuffer(GL_FRAMEBUFFER, g_fbo); return -1; }
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, px);
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);

    FILE *f = fopen(path, "wb");
    if (!f) { free(px); return -1; }
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    /* OpenGL hands back the bottom row first; a PPM starts at the top. */
    for (int y = h - 1; y >= 0; y--)
        fwrite(px + (size_t)y * w * 3, 1, (size_t)w * 3, f);
    fclose(f);
    free(px);
    printf("[PVR2] wrote %s (%dx%d)\n", path, w, h);
    return 0;
}

void pvr2_render_to_window(int dw, int dh) {
    if (!g_fbo || dw <= 0 || dh <= 0) return;
    /* fit the picture, keeping its shape */
    int w = dw, h = (int)((float)dw * 480.0f / g_lw + 0.5f);
    if (h > dh) { h = dh; w = (int)((float)dh * g_lw / 480.0f + 0.5f); }
    /* Auto render scale: draw at least as many lines as the window shows, so
     * the picture is never stretched up. A fixed 2x (1280x960) blown up to a
     * 1440-line fullscreen was a 1.5x bilinear stretch and looked soft next
     * to an emulator drawing at the screen's size. The new size takes effect
     * from the next frame. */
    if (g_auto_scale) {
        int want = (h + 479) / 480;
        if (want < 1) want = 1;
        if (want > 4) want = 4;
        if (want != g_scale) {
            g_scale = want;
            g_width = (int)(g_lw * g_scale + 0.5f); g_height = 480 * g_scale;
            glBindTexture(GL_TEXTURE_2D, g_fbo_col);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, g_width, g_height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            glBindRenderbuffer(GL_RENDERBUFFER, g_fbo_depth);
            glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT32F, g_width, g_height);
            printf("[PVR2] picture %dx%d (auto scale %d for a %dx%d window)\n", g_width, g_height, g_scale, dw, dh);
        }
    }
    int x = (dw - w) / 2, y = (dh - h) / 2;
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_fbo);
    glViewport(0, 0, dw, dh);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glBlitFramebuffer(0, 0, g_width, g_height, x, y, x + w, y + h, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    glViewport(0, 0, g_width, g_height);
    glClearColor(0.0f, 0.0f, 0.1f, 1.0f);
}

/* The background plane. Before any list, the PVR fills the tile with a
 * polygon the game keeps in VRAM: ISP_BACKGND_T gives its address (in the
 * object parameter area at PARAM_BASE), the extra words per vertex (skip)
 * and which vertex of the strip to start at. Three vertices give a
 * parallelogram, usually the whole screen; it can be flat, shaded or
 * textured. SBF's menus use a coloured one, so drawing a fixed clear colour
 * instead left the see-through parts of their pictures dark. */
static void draw_background(void) {
    const uint8_t *vr = sh4_get_vram32_ptr();   /* the object lists live in the 32-bit area */
    if (!vr) return;
    uint32_t t = dc_hw_peek_reg(0x005F808C), pb = dc_hw_peek_reg(0x005F8020);
    uint32_t a = (pb & 0xF00000) + ((t >> 3) & 0x1FFFFF) * 4;
    uint32_t skip = (t >> 24) & 7, first = t & 7;
    #define BGW(o) (*(const uint32_t *)(vr + ((o) & (DC_VRAM_SIZE - 4))))
    uint32_t isp = BGW(a), tsp = BGW(a + 4), tcw = BGW(a + 8);
    int textured = (isp >> 25) & 1, offset = (isp >> 24) & 1, uv16 = (isp >> 22) & 1;
    uint32_t vsize = 3 + skip;
    if (offset && !textured) offset = 0;
    PVR2RenderVertex v[4];
    memset(v, 0, sizeof v);
    for (int k = 0; k < 3; k++) {
        uint32_t p = a + 12 + (first + k) * vsize * 4;
        uint32_t w[8];
        for (int n = 0; n < 8; n++) w[n] = BGW(p + n * 4);
        memcpy(&v[k].x, &w[0], 4); memcpy(&v[k].y, &w[1], 4); memcpy(&v[k].z, &w[2], 4);
        int n = 3;
        if (textured) {
            if (uv16) { uint32_t uu = w[n] & 0xFFFF0000u, vv = w[n] << 16; memcpy(&v[k].u, &uu, 4); memcpy(&v[k].v, &vv, 4); n++; }
            else { memcpy(&v[k].u, &w[n], 4); memcpy(&v[k].v, &w[n + 1], 4); n += 2; }
        }
        uint32_t col = w[n++];
        v[k].a = (float)(col >> 24) / 255.0f; v[k].r = (float)((col >> 16) & 255) / 255.0f;
        v[k].g = (float)((col >> 8) & 255) / 255.0f; v[k].b = (float)(col & 255) / 255.0f;
        if (offset) {
            uint32_t oc = w[n++];
            v[k].or_ = (float)((oc >> 16) & 255) / 255.0f; v[k].og = (float)((oc >> 8) & 255) / 255.0f;
            v[k].ob = (float)(oc & 255) / 255.0f; v[k].oa = (float)(oc >> 24) / 255.0f;
        }
    }
    #undef BGW
    /* the fourth corner completes the parallelogram */
    float *p0 = &v[0].x, *p1 = &v[1].x, *p2 = &v[2].x, *p3 = &v[3].x;
    for (int n = 0; n < 13; n++) p3[n] = p1[n] + p2[n] - p0[n];
    for (int k = 0; k < 4; k++) {
        v[k].pcw = (textured ? 8u : 0u) | (offset ? 4u : 0u) | (((isp >> 23) & 1) ? 2u : 0u);
        v[k].isp = isp; v[k].tsp = tsp; v[k].tcw = tcw;
        if (!(v[k].z > 0.0f)) v[k].z = 1e-6f;
    }
    { static int on = -1; static uint32_t last;
      if (on < 0) on = getenv("DCRECOMP_BGLOG") ? 1 : 0;
      uint32_t sig = isp ^ tsp * 3 ^ tcw * 7 ^ (uint32_t)(v[0].r * 255) ^ ((uint32_t)(v[0].g * 255) << 8) ^ ((uint32_t)(v[0].b * 255) << 16);
      if (on && sig != last) { last = sig;
          printf("[BG] frame %u isp %08X tsp %08X tcw %08X skip %u colour %.2f,%.2f,%.2f  (%.0f,%.0f)-(%.0f,%.0f)\n",
                 g_frame_no, isp, tsp, tcw, skip, v[0].r, v[0].g, v[0].b, v[0].x, v[0].y, v[3].x, v[3].y); } }
    PVR2RenderVertex tri[6] = { v[0], v[1], v[2], v[1], v[3], v[2] };
    glBufferData(GL_ARRAY_BUFFER, sizeof tri, tri, GL_STREAM_DRAW);
    apply_state(&tri[0], PVR2_LIST_OPAQUE);
    glDepthFunc(GL_ALWAYS);
    glDepthMask(GL_FALSE);
    glDrawArrays(GL_TRIANGLES, 0, 6);
}

/* Translucent auto-sort. Unless ISP_FEED_CFG bit 0 asks for pre-sorted
 * mode, the PVR sorts translucent polygons by depth itself, per pixel, and
 * blends them back to front; games then submit them in any order. GL draws
 * in submission order, so they are sorted here per triangle, farthest first
 * (smallest 1/w), which is what the per-pixel sort gives wherever triangles
 * do not cross. The key is the triangle's 1/w on screen (below); the game's
 * big surfaces (the lake) come tessellated, so each piece sorts locally.
 * DCRECOMP_NO_TSORT=1 keeps submission order. */
static struct { float key; int idx; } *g_tsort;
static PVR2RenderVertex *g_tsorted;
static int g_tsort_cap;

static int tsort_cmp(const void *a, const void *b) {
    const float ka = ((const float *)a)[0], kb = ((const float *)b)[0];
    if (ka < kb) return -1;
    if (ka > kb) return 1;
    return ((const int *)a)[1] - ((const int *)b)[1];   /* stable */
}

static int trans_sort(const PVR2TriList *in, PVR2TriList *out) {
    static int off = -1; if (off < 0) off = getenv("DCRECOMP_NO_TSORT") ? 1 : 0;
    if (off || (dc_hw_peek_reg(0x005F8098) & 1)) return 0;
    int ntri = in->count / 3;
    if (ntri < 2) return 0;
    if (ntri > g_tsort_cap) {
        g_tsort_cap = ntri * 2;
        g_tsort = realloc(g_tsort, sizeof *g_tsort * (size_t)g_tsort_cap);
        g_tsorted = realloc(g_tsorted, sizeof *g_tsorted * 3 * (size_t)g_tsort_cap);
        if (!g_tsort || !g_tsorted) { g_tsort_cap = 0; return 0; }
    }
    /* The key is the triangle's 1/w where it is on screen. 1/w is linear in
     * screen space, so it is the triangle's plane evaluated at the middle of
     * the part of its bounding box inside the screen. The corner mean was
     * wrong for triangles that reach behind the camera: SBF's lake has
     * pieces with a corner at 1/w 3.3 hundreds of thousands of pixels off
     * screen, which sorted them in front of the HUD (1/w 0.1) although the
     * water on screen is at 0.001-0.01, so the fish-count icon was drawn
     * under the 55% water and looked faded. */
    const float xl = -(g_lw - 640.0f) / 2, xr = 640.0f + (g_lw - 640.0f) / 2;
    for (int t = 0; t < ntri; t++) {
        const PVR2RenderVertex *v = &in->vertices[t * 3];
        float k = (v[0].z + v[1].z + v[2].z) * (1.0f / 3.0f);
        double ax = v[1].x - v[0].x, ay = v[1].y - v[0].y, bx = v[2].x - v[0].x, by = v[2].y - v[0].y;
        double det = ax * by - ay * bx;
        float zmin = fminf(v[0].z, fminf(v[1].z, v[2].z)), zmax = fmaxf(v[0].z, fmaxf(v[1].z, v[2].z));
        if (fabs(det) > 1e-6 && zmax - zmin > 1e-9f) {
            float x0 = fminf(v[0].x, fminf(v[1].x, v[2].x)), x1 = fmaxf(v[0].x, fmaxf(v[1].x, v[2].x));
            float y0 = fminf(v[0].y, fminf(v[1].y, v[2].y)), y1 = fmaxf(v[0].y, fmaxf(v[1].y, v[2].y));
            if (x0 < xl) x0 = xl; if (x1 > xr) x1 = xr; if (y0 < 0) y0 = 0; if (y1 > 480) y1 = 480;
            if (x0 <= x1 && y0 <= y1) {
                double px = (x0 + x1) * 0.5 - v[0].x, py = (y0 + y1) * 0.5 - v[0].y;
                double az = v[1].z - v[0].z, bz = v[2].z - v[0].z;
                double s_ = (px * by - py * bx) / det, t_ = (ax * py - ay * px) / det;
                double z = v[0].z + s_ * az + t_ * bz;
                if (z < zmin) z = zmin; if (z > zmax) z = zmax;
                k = (float)z;
            }
        }
        g_tsort[t].key = k; g_tsort[t].idx = t;
    }
    qsort(g_tsort, (size_t)ntri, sizeof *g_tsort, tsort_cmp);
    for (int t = 0; t < ntri; t++)
        memcpy(&g_tsorted[t * 3], &in->vertices[g_tsort[t].idx * 3], sizeof(PVR2RenderVertex) * 3);
    *out = *in;
    out->vertices = g_tsorted;
    out->count = ntri * 3;
    return 1;
}

void pvr2_render_frame(void) {
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    glViewport(0, 0, g_width, g_height);
    glClearDepth(0.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    glUseProgram(g_shader);
    glUniform1f(g_u_depth_scale, 1.0f);
    glUniform2f(g_uniform_screen_size, g_lw, 480.0f);
    glUniform1f(g_u_xoff, (g_lw - 640.0f) / 2);
    glUniform1i(g_u_tex, 0);

    /* Fog: colours, density and the 128-entry table, from the PVR registers. */
    if (g_no_fog < 0) g_no_fog = getenv("DCRECOMP_NO_FOG") ? 1 : 0;
    {
        uint32_t tc = dc_hw_peek_reg(0x005F80B0), vc = dc_hw_peek_reg(0x005F80B4);
        uint32_t dn = dc_hw_peek_reg(0x005F80B8);
        glUniform3f(g_u_fog_tcol, ((tc >> 16) & 0xFF) / 255.0f, ((tc >> 8) & 0xFF) / 255.0f, (tc & 0xFF) / 255.0f);
        glUniform3f(g_u_fog_vcol, ((vc >> 16) & 0xFF) / 255.0f, ((vc >> 8) & 0xFF) / 255.0f, (vc & 0xFF) / 255.0f);
        glUniform1f(g_u_fog_density, (float)((dn >> 8) & 0xFF) / 128.0f * ldexpf(1.0f, (int8_t)(dn & 0xFF)));
        float tab[128], tlo[128];
        for (int i = 0; i < 128; i++) {
            uint32_t e = dc_hw_peek_reg(0x005F8200 + i * 4);
            tab[i] = (float)((e >> 8) & 0xFF) / 255.0f;
            tlo[i] = (float)(e & 0xFF) / 255.0f;
        }
        glUniform1fv(g_u_fog_table, 128, tab);
        glUniform1fv(g_u_fog_table_lo, 128, tlo);
        static int flog = 0; static uint32_t last_sig; uint32_t sig = tc ^ (vc << 7) ^ (dn << 13) ^ dc_hw_peek_reg(0x005F8280) ^ (dc_hw_peek_reg(0x005F8300) << 3); if (sig != last_sig) { last_sig = sig; flog = 0; }
        if (flog < 1 && getenv("DCRECOMP_FOGLOG")) { flog++;
            { for (int k = 0; k < 128; k += 8) printf("%08X ", dc_hw_peek_reg(0x005F8200 + k * 4)); printf("FOGTAB\n"); } printf("[FOG] col %06X vert %06X density %04X table[0,32,64,127] %02X %02X %02X %02X\n", tc & 0xFFFFFF, vc & 0xFFFFFF, dn & 0xFFFF,
                   (dc_hw_peek_reg(0x005F8200) >> 8) & 0xFF, (dc_hw_peek_reg(0x005F8280) >> 8) & 0xFF, (dc_hw_peek_reg(0x005F8300) >> 8) & 0xFF, (dc_hw_peek_reg(0x005F83FC) >> 8) & 0xFF); }
    }

    glBindVertexArray(g_vao);
    /* Bind our own buffer before uploading into it. A vertex array object
     * remembers which buffer each attribute came from, but GL_ARRAY_BUFFER
     * itself is global state - and the framebuffer present binds its own quad
     * buffer there. Without this, the geometry upload lands in that quad, the
     * draw reads attributes from a buffer that still holds twelve floats, and
     * the driver walks off the end of it. */
    glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
    if (!getenv("DCRECOMP_NO_BG")) draw_background();

    /* Draw lists in order: opaque → punch-through → translucent */
    int draw_order[] = {
        PVR2_LIST_OPAQUE,
        PVR2_LIST_PUNCHTHRU,
        PVR2_LIST_TRANS
    };

    { static int rlog = 0; static int empty = 0;
      int tot = 0;
      for (int i = 0; i < 3; i++) { const PVR2TriList *l = pvr2_ta_get_list(draw_order[i]); if (l) tot += l->count; }
      if (!tot) empty++;
      else if (rlog < 4) { rlog++;
          printf("[PVR2] render: %d triangle verts (after %d empty renders)\n", tot, empty); } }

    /* "PRESS START BUTTON" on screen? The title and attract screens draw it
     * as one 256x32 sprite (texture word prompt_tcw, from settings.ini;
     * Sega Bass Fishing's by default). The keyboard's confirm key then also
     * presses Start, since those screens only take Start. */
    { static long tcw = -2;
      if (tcw == -2) { const char *v = platform_setting("start_prompt_tcw"); tcw = v && *v ? (long)strtoul(v, NULL, 16) : 0x100A6C10L; }
      if (tcw > 0) for (int i = 0; i < 3; i++) {
          const PVR2TriList *l = pvr2_ta_get_list(draw_order[i]);
          if (!l) continue;
          for (int k = 0; k + 2 < l->count; k += 3) {
              const PVR2RenderVertex *v = &l->vertices[k];
              if (v->tcw != (uint32_t)tcw || !(v->pcw & 8)) continue;
              float w = (float)(fabs(l->vertices[k + 1].x - v->x) + fabs(l->vertices[k + 2].x - v->x));
              if (w > 200.0f) { g_prompt_frame = g_frame_no; break; }
          }
      } }

    /* DCRECOMP_LISTDUMP=frame: describe every run of that frame's lists. */
    { static int want = -2; if (want == -2) { const char *e = getenv("DCRECOMP_LISTDUMP"); want = e ? atoi(e) : -1; }
      /* DCRECOMP_LISTDUMP=flag: dump the frame after the file listdump.flag appears (and delete it) */
      int flagged = 0; { static int more; const char *e = getenv("DCRECOMP_LISTDUMP"); if (e && e[0] == 'f' && (g_frame_no % 15) == 0) { FILE *ff = fopen("listdump.flag", "rb"); if (ff) { fclose(ff); remove("listdump.flag"); more = 3; } }
        if (more > 0) { more--; flagged = 1; printf("[LIST] dump of frame %u\n", g_frame_no); } }
      if (flagged || (want >= 0 && (int)g_frame_no == want)) {
        for (int i = 0; i < 3; i++) {
          const PVR2TriList *l = pvr2_ta_get_list(draw_order[i]);
          printf("[LIST] list %d: %d verts\n", draw_order[i], l ? l->count : 0);
          if (!l) continue;
          int s = 0, runs = 0;
          while (s < l->count && runs < 400) {
            const PVR2RenderVertex *a = &l->vertices[s]; int e = s + 3;
            float zmin = a->z, zmax = a->z, xmin = a->x, xmax = a->x, ymin = a->y, ymax = a->y;
            while (e <= l->count) {
              for (int k = e - 3; k < e && k < l->count; k++) { const PVR2RenderVertex *v = &l->vertices[k];
                if (v->z < zmin) zmin = v->z; if (v->z > zmax) zmax = v->z;
                if (v->x < xmin) xmin = v->x; if (v->x > xmax) xmax = v->x;
                if (v->y < ymin) ymin = v->y; if (v->y > ymax) ymax = v->y; }
              if (e >= l->count) break;
              const PVR2RenderVertex *b = &l->vertices[e];
              if (b->pcw != a->pcw || b->tsp != a->tsp || b->tcw != a->tcw || b->isp != a->isp) break;
              e += 3; }
            printf("[LIST]  run %d: %d tris pcw=%08X isp=%08X tsp=%08X tcw=%08X z=[%g,%g] x=[%.0f,%.0f] y=[%.0f,%.0f] col=%.2f,%.2f,%.2f,%.2f\n",
                   runs, (e - s) / 3, a->pcw, a->isp, a->tsp, a->tcw, zmin, zmax, xmin, xmax, ymin, ymax, a->r, a->g, a->b, a->a);
            if (flagged && a->tcw == 0x400B8490 && draw_order[i] == PVR2_LIST_TRANS)
              for (int k = s; k < e && k < s + 24; k++) { const PVR2RenderVertex *q = &l->vertices[k];
                printf("[LIST]    v%d x=%.6g y=%.6g z=%.6g u=%.5g v=%.5g a=%.3f\n", k - s, q->x, q->y, q->z, q->u, q->v, q->a); }
            if (flagged && (a->pcw & 8)) { static uint8_t tb[1024 * 1024 * 4]; int tw = 0, th = 0;
              if (pvr2_tex_decode(a->tsp, a->tcw, tb, &tw, &th)) { char pth[128]; snprintf(pth, sizeof pth, "shots/ld_%08X_%08X_f%u.ppm", a->tcw, a->tsp, g_frame_no % 3);
                FILE *pf = fopen(pth, "wb"); if (pf) { fprintf(pf, "P6\n%d %d\n255\n", tw, th);
                  for (int k = 0; k < tw * th; k++) { int al = tb[k*4+3]; unsigned char px[3] = { (unsigned char)((tb[k*4] * al + 255 * (255 - al)) / 255), (unsigned char)((tb[k*4+1] * al) / 255), (unsigned char)((tb[k*4+2] * al + 255 * (255 - al)) / 255) }; fwrite(px, 1, 3, pf); }
                  fclose(pf); } } }
            s = e; runs++; }
        } } }

    for (int i = 0; i < 3; i++) {
        const PVR2TriList *list = pvr2_ta_get_list(draw_order[i]);
        if (!list || list->count == 0) continue;
        PVR2TriList sorted_list;
        if (draw_order[i] == PVR2_LIST_TRANS && trans_sort(list, &sorted_list)) list = &sorted_list;

        /* Upload vertex data */
        glBufferData(GL_ARRAY_BUFFER,
                     (GLsizeiptr)(list->count * sizeof(PVR2RenderVertex)),
                     list->vertices, GL_STREAM_DRAW);

        /* One draw per run of triangles sharing a polygon header. */
        int start = 0;
        while (start < list->count) {
            const PVR2RenderVertex *s = &list->vertices[start];
            int end = start + 3;
            while (end < list->count) {
                const PVR2RenderVertex *e = &list->vertices[end];
                if (e->pcw != s->pcw || e->tsp != s->tsp || e->tcw != s->tcw || e->isp != s->isp)
                    break;
                end += 3;
            }
            if (end > list->count) end = list->count;
            apply_state(s, draw_order[i]);
            { static long skip = -2; static int skl = -1; if (skip == -2) { const char *e = getenv("DCRECOMP_SKIPTCW"); skip = -1;
                if (e) { if (*e == 'O') { skl = PVR2_LIST_OPAQUE; e++; } else if (*e == 'T') { skl = PVR2_LIST_TRANS; e++; } skip = (long)strtoul(e, NULL, 16); } }
              if (skip < 0 || s->tcw != (uint32_t)skip || (skl >= 0 && skl != draw_order[i])) glDrawArrays(GL_TRIANGLES, start, end - start); }
            start = end;
        }
    }

    /* Reset state */
    glDisable(GL_CULL_FACE);
    glDepthMask(GL_TRUE);
    glDepthFunc(GL_GEQUAL);
    glDisable(GL_BLEND);
    rtt_capture();
    g_frame_no++;

    glBindVertexArray(0);
    glUseProgram(0);
}

/* The picture buffer keeps its size; the window is fitted at swap time. */
void pvr2_render_resize(int width, int height) { (void)width; (void)height; }

#else /* !HAS_OPENGL */

int pvr2_render_init(int w, int h) {
    (void)w; (void)h;
    printf("[PVR2] Renderer disabled (no OpenGL)\n");
    return 0;
}
void pvr2_render_destroy(void) {}
void pvr2_render_frame(void) {}
int pvr2_present_framebuffer(uint32_t a, uint32_t c, int w, int h) {
    (void)a; (void)c; (void)w; (void)h; return 0;
}
void pvr2_render_resize(int w, int h) { (void)w; (void)h; }
void pvr2_render_to_window(int dw, int dh) { (void)dw; (void)dh; }
int pvr2_screenshot(const char *path) { (void)path; return -1; } /* nothing drawn to read back */
int pvr2_start_prompt_shown(void) { return 0; }

#endif /* HAS_OPENGL */
