/* DEVIL MASTER'S NOTE:
   This file was modified by a clanker to create a Raspberry Pi port.
   If that goes against your beliefs in any way, feel free to do the open source thing and fork it. =:^) */

/*
 *  Virtuality SU2000 HLE — live renderer + SteamVR.
 *
 *  Own Win32 window + OpenGL context on its own thread, so it never touches DOSBox-X's
 *  video path. vpix_hle.cpp hands us meshes (parsed from MODELS\*.BIN as the game loads
 *  them) and, once per PIX_RenderSwap, a frame: camera + list of model instances.
 *
 *  With SteamVR running (VPIX_VR not 0) this thread also owns OpenVR: it waits on the
 *  compositor for poses (90 Hz), publishes headset + controller state for the HLE thread
 *  (which hands them to the game as InsideTrak records and joystick bits), renders each eye
 *  into its own FBO, submits both, and mirrors the left eye into the window.
 *
 *  PIX conventions (verified against the attract demo): world X right, Y forward, Z up.
 *  Matrices are stored as rows = local axes in world space:
 *      world = Rm^T (S * v) + Tm          camera = Rv (world - Tv)
 *
 *  Late head correction: the game builds its camera from the head pose we fed it (head_fed).
 *  Each eye is rendered as  R_eye = E * Hfed^T * Rcam,  T_eye = Tcam + Rcam^T Hfed (e - hfed)
 *  where E/e are the eye's current orientation/position, i.e. the game camera with the
 *  difference between "head now" and "head the game saw" applied in the body frame.
 *
 *  MallVR - Copyright (c) 2026 Gainesphere Studios (gainesphere.com).
 *  Part of a modified DOSBox-X, free software under the GNU GPL v2.
 */

#include "vpix_render.h"
#include "vpix_splash.h"
#include "vpix_net.h"       /* VPIX_Voice_Muted / SetMuted: the in-game menu's MIC line (vpix_menu.h) */

#ifdef _WIN32
 #include <windows.h>
 #include <GL/gl.h>
 #include "openvr.h"
 #pragma comment(lib, "opengl32.lib")
 #ifdef _WIN64
  #pragma comment(lib, "H:/Games/Virtuality/_work/openvr/lib/win64/openvr_api.lib")
 #else   // 32-bit build for 32-bit Windows (build.ps1 -Win32; DevilMaster 10-22: Win10 32-bit PC)
  #pragma comment(lib, "H:/Games/Virtuality/_work/openvr/lib/win32/openvr_api.lib")
 #endif
#else // added by Devil Master
 #include "vpix_compat.h"
 #include <SDL_opengl.h>
#endif

#ifdef _WIN32
 #define VPIX_OPENVR 1                                  /* SteamVR only on Windows; Linux builds use the desktop / side-by-side window */
 #define VPIX_GLPROC(n) wglGetProcAddress(n)
 typedef RECT VRect;
#else
 #define VPIX_GLPROC(n) ((void *)SDL_GL_GetProcAddress(n))
 struct VRect { long left, top, right, bottom; };
 static SDL_Window *g_win = NULL;                       /* the renderer's SDL window (Linux) */
 static bool g_rel = false;                             /* relative mouse mode is on */
#endif

#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string>
#include <string.h>
#include <math.h>
#include <mutex>
#include <functional>
#include <thread>
#include <atomic>
#include <map>
#include <memory>
#include <algorithm>
#include <set>
#include <vector>
#include "../libs/xBRZ/xbrz.h"   /* VPIX_BLIT_UPSCALE */

bool SU2000_Picture(std::vector<uint32_t> &px, unsigned &w, unsigned &h, unsigned &serial);   /* su2000.cpp (VPIX_REF reference view) */
namespace {

struct Poly {
    uint8_t n;
    uint32_t idx[16];
    uint32_t flags;          /* raw PIX polygon flags (type in top byte) */
    uint32_t vcol[16];       /* Gouraud: per-vertex 0x20RRGGBB */
    float nx, ny, nz;        /* face normal (model space) */
    float vn[4][3];          /* Gouraud: per-vertex normal (model space; n <= 4) - the card lights each corner */
    uint32_t sel;            /* 3rd polygon word: select bits (Zone SCOREPOW.BIN: 0x1 'K', 0x2 '1', 0x4 '5', 0x8 '10', 0x10 'x', 0x20/40/80 '2/3/5') */
    int layer;               /* 0 = base, 1.. = coplanar decal drawn on top (VPIX_DECAL_STACK: decal on a decal = 2, ...) */
    uint32_t tex;            /* SU3000: texture handle (textures map) drawn with uv[] instead of the SU2000 texture slots; 0 = none */
    float uv[16][2];
};
struct Mesh { std::vector<float> v; std::vector<Poly> p; int layers = 2; bool hires = false; bool stars = false; unsigned dl = 0;   /* hires: VPIX_Render_AddMeshHires, drawn from a GL list */
               std::vector<uint32_t> oct[8]; float bmin[3] = {0, 0, 0}, bmax[3] = {0, 0, 0}; };   /* + model-space bounds */   /* type 0x1000x: each octant's presorted list (indices into p, the card's painting order) */

/* Per-game decal settings (games.ps1 DecalStack / DecalGap / DecalBias; defaults = the old behaviour):
   VPIX_DECAL_GAP   plane distance (units) under which a polygon lies ON another (default 0.5)
   VPIX_DECAL_STACK 1 = layers in the card's drawing order: it drew each presorted polygon list in order, so of
                    two overlapping polygons on one plane the later one is on top; a decal on a decal gets the
                    next layer (Boxing: canvas > white disc > logo letters; DN2 PLAT50: chequer tiles > corner
                    circles). The old rule (0) puts every smaller polygon of a plane on one decal layer, so
                    overlapping decals z-fought with each other.
   VPIX_DECAL_BIAS  > 0: each decal layer is drawn this fraction of its distance nearer the eye (projection
                    depth scaled by 1 + bias * layer; 2e-5 = 0.8 units at 40000, 0.02 at 1000) instead of the
                    old fixed polygon offset, which in a float depth buffer depends on each polygon's own
                    nearest depth and so did not order decal layers reliably. */
static float decal_gap() { static const float g = getenv("VPIX_DECAL_GAP") && atof(getenv("VPIX_DECAL_GAP")) > 0 ? (float)atof(getenv("VPIX_DECAL_GAP")) : 0.5f; return g; }
static bool decal_stack() { static const bool s = getenv("VPIX_DECAL_STACK") && atoi(getenv("VPIX_DECAL_STACK")); return s; }
static float decal_bias() { static const float b = getenv("VPIX_DECAL_BIAS") && atof(getenv("VPIX_DECAL_BIAS")) > 0 ? (float)atof(getenv("VPIX_DECAL_BIAS")) : 0.f; return b; }

static inline uint32_t be32(const uint8_t *b) { return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3]; }
static inline float bef(const uint8_t *b) { uint32_t u = be32(b); float f; memcpy(&f, &u, 4); return f; }

/* MODELS\*.BIN: "BIN 0200", u32 12, blocks [u32 len][u32 type][data]. Type 9 = one sub-model,
   0x10009 = 8 presorted sub-models (we take the first). Sub: u32 off_vert, off_norm, off_poly,
   off_bbox, size; each list's u32 count sits just before its data. */
/* Block type 0x2000D (GUN, SFL, MISS, GHOST, DAC's starfield): geometry header like type 9
   [off_vert, off_norm, -, off_bbox, size]; then a table tagged 00 02 00 0D (textured models keep
   an extra table before it) with 8 octant offsets; each octant list = tag + 4 offsets
   (vertex indices, normal indices, polygons, end). Polygons, 16-bit fields: u16 count, then
   u16 n, u32 flags, u32 0, u16 idx[n] (Gouraud: u16 idx, u32 colour, u16 normal per vertex).
   Face normals are computed from the vertices. */
/* dev: VPIX_POLYDBG=<handle> - per frame, that model's polygons back-face culled vs drawn and their light range (render log every 120 frames) */
static bool dbg_poly(uint32_t h) { static const long d = getenv("VPIX_POLYDBG") ? atol(getenv("VPIX_POLYDBG")) : -1; return d >= 0 && (uint32_t)d == h; }
static unsigned dbg_cnt[2]; static float dbg_lam[2] = {9.f, -9.f}, dbg_eye[3]; static unsigned dbg_slot; static int dbg_prio;
static inline uint16_t be16(const uint8_t *b) { return (uint16_t)((b[0] << 8) | b[1]); }
static Mesh *parse_d(const uint8_t *b, size_t bsz) {
    if (bsz < 24) return NULL;
    uint32_t ov = be32(b), size = be32(b + 16);
    if (ov < 4 || ov > bsz || size > bsz) return NULL;
    uint32_t nv = be32(b + ov - 4);
    if (ov + 12ull * nv > bsz) return NULL;
    size_t tab = size;
    while (tab + 40 <= bsz && !(b[tab] == 0 && b[tab + 1] == 2 && b[tab + 2] == 0 && b[tab + 3] == 0x0D)) tab += 4;
    if (tab + 40 > bsz) return NULL;
    /* all 8 octant lists (the card paints the one for the view; VPIX_CARD_ORDER), merged into one polygon set like parse_bin */
    Mesh *m = new Mesh();
    for (uint32_t i = 0; i < nv * 3; i++) m->v.push_back(bef(b + ov + 4 * i));
    std::map<std::vector<int32_t>, uint32_t> seen;
    bool any = false;
    for (int k = 0; k < 8; k++) {
        uint32_t o = be32(b + tab + 4 + 4 * k);
        size_t L = tab + o;
        if (!o || L + 20 > bsz) continue;
        size_t q = L + be32(b + L + 12), end = L + be32(b + L + 16);
        if (end > bsz || q + 2 > end) continue;
        uint32_t np = be16(b + q); q += 2;
        for (uint32_t i = 0; i < np && q + 10 <= end; i++) {
            Poly pl; memset(&pl, 0, sizeof(pl));
            uint32_t n = be16(b + q); pl.flags = be32(b + q + 2); q += 10;
            if (n < 3 || n > 16) { if (any) break; delete m; return NULL; }
            pl.n = (uint8_t)n;
            uint32_t top = pl.flags >> 24;
            bool gouraud = (top == 0x40 || top == 0x48);
            /* textured + smooth-shaded (Olin Shotgun's BOTTLE.BIN labels 0x7A): u16 vertex, u16 normal per corner. Read as one word,
               the list went out of step at the first label and the rest of the bottle was lost (Bobby 10-25: bottles missing) */
            bool tex_smooth = (top & 0xE2) == 0x62;
            for (uint32_t kk = 0; kk < n; kk++) {
                if (gouraud) { pl.idx[kk] = be16(b + q); pl.vcol[kk] = be32(b + q + 2); q += 8; }
                else if (tex_smooth) { pl.idx[kk] = be16(b + q); q += 4; }
                else { pl.idx[kk] = be16(b + q); q += 2; }
                if (pl.idx[kk] >= nv) pl.idx[kk] = 0;
            }
            /* face normal from the corners, NEGATED: the card's front side is where the corner cross product points away
               from the eye (same test as VPIX_ONE_SIDED); the old sign made the card back-face rule remove Ghost Train's ground */
            const float *v0 = &m->v[3 * pl.idx[0]], *v1 = &m->v[3 * pl.idx[1]], *v2 = &m->v[3 * pl.idx[2]];
            float ux = v1[0] - v0[0], uy = v1[1] - v0[1], uz = v1[2] - v0[2], wx = v2[0] - v0[0], wy = v2[1] - v0[1], wz = v2[2] - v0[2];
            float nx = uy * wz - uz * wy, ny = uz * wx - ux * wz, nz = ux * wy - uy * wx, l = sqrtf(nx * nx + ny * ny + nz * nz);
            static const float dsign = getenv("VPIX_D_NORMAL_SIGN") ? (float)atof(getenv("VPIX_D_NORMAL_SIGN")) : -1.f;   /* dev */
            if (l > 0) { pl.nx = dsign * nx / l; pl.ny = dsign * ny / l; pl.nz = dsign * nz / l; }
            std::vector<int32_t> key(pl.idx, pl.idx + n); std::sort(key.begin(), key.end());
            key.push_back((int32_t)pl.flags); key.push_back((int32_t)lroundf(pl.nx * 8)); key.push_back((int32_t)lroundf(pl.ny * 8)); key.push_back((int32_t)lroundf(pl.nz * 8));
            auto ins = seen.emplace(key, (uint32_t)m->p.size());
            m->oct[k].push_back(ins.first->second);
            if (ins.second) {
                for (uint32_t kk = 0; kk < n; kk++) for (int c = 0; c < 3; c++) {
                    const float vv = m->v[3 * pl.idx[kk] + c];
                    if (m->p.empty() && kk == 0) m->bmin[c] = m->bmax[c] = vv;
                    if (vv < m->bmin[c]) m->bmin[c] = vv; if (vv > m->bmax[c]) m->bmax[c] = vv; }
                m->p.push_back(pl);
            }
            any = true;
        }
    }
    if (!any) { delete m; return NULL; }
    return m;
}

/* VPIX_DECAL_STACK: polygon i lies on an earlier polygon j when both face the same way (geometric normals),
   every corner of each is within gap of the other's plane, and their outlines really overlap (convex clip
   in the plane, not just touching edges); i then gets layer(j) + 1. */
static void stack_decals(Mesh *m, float gap) {
    size_t N = m->p.size();
    std::vector<float> nrm(3 * N), d(N), area(N), bb(6 * N);
    for (size_t i = 0; i < N; i++) {
        const Poly &a = m->p[i];
        float n[3] = {0, 0, 0};                                  /* Newell normal: also fine for slightly bent quads */
        for (int k = 0; k < a.n; k++) {
            const float *p = &m->v[3 * a.idx[k]], *q = &m->v[3 * a.idx[(k + 1) % a.n]];
            n[0] += (p[1] - q[1]) * (p[2] + q[2]); n[1] += (p[2] - q[2]) * (p[0] + q[0]); n[2] += (p[0] - q[0]) * (p[1] + q[1]);
        }
        float l = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        area[i] = 0.5f * l;
        for (int c = 0; c < 3; c++) nrm[3 * i + c] = l > 0 ? n[c] / l : 0;
        const float *v0 = &m->v[3 * a.idx[0]];
        d[i] = nrm[3 * i] * v0[0] + nrm[3 * i + 1] * v0[1] + nrm[3 * i + 2] * v0[2];
        for (int c = 0; c < 3; c++) { bb[6 * i + c] = 1e30f; bb[6 * i + 3 + c] = -1e30f; }
        for (int k = 0; k < a.n; k++)
            for (int c = 0; c < 3; c++) { float x = m->v[3 * a.idx[k] + c]; bb[6 * i + c] = (std::min)(bb[6 * i + c], x); bb[6 * i + 3 + c] = (std::max)(bb[6 * i + 3 + c], x); }
    }
    auto off_plane = [&](size_t i, size_t j) {               /* farthest corner of j from i's plane */
        float g = 0; const float *n = &nrm[3 * i];
        for (int k = 0; k < m->p[j].n; k++) { const float *v = &m->v[3 * m->p[j].idx[k]]; g = (std::max)(g, fabsf(n[0] * v[0] + n[1] * v[1] + n[2] * v[2] - d[i])); }
        return g;
    };
    int maxl = 0;
    for (size_t i = 0; i < N; i++) {
        Poly &a = m->p[i];
        if (area[i] <= 0) continue;
        const float *ni = &nrm[3 * i];
        int ax = fabsf(ni[0]) > fabsf(ni[1]) ? (fabsf(ni[0]) > fabsf(ni[2]) ? 0 : 2) : (fabsf(ni[1]) > fabsf(ni[2]) ? 1 : 2);
        int u = ax == 0 ? 1 : 0, w = ax == 2 ? 1 : 2;           /* in-plane axes */
        for (size_t j = 0; j < i; j++) {
            if (area[j] <= 0 || m->p[j].layer + 1 <= a.layer) continue;
            const float *nj = &nrm[3 * j];
            if (ni[0] * nj[0] + ni[1] * nj[1] + ni[2] * nj[2] < 0.999f) continue;
            bool sep = false;
            for (int c = 0; c < 3; c++) if (bb[6 * i + c] > bb[6 * j + 3 + c] + gap || bb[6 * j + c] > bb[6 * i + 3 + c] + gap) sep = true;
            if (sep || off_plane(i, j) >= gap || off_plane(j, i) >= gap) continue;
            /* clip i's outline by j's (both convex), in the plane */
            std::vector<float> P, Q;
            for (int k = 0; k < a.n; k++) { const float *v = &m->v[3 * a.idx[k]]; P.push_back(v[u]); P.push_back(v[w]); }
            const Poly &b = m->p[j];
            std::vector<float> B;
            for (int k = 0; k < b.n; k++) { const float *v = &m->v[3 * b.idx[k]]; B.push_back(v[u]); B.push_back(v[w]); }
            float sb = 0; int nb = b.n;
            for (int k = 0; k < nb; k++) sb += B[2 * k] * B[2 * ((k + 1) % nb) + 1] - B[2 * ((k + 1) % nb)] * B[2 * k + 1];
            for (int k = 0; k < nb && P.size() >= 6; k++) {
                int k0 = sb >= 0 ? k : nb - 1 - k, k1 = sb >= 0 ? (k + 1) % nb : (2 * nb - 2 - k) % nb;   /* walk j counter-clockwise */
                float ex = B[2 * k1] - B[2 * k0], ey = B[2 * k1 + 1] - B[2 * k0 + 1];
                Q.clear();
                size_t np = P.size() / 2;
                for (size_t e = 0; e < np; e++) {
                    float px = P[2 * e], py = P[2 * e + 1], qx = P[2 * ((e + 1) % np)], qy = P[2 * ((e + 1) % np) + 1];
                    float sp = ex * (py - B[2 * k0 + 1]) - ey * (px - B[2 * k0]), sq = ex * (qy - B[2 * k0 + 1]) - ey * (qx - B[2 * k0]);
                    if (sp >= 0) { Q.push_back(px); Q.push_back(py); }
                    if ((sp >= 0) != (sq >= 0)) { float t = sp / (sp - sq); Q.push_back(px + t * (qx - px)); Q.push_back(py + t * (qy - py)); }
                }
                P.swap(Q);
            }
            float ia = 0; size_t np = P.size() / 2;
            for (size_t e = 0; e < np; e++) ia += P[2 * e] * P[2 * ((e + 1) % np) + 1] - P[2 * ((e + 1) % np)] * P[2 * e + 1];
            ia = fabsf(ia) * 0.5f / (std::max)(fabsf(ni[ax]), 0.05f);   /* projected -> true area */
            if (np >= 3 && ia > 0.5f && ia > 1e-3f * (std::min)(area[i], area[j])) a.layer = (std::min)(m->p[j].layer + 1, 63);   /* 63: Zone's 10K bonus box stacks 27 strokes + a black cut (15 squashed them) */
        }
        maxl = (std::max)(maxl, a.layer);
    }
    m->layers = maxl + 1;
}

static Mesh *parse_bin(const uint8_t *d, size_t len) {
    if (len < 20 || (memcmp(d, "BIN 0200", 8) != 0 && memcmp(d, "BIN 0300", 8) != 0)) return NULL;   /* 0300 (PAC): extra type-0xB header block */
    size_t p = 12;
    while (p + 8 <= len) {
        uint32_t blen = be32(d + p), type = be32(d + p + 4);
        const uint8_t *blob = d + p + 8; size_t bsz = blen >= 4 ? blen - 4 : 0;
        p += 4 + blen;
        if (p > len) continue;
        Mesh *m = NULL;
        if (type == 0x2000D) m = parse_d(blob, bsz);
        if (type == 0x2000D) { if (!m) return NULL; }
        else {
        uint32_t bt = type & 0xFFFF;                     /* 9 and 8: 5-word sub-header, 6 and 7: 4 words (no bbox); */
        if (type == 0xA) {                               /* points, no polygons (MISS models\space\starf.bin, 2000 stars): the loader refused it, so no stars */
            uint32_t ov = bsz >= 4 ? be32(blob) : 0, nv = ov >= 4 && ov <= bsz ? be32(blob + ov - 4) : 0;
            if (!nv || ov + 12ull * nv > bsz) return NULL;
            m = new Mesh(); m->stars = true;
            for (uint32_t i = 0; i < nv * 3; i++) m->v.push_back(bef(blob + ov + 4 * i));
            return m;
        }
        if (bt < 6 || bt > 9) continue;                  /* we only use the first three offsets either way           */
        /* type 0x1000x: 8 sub-models, one per view octant, each holding only the polygons that face
           that way (the card's back-face removal), each with its own vertex list. We draw with the
           depth buffer instead, so merge all 8, dropping polygons already seen (same corner points). */
        int nsub = (type >> 16) == 1 ? 8 : 1;
        m = new Mesh();
        std::map<std::vector<int32_t>, uint32_t> seen;   /* polygon key -> index in m->p */
        /* VPIX_SUB_LARGEST_FIRST (games.ps1 SubLargestFirst, Zone): merge the sub-model with the most polygons first. Its list is a
           whole painter's order (board before letters); a small octant list first put 4 of the SEWER sign's letter strokes ahead of
           the board, and the decal stacking then drew the board over them (Bobby 10-24: E, W, R missing strokes) */
        static const bool largest_first = getenv("VPIX_SUB_LARGEST_FIRST") && atoi(getenv("VPIX_SUB_LARGEST_FIRST"));
        int order[8] = {0, 1, 2, 3, 4, 5, 6, 7};
        if (largest_first && nsub == 8) {
            uint32_t np8[8] = {0};
            for (int k = 0; k < 8; k++) { uint32_t so = be32(blob + 4 * k);
                if (so + 12 <= bsz) { uint32_t opk = be32(blob + so + 8); if (opk >= 4 && so + opk <= bsz) np8[k] = be32(blob + so + opk - 4); } }
            std::stable_sort(order, order + 8, [&](int x, int y) { return np8[x] > np8[y]; });
        }
        for (int oi = 0; oi < nsub; oi++) {
        const int sub = order[oi];
        uint32_t so = (type >> 16) == 1 ? be32(blob + 4 * sub) : 0;
        if (so >= bsz) continue;
        const uint8_t *s = blob + so;
        size_t room = bsz - so;
        uint32_t ov = be32(s), on = be32(s + 4), op = be32(s + 8);
        if (ov < 4 || on < 4 || op < 4 || op > room) { if (oi) continue; delete m; return NULL; }
        uint32_t nv = be32(s + ov - 4), base = (uint32_t)(m->v.size() / 3);
        if (ov + 12ull * nv > room) continue;
        for (uint32_t i = 0; i < nv * 3; i++) m->v.push_back(bef(s + ov + 4 * i));
        uint32_t nn = be32(s + on - 4);
        uint32_t np = be32(s + op - 4);
        size_t q = op;
        for (uint32_t i = 0; i < np && q + 12 <= room; i++) {
            Poly pl; memset(&pl, 0, sizeof(pl));
            uint32_t n = be32(s + q); pl.flags = be32(s + q + 4); pl.sel = be32(s + q + 8);
            if (n < 3 || n > 4) { if (oi) break; delete m; return NULL; }
            pl.n = (uint8_t)n;
            uint32_t top = pl.flags >> 24;
            bool gouraud = (top == 0x40 || top == 0x48);
            /* 0x62 (PEARL models\temple\pillar.bin): textured + smooth-shaded, per vertex (index, normal index) */
            bool tex_smooth = (top == 0x62 || top == 0x6A);
            for (uint32_t k = 0; k < n; k++) {
                if (gouraud) { pl.idx[k] = be32(s + q + 12 + 12 * k); pl.vcol[k] = be32(s + q + 16 + 12 * k);
                    uint32_t ni = be32(s + q + 20 + 12 * k);
                    if (k < 4 && ni < nn && on + 12ull * (ni + 1) <= room) for (int c = 0; c < 3; c++) pl.vn[k][c] = bef(s + on + 12 * ni + 4 * c); }
                else if (tex_smooth) pl.idx[k] = be32(s + q + 12 + 8 * k);
                else pl.idx[k] = be32(s + q + 12 + 4 * k);
                if (pl.idx[k] >= nv) pl.idx[k] = 0;
                pl.idx[k] += base;
            }
            q += 12 + (gouraud ? 12 : tex_smooth ? 8 : 4) * n;
            if (i < nn) { pl.nx = bef(s + on + 12 * i); pl.ny = bef(s + on + 12 * i + 4); pl.nz = bef(s + on + 12 * i + 8); }
            /* key: sorted corner coordinates (rounded) + flags */
            std::vector<int32_t> key;
            std::vector<std::vector<int32_t>> cs;
            for (uint32_t k = 0; k < n; k++) {
                const float *v = &m->v[3 * pl.idx[k]];
                cs.push_back({(int32_t)lroundf(v[0] * 8), (int32_t)lroundf(v[1] * 8), (int32_t)lroundf(v[2] * 8)});
            }
            std::sort(cs.begin(), cs.end());
            for (auto &c : cs) key.insert(key.end(), c.begin(), c.end());
            key.push_back((int32_t)pl.flags);
            /* + normal direction: a two-faced panel (DAC pterodactyl wings: the same corners twice, normals opposite) keeps both
               faces; merged, the card's back-face removal hid the wing from one side (Bobby 10-25) */
            key.push_back((int32_t)lroundf(pl.nx * 8)); key.push_back((int32_t)lroundf(pl.ny * 8)); key.push_back((int32_t)lroundf(pl.nz * 8));
            for (uint32_t k = 0; k < n; k++) for (int c = 0; c < 3; c++) {   /* bounds (card-order list choice) */
                const float vv = m->v[3 * pl.idx[k] + c];
                if (m->p.empty() && k == 0) m->bmin[c] = m->bmax[c] = vv;
                if (vv < m->bmin[c]) m->bmin[c] = vv; if (vv > m->bmax[c]) m->bmax[c] = vv; }
            auto ins = seen.emplace(key, (uint32_t)m->p.size());
            if (nsub == 8) m->oct[sub].push_back(ins.first->second);
            if (!ins.second) continue;
            m->p.push_back(pl);
        }
        }
        }
        /* coplanar decals (chequer squares on a platform): biggest polygon on a plane is the
           base, the rest are drawn with a depth offset so they never z-fight with it */
        std::vector<float> area(m->p.size()), dist(m->p.size());
        for (size_t i = 0; i < m->p.size(); i++) {
            Poly &a = m->p[i]; const float *v0 = &m->v[3 * a.idx[0]];
            float ar = 0;
            for (int k = 1; k + 1 < a.n; k++) {
                const float *v1 = &m->v[3 * a.idx[k]], *v2 = &m->v[3 * a.idx[k + 1]];
                float ux = v1[0] - v0[0], uy = v1[1] - v0[1], uz = v1[2] - v0[2], wx = v2[0] - v0[0], wy = v2[1] - v0[1], wz = v2[2] - v0[2];
                float cx = uy * wz - uz * wy, cy = uz * wx - ux * wz, cz = ux * wy - uy * wx;
                ar += 0.5f * sqrtf(cx * cx + cy * cy + cz * cz);
            }
            area[i] = ar; dist[i] = a.nx * v0[0] + a.ny * v0[1] + a.nz * v0[2];
        }
        if (decal_stack()) { stack_decals(m, decal_gap()); return m; }
        for (size_t i = 0; i < m->p.size(); i++)
            for (size_t j = 0; j < m->p.size(); j++) {
                if (i == j || area[j] <= area[i]) continue;
                Poly &a = m->p[i], &b = m->p[j];
                if (a.nx * b.nx + a.ny * b.ny + a.nz * b.nz > 0.999f && fabsf(dist[i] - dist[j]) < decal_gap()) { a.layer = 1; break; }
            }
        return m;
    }
    return NULL;
}

/* .TEX: "TEX 0103", u32 12, block [u32 len][u32 type][u32 -1][w][h][0x14][..][..][..], then texels.
   w/h are either log2 (<16) or the size itself. Texels: 16-bit big-endian 0x0RGB (4:4:4), or
   32-bit 0x00RRGGBB when the block holds 4 bytes per texel. Row 0 = v 0. */
struct Tex { int w = 0, h = 0; std::vector<uint32_t> rgba; unsigned gl = 0; bool b16 = false, mono = false, clear0 = false, dirty = false;
             std::vector<uint16_t> raw; std::map<int, unsigned> keyed;
             bool cut = false, soft = false; };   /* SU3000 textures: some texels see-through (alpha 0) -> alpha test */   /* bitmaps: raw 0BGR + GL texture per colour key;
                                                                               textures: GL texture per mask colour */
struct TexSlot { uint32_t handle = 0, flags = 0, tflags = 0, mask = 0; float o[3] = {0, 0, 0}, su = 0, sv = 0; bool set = false; };
static Tex *parse_tex(const uint8_t *d, size_t len) {
    if (len < 48 || memcmp(d, "TEX 01", 6) != 0) return NULL;   /* 0101 (BOX) and 0103 share the layout */
    uint32_t a = be32(d + 24), b = be32(d + 28);
    int w = a < 16 ? 1 << a : (int)a, h = b < 16 ? 1 << b : (int)b;
    /* PEARL JAPAN PILLAR.TEX and FLOOR.TEX: 64 x 64 16-bit texels under a 32 x 32 header. Read as 32-bit they came out magenta (the only two files with this size) */
    if (a < 16 && b < 16 && len - 48 == (size_t)w * h * 8) { w *= 2; h *= 2; }
    if (w <= 0 || h <= 0 || w > 1024 || h > 1024) return NULL;
    size_t n = (size_t)w * h, avail = len - 48;
    Tex *t = new Tex(); t->w = w; t->h = h; t->rgba.resize(n);
    const uint8_t *px = d + 48;
    if (avail >= n * 4) {                     /* 00 BB GG RR -> GL RGBA bytes */
        for (size_t i = 0; i < n; i++) t->rgba[i] = 0xFF000000u | ((uint32_t)px[4 * i + 1] << 16) | ((uint32_t)px[4 * i + 2] << 8) | px[4 * i + 3];
    } else if (avail >= n * 2) {
        t->b16 = true;
        for (size_t i = 0; i < n; i++) {
            uint32_t v = ((uint32_t)px[2 * i] << 8) | px[2 * i + 1];
            uint32_t bl = (v >> 8) & 15, g = (v >> 4) & 15, r = v & 15;
            t->rgba[i] = 0xFF000000u | (bl * 17u << 16) | (g * 17u << 8) | (r * 17u);   /* nibbles are 0BGR; GL wants R in the low byte */
        }
    } else { delete t; return NULL; }
    return t;
}

/* .VST = TGA type 2, 16 bpp, pixels big-endian 0x0BGR (like .TEX), rows bottom-up unless
   descriptor bit 5. Black is the transparent key for overlays. */
static Tex *parse_vst(const uint8_t *d, size_t len) {
    if (len < 18 || d[2] != 2 || (d[16] != 16 && d[16] != 1 && d[16] != 32 && d[16] != 4)) return NULL;
    int w = d[12] | (d[13] << 8), h = d[14] | (d[15] << 8);
    size_t off = 18 + d[0] + (d[1] ? (size_t)(d[5] | (d[6] << 8)) * ((d[7] + 7) / 8) : 0);
    /* Shoot For Loot's redarrow.16b (the compass, 256 x 128 x 16 bit) says 11 bytes of image ID follow the header, but the file
       is exactly 18 + 65536 bytes: the pixels start at 18. When the ID block doesn't fit, it isn't there (it failed to load). */
    if (d[16] == 16 && !d[1] && off + (size_t)w * h * 2 > len && 18 + (size_t)w * h * 2 <= len) off = 18;
    bool top = (d[17] & 0x20) != 0;
    if (d[16] == 1) {                                    /* 1 bpp glyphs (PEARL digits): rows padded to bytes, MSB first */
        size_t stride = ((size_t)w + 7) / 8;
        if (w <= 0 || h <= 0 || off + stride * h > len) return NULL;
        Tex *t = new Tex(); t->w = w; t->h = h; t->raw.resize((size_t)w * h); t->mono = true;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                int row = top ? y : h - 1 - y;           /* 1 bpp files are top-down whatever the descriptor says */
                t->raw[(size_t)row * w + x] = (d[off + stride * y + x / 8] >> (7 - x % 8)) & 1 ? 0xFFF : 0;
            }
        return t;
    }
    if (d[16] == 4) {                                    /* 2 bits per pixel, 4 shades (PEARL's pearl-counter strips newblits\egg1-16.vst: 28 px wide, up to 16 pearls
                                                            stacked): rows padded to bytes, MSB first, top-down like the 1 bpp files. 0 = clear, 1-3 = grey to white */
        size_t stride = ((size_t)w + 3) / 4;
        if (w <= 0 || h <= 0 || off + stride * h > len) return NULL;
        Tex *t = new Tex(); t->w = w; t->h = h; t->raw.resize((size_t)w * h); t->mono = true; t->clear0 = true;   /* shade 0 is see-through */
        static const uint16_t shade[4] = {0x000, 0x888, 0xCCC, 0xFFF};
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                t->raw[(size_t)(h - 1 - y) * w + x] = shade[(d[off + stride * y + x / 4] >> (6 - 2 * (x % 4))) & 3];   /* raw row 0 = bottom */
        return t;
    }
    if (d[16] == 32) {                                   /* 32 bpp (ZONE): standard TGA B,G,R,A -> 12-bit 0BGR */
        if (w <= 0 || h <= 0 || off + (size_t)w * h * 4 > len) return NULL;
        Tex *t = new Tex(); t->w = w; t->h = h; t->raw.resize((size_t)w * h); t->mono = true;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                const uint8_t *q = d + off + 4 * ((size_t)y * w + x);
                int row = top ? h - 1 - y : y;
                t->raw[(size_t)row * w + x] = (uint16_t)(((q[0] >> 4) << 8) | ((q[1] >> 4) << 4) | (q[2] >> 4));
            }
        return t;
    }
    if (w <= 0 || h <= 0 || off + (size_t)w * h * 2 > len) return NULL;
    Tex *t = new Tex(); t->w = w; t->h = h; t->raw.resize((size_t)w * h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const uint8_t *q = d + off + 2 * ((size_t)y * w + x);
            int row = top ? h - 1 - y : y;                     /* store bottom-up: row 0 = bottom */
            t->raw[(size_t)row * w + x] = (uint16_t)((((uint32_t)q[0] << 8) | q[1]) & 0xFFF);
        }
    return t;
}

/* GL texture of a bitmap with one colour keyed out (key -1 = fully opaque) */
static unsigned bitmap_gl(Tex *t, int key) {
    auto it = t->keyed.find(key);
    if (it != t->keyed.end()) return it->second;
    std::vector<uint32_t> px(t->raw.size());
    if (t->raw.empty()) px = t->rgba;                    /* SU3000 bitmaps: RGBA with the texture's own alpha, no colour key */
    for (size_t i = 0; i < t->raw.size(); i++) {
        uint32_t v = t->raw[i], bl = (v >> 8) & 15, g = (v >> 4) & 15, r = v & 15;
        px[i] = ((int)v == key || (t->clear0 && v == 0) ? 0u : 0xFF000000u) | (bl * 17u << 16) | (g * 17u << 8) | (r * 17u);
    }
    /* VPIX_KEY_FRINGE=n (Olin Shotgun): texels next to a keyed one whose colour is within n steps (4-bit) of the key in every channel are
       keyed too. Olin's stopwatch art is antialiased against its blue key: the near-blue edge texels drew a blue ring round the clock
       (Bobby 10-27 'blue around clock') */
    static const int fringe = getenv("VPIX_KEY_FRINGE") ? atoi(getenv("VPIX_KEY_FRINGE")) : 0;
    if (fringe > 0 && key >= 0 && !t->raw.empty()) {
        const int kb = (key >> 8) & 15, kg = (key >> 4) & 15, kr = key & 15;
        std::vector<uint32_t> o = px;
        for (int y = 0; y < t->h; y++) for (int x = 0; x < t->w; x++) {
            size_t i = (size_t)y * t->w + x; if (!(px[i] >> 24)) continue;
            uint32_t v = t->raw[i]; int b = (v >> 8) & 15, g = (v >> 4) & 15, r = v & 15;
            if (abs(b - kb) > fringe || abs(g - kg) > fringe || abs(r - kr) > fringe) continue;
            bool edge = false;
            for (int dy = -1; dy <= 1 && !edge; dy++) for (int dx = -1; dx <= 1 && !edge; dx++) {
                int xx = x + dx, yy = y + dy;
                if (xx >= 0 && yy >= 0 && xx < t->w && yy < t->h && !(px[(size_t)yy * t->w + xx] >> 24)) edge = true;
            }
            if (edge) o[i] &= 0x00FFFFFFu;
        }
        px.swap(o);
    }
    /* VPIX_BLIT_UPSCALE=n (games.ps1 BlitUpscale, 2-6): the screen bitmaps (FOCUS VISETTE picture, HUD text) are native
       352x288 art shown across the whole view; xBRZ (DOSBox-X's own pixel-art scaler, src/libs/xBRZ) scales them n times
       with smooth edges, keyed pixels as alpha, then drawn with linear filtering (Bobby 10-17 'can the text be sharper') */
    static const int up = getenv("VPIX_BLIT_UPSCALE") ? (std::max)(0, (std::min)(6, atoi(getenv("VPIX_BLIT_UPSCALE")))) : 0;
    int n = up >= 2 && t->w * up <= 4096 && t->h * up <= 4096 ? up : 1;
    if (n > 1) {
        auto swap_rb = [](uint32_t c) { return (c & 0xFF00FF00u) | ((c & 0xFF) << 16) | ((c >> 16) & 0xFF); };   /* GL RGBA bytes <-> xBRZ ARGB */
        std::vector<uint32_t> src(px.size()), big((size_t)t->w * n * t->h * n);
        for (size_t i = 0; i < px.size(); i++) src[i] = swap_rb(px[i]);
        xbrz::scale((size_t)n, src.data(), big.data(), t->w, t->h, xbrz::ColorFormat::ARGB);
        for (auto &c : big) c = swap_rb(c);
        px.swap(big);
    }
    GLuint id; glGenTextures(1, &id); glBindTexture(GL_TEXTURE_2D, id);
    const GLint filt = n > 1 || t->raw.empty() ? GL_LINEAR : GL_NEAREST;   /* SU3000 RGBA bitmaps: linear (nearest at odd scales gave uneven 'scan line' columns, Bobby 10-18) */
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, t->w * n, t->h * n, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    t->keyed[key] = id;
    return id;
}

std::mutex mtx;
/* the game thread's model / texture / material changes wait here and the render thread applies them as it picks up a frame: under mtx
   they waited out a whole eye draw each, and in the headset (two eyes + the top view) the game's frames came late in bursts
   (Pac-Man VR's stargate swirl rebuilds its mesh ~12 times a second; Bobby 11-01 "still choppy") */
static std::mutex rq_mtx; static std::vector<std::function<void()>> rq;
static void rq_push(std::function<void()> f) { std::lock_guard<std::mutex> lk(rq_mtx); rq.push_back(std::move(f)); }
static void rq_apply() {
    std::vector<std::function<void()>> q; { std::lock_guard<std::mutex> lk(rq_mtx); q.swap(rq); }
    if (q.empty()) return;
    std::lock_guard<std::mutex> lk(mtx); for (auto &f : q) f();
}
std::map<uint32_t, std::shared_ptr<Mesh>> meshes;
std::map<uint32_t, std::shared_ptr<Tex>> bitmaps;
float screen_w = 352.f, screen_h = 288.f;          /* PIX 2D screen space */
static float clip_h = 0;                            /* VPIX_SCREEN_CLIP: visible bottom of the 2D layer, if above screen_h */
float screen_aspect = 4.f / 3.f;                   /* displayed width / height */
std::vector<uint32_t> flic_px; int flic_w = 0, flic_h = 0, flic_x = 0, flic_y = 0; bool flic_on = false, flic_dirty = false;
unsigned flic_gl = 0;
std::map<uint32_t, std::shared_ptr<Tex>> textures;
TexSlot texslot[0x400];
/* PIXMATERIAL texture numbers (VPIX_MATERIALS games only, else all -1): type 0x68 polygons' low bits
   pick a material, whose +0xC holds the texture number (Pac-Man's frightened ghost BLUE.BIN = material 1
   -> texture 0xA, BLUEA; read as texture 1 it drew the unassigned DEFCHECK checker as a box) */
static int mattex[32] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
                         -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
/* material opacity (PIXMATERIAL type 1, u16 @+4 / 255); < 1 = type 0x68 polygons drawn blended in a second pass */
static float matalpha[32] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
/* PEARL: material colours for type 0x28 polygons (VPIX_Render_SetMaterialColour; mat28 on once any is set) */
static uint32_t matcol[32]; static bool mat28 = false;
/* VPIX_SNOW (games.ps1 Snow, the Dactyls; Bobby 11-01 "portal mirrors ... the tv snow effect"): PIX_DrawStatic names a texture (elect.tex, 128 x 128) and the card
   keeps it full of moving noise, so what wears that texture shows TV snow: the portal surfaces, through their material. Reference mode, DAC 1.04: solid point-sampled texels of
   16 greys, new every frame. The full-screen load picture (draw_static) keeps the file's own pixels. Other materials: unchanged. */
static uint32_t snow_handle = 0;
/* the frame hand-off has its own lock: under mtx (held by the draw thread for a whole frame) the game waited out every draw, so its
   speed was the renderer's (Pac-Man VR steps per frame: 55 fps in a window, 260 on the cheap top view, other again in the headset) */
VPIX_Frame pending; bool have_pending = false; std::mutex pend_mtx;
std::atomic<bool> running(false);
std::thread th;
int win_w = 960, win_h = 720;

std::mutex in_mtx;
VPIX_Input input;                         /* latest controller/headset state */
FILE *rlog = NULL;

static void rl(const char *fmt, ...) {
    if (!rlog) return;
    va_list ap; va_start(ap, fmt); vfprintf(rlog, fmt, ap); va_end(ap);
    fputc('\n', rlog); fflush(rlog);
}
/* VPIX_BAKE=<folder> (dev, Bobby 10-27: the shooting gallery's ducks, cans, bottles, rabbits, balloons and targets as floating
   targets in Phantom Freight): the first time a model whose file matches VPIX_BAKE_NAMES (default "\tin\": Olin Shotgun's
   MODELS\TINCAN\OBJECTS\TIN) is drawn, its polygons are written to <folder>\<NAME>.poly with the colour each one shows: the
   texture texel at the polygon's centre through the game's texture projection (masked texels = see-through: dropped), palette
   and flat colours as drawn. events\phantom_freight\gallery_bake.py turns them into flat-colour models (with a Halloween recolour).
   Text lines: "P r g b nx ny nz  x y z  x y z ..." in model space. */
static std::map<uint32_t, std::string> bake_names;   /* model handle -> file (VPIX_Render_ModelName) */
/* the colour a bake polygon shows (RGB); false = a see-through texel (dropped) */
static const bool snow_on = getenv("VPIX_SNOW") && atoi(getenv("VPIX_SNOW"));
static Tex snow_tex;
static bool snow_slot(int tn) { return snow_on && snow_handle && tn >= 0 && tn < 0x400 && texslot[tn].set && texslot[tn].handle == snow_handle; }
static void snow_update(const VPIX_Frame &f) {   /* once per game frame, before the eyes draw */
    static unsigned long last = ~0ul;
    if (!snow_on) return;
    if (f.static_tex) snow_handle = f.static_tex;
    if (f.frame == last || !snow_handle) return;
    last = f.frame;
    if (!snow_tex.gl) {
        snow_tex.w = snow_tex.h = 128; snow_tex.rgba.resize(128 * 128);
        GLuint id; glGenTextures(1, &id); glBindTexture(GL_TEXTURE_2D, id);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 128, 128, 0, GL_RGBA, GL_UNSIGNED_BYTE, snow_tex.rgba.data());
        snow_tex.gl = id;
    }
    for (auto &c : snow_tex.rgba) { const uint32_t g = (rand() & 15) * 17; c = 0xFF000000u | g << 16 | g << 8 | g; }
    snow_tex.dirty = true;
}

static bool bake_rgb(const VPIX_Instance &inst, const Mesh &m, const Poly &p, uint32_t &rgb) {
    {
        const uint32_t top = p.flags >> 24; rgb = 0xB4B4B4;   /* RGB */
        float c[3] = {0, 0, 0};
        for (int k = 0; k < p.n; k++) for (int i = 0; i < 3; i++) c[i] += m.v[3 * p.idx[k] + i] / p.n;
        if (top >= 0x60) {
            uint32_t tn = top == 0x78 ? inst.palw[p.flags & 15] & 0x3FF : p.flags & 0x3FF;
            if (top == 0x68 && mattex[p.flags & 31] >= 0) tn = (uint32_t)mattex[p.flags & 31];
            const TexSlot *ts = texslot[tn].set ? &texslot[tn] : NULL; Tex *tx = NULL;
            if (ts) { auto ti = textures.find(ts->handle); if (ti != textures.end()) tx = ti->second.get(); }
            if (tx && tx->w > 0 && tx->h > 0 && !tx->rgba.empty()) {
                int ua = 0, va = 2; if (ts->flags & 0x20000) { ua = 0; va = 1; } else if (ts->flags & 0x80000) { ua = 1; va = 2; }
                const float u = (c[ua] - ts->o[ua]) * ts->su, v = (c[va] - ts->o[va]) * ts->sv;   /* texels */
                int x = (int)floorf(u) % tx->w, y = (int)floorf(v) % tx->h; if (x < 0) x += tx->w; if (y < 0) y += tx->h;
                const uint32_t t = tx->rgba[(size_t)y * tx->w + x];
                const uint32_t cmp = tx->b16 ? 0xF0F0F0u : 0xFFFFFFu;
                if ((ts->flags & 0x100000) && (t & cmp) == (ts->mask & 0xFFFFFF & cmp)) return false;   /* see-through texel */
                if (tx->cut && !(t >> 24)) return false;
                rgb = (t & 0xFF) << 16 | (t & 0xFF00) | ((t >> 16) & 0xFF);
            } else rgb = 0xB08C5A;
        } else if (top == 0x28 || top == 0x38 || top == 0x30) rgb = inst.pal[p.flags & 15] & 0xFFFFFF;
        else if (top == 0x40 || top == 0x48) {
            unsigned r = 0, g = 0, b = 0;
            for (int k = 0; k < p.n; k++) { uint32_t vc = p.vcol[k]; uint32_t q = (vc >> 24 & 0x08) ? inst.pal[vc & 15] : (((vc & 0xFF) << 16) | (vc & 0xFF00) | ((vc >> 16) & 0xFF));
                r += q >> 16 & 255; g += q >> 8 & 255; b += q & 255; }
            rgb = (r / p.n) << 16 | (g / p.n) << 8 | (b / p.n);
        } else { const uint32_t q = p.flags & 0xFFFFFF; rgb = ((q & 0xFF) << 16) | (q & 0xFF00) | ((q >> 16) & 0xFF); }
    }
    return true;
}

static void bake_model(const VPIX_Instance &inst, const Mesh &m) {
    static const char *dir = getenv("VPIX_BAKE");
    if (!dir || !*dir) return;
    static std::set<uint32_t> done;
    if (done.count(inst.handle)) return;
    auto nm = bake_names.find(inst.handle); if (nm == bake_names.end()) return;
    std::string lo = nm->second; std::transform(lo.begin(), lo.end(), lo.begin(), ::tolower);
    static const char *want = getenv("VPIX_BAKE_NAMES");
    std::string w = want && *want ? want : "\\tin\\"; std::transform(w.begin(), w.end(), w.begin(), ::tolower);
    if (lo.find(w) == std::string::npos) return;
    done.insert(inst.handle);
    std::string base = nm->second.substr(nm->second.find_last_of("\\/") + 1); size_t dot = base.rfind('.'); if (dot != std::string::npos) base = base.substr(0, dot);
    FILE *fo = fopen((std::string(dir) + "\\" + base + ".poly").c_str(), "w");
    if (!fo) return;
    int kept = 0, dropped = 0;
    for (const Poly &p : m.p) {
        if (p.n < 3 || p.tex) continue;
        uint32_t rgb; if (!bake_rgb(inst, m, p, rgb)) { dropped++; continue; }
        fprintf(fo, "P %u %u %u %.4f %.4f %.4f", rgb >> 16 & 255, rgb >> 8 & 255, rgb & 255, p.nx, p.ny, p.nz);
        for (int k = 0; k < p.n; k++) fprintf(fo, "  %.2f %.2f %.2f", m.v[3 * p.idx[k]], m.v[3 * p.idx[k] + 1], m.v[3 * p.idx[k] + 2]);
        fprintf(fo, "\n"); kept++;
    }
    fclose(fo);
    rl("bake %s: %d polygons, %d see-through dropped", base.c_str(), kept, dropped);
}
/* VPIX_BAKE_POSE=<seconds> (dev, with VPIX_BAKE + VPIX_BAKE_NAMES; Bobby 10-30: "get the characters in there from the other games"):
   the boxers, Zone Hunter's aliens, the SFL pilots are many parts each, placed by the game every frame. Every <seconds> all the
   matching models of that frame are written posed, in world space, to <folder>\POSE_<n>.poly: an "I <handle> x y z <file>" line per
   part, then its polygons ("P r g b nx ny nz  x y z ..."). events\phantom_freight\pose_bake.py picks one whole figure out of a pose
   and makes the museum guest BIN. VPIX_BAKE_BURST=<n> (Bobby 10-30: "you can animate them"): each pose is a burst of n frames at
   15 a second instead (POSE_<burst>_<frame>.poly), the figure's own moves from its game, looped in the museum. */
static void bake_pose(const VPIX_Frame &f) {
    static const char *dir = getenv("VPIX_BAKE"), *ev = getenv("VPIX_BAKE_POSE");
    if (!dir || !*dir || !ev || atof(ev) <= 0) return;
    static double last = -1e9, last_cap = -1e9; static int n = 0, k = 0;
    static const int burst = getenv("VPIX_BAKE_BURST") ? (std::max)(1, atoi(getenv("VPIX_BAKE_BURST"))) : 1;
    const double now = (double)GetTickCount64() / 1000.0;
    if (k > 0 ? now - last_cap < 1.0 / 15.0 : now - last < atof(ev)) return;
    static const char *want = getenv("VPIX_BAKE_NAMES");
    std::string w = want && *want ? want : "\\tin\\"; std::transform(w.begin(), w.end(), w.begin(), ::tolower);
    std::vector<size_t> hit;
    for (size_t i = 0; i < f.inst.size(); i++) { auto nm = bake_names.find(f.inst[i].handle); if (nm == bake_names.end() || !meshes.count(f.inst[i].handle)) continue;
        std::string lo = nm->second; std::transform(lo.begin(), lo.end(), lo.begin(), ::tolower); if (lo.find(w) != std::string::npos) hit.push_back(i); }
    if (hit.size() < 3) { if (k > 0) { k = 0; n++; last = now; } return; }   /* a figure is several parts (lost mid-burst: that burst ends) */
    char fn[64];
    if (burst > 1) { snprintf(fn, sizeof(fn), "\\POSE_%03d_%02d.poly", n, k); last_cap = now; if (++k >= burst) { k = 0; n++; last = now; } }
    else { snprintf(fn, sizeof(fn), "\\POSE_%03d.poly", n++); last = now; }
    FILE *fo = fopen((std::string(dir) + fn).c_str(), "w"); if (!fo) return;
    int kept = 0;
    for (size_t i : hit) {
        const VPIX_Instance &in = f.inst[i]; const Mesh &m = *meshes[in.handle];
        fprintf(fo, "I %u %.2f %.2f %.2f %s\n", in.handle, in.T[0], in.T[1], in.T[2], bake_names[in.handle].c_str());
        for (const Poly &p : m.p) {
            if (p.n < 3 || p.tex) continue;
            uint32_t rgb; if (!bake_rgb(in, m, p, rgb)) continue;
            float nw[3]; for (int c = 0; c < 3; c++) nw[c] = in.R[0][c] * p.nx + in.R[1][c] * p.ny + in.R[2][c] * p.nz;   /* world = R^T (S v) + T */
            fprintf(fo, "P %u %u %u %.4f %.4f %.4f", rgb >> 16 & 255, rgb >> 8 & 255, rgb & 255, nw[0], nw[1], nw[2]);
            for (int k = 0; k < p.n; k++) { const float *v = &m.v[3 * p.idx[k]];
                float o[3]; for (int c = 0; c < 3; c++) o[c] = in.R[0][c] * in.S[0] * v[0] + in.R[1][c] * in.S[1] * v[1] + in.R[2][c] * in.S[2] * v[2] + in.T[c];
                fprintf(fo, "  %.2f %.2f %.2f", o[0], o[1], o[2]); }
            fprintf(fo, "\n"); kept++;
        }
    }
    fclose(fo);
    rl("bake pose %s: %u parts, %d polygons", fn + 1, (unsigned)hit.size(), kept);
}
static void mat_mul3(const float a[3][3], const float b[3][3], float o[3][3]) {
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) o[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j];
}
static void mat_tr3(const float a[3][3], float o[3][3]) { for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) o[i][j] = a[j][i]; }

/* The game camera for one eye, after late head correction.
   In play (game camera = the player's head): the game's camera direction is the fed head
   direction turned by a body yaw (joystick/teleport turns; it also drops head roll). We
   recover that yaw, then render the eye's *current* full orientation turned by it, at the
   camera position plus the eye's offset from the fed head (world units = mm * scale).
   Anywhere else (attract, cut-scenes): the headset is free look on top of the game camera. */
static float world_scale = 1.85f;
static bool desk_view = false;   /* set while the desktop window view (no headset) is being built */
static bool eye_follows = true;  /* last eye_camera: the game camera followed the head (play) or the eye looked freely (attract, menus) */
static float yaw_of(const float fw[3]) { return atan2f(-fw[0], fw[1]); }
/* the two eye cameras, in <log>.render: when it changes, else once a minute. Identical pictures in stereo are a bug that no other log shows (DevilMaster 11-02) */
static void stereo_note(const float *T0, const float *T1, float ipd_mm) {
    static int was = -1; static unsigned long long next = 0; const unsigned long long now = GetTickCount64();
    const float dx = T0[0] - T1[0], dy = T0[1] - T1[1], dz = T0[2] - T1[2], g = sqrtf(dx * dx + dy * dy + dz * dz); const int st = g > 0.01f;
    if (st == was && now < next) return;
    rl("stereo check: eyes %.0f units apart, world scale %.2f%s", g, world_scale, st || ipd_mm == 0.f ? "" : "  BOTH EYES IDENTICAL: no 3D"); was = st; next = now + 60000;
}
static void eye_camera(const VPIX_Frame &f, const VPIX_Pose &eye, const VPIX_Pose &head_now, float R[3][3], float T[3]) {
    memcpy(R, f.cam_R, sizeof(f.cam_R)); memcpy(T, f.cam_T, sizeof(f.cam_T));
    if (!eye.valid) return;
    if (f.lock_view && head_now.valid) {   /* VPIX_ATTRACT_LOCK (Bobby 10-27: "no head tracking till the game starts"): the game camera as it is
                                              (the HLE fed it a fixed head), each eye at its offset from the head along the camera's axes */
        float d[3]; for (int i = 0; i < 3; i++) d[i] = eye.p[i] - head_now.p[i];
        for (int j = 0; j < 3; j++) { const float c = d[0] * head_now.R[j][0] + d[1] * head_now.R[j][1] + d[2] * head_now.R[j][2];
            for (int i = 0; i < 3; i++) T[i] += world_scale * c * f.cam_R[j][i]; }
        eye_follows = true; return;
    }
    /* VPIX_FULLPIC_LOCK (games.ps1 FullPicLock, Zone): a picture filling the whole screen (Zone's FOCUS VISETTE screen, 351 x 247)
       is shown straight in front, no free look (Bobby 10-24). Strip pictures (the intro's 351 x 135) keep free look. */
    static const bool fullpic_lock = getenv("VPIX_FULLPIC_LOCK") && atoi(getenv("VPIX_FULLPIC_LOCK"));
    if (fullpic_lock) for (const VPIX_Blit &b : f.blits) if (b.backdrop && b.dh >= 0.85f * screen_h) { eye_follows = true; return; }
    const VPIX_Pose &hf = f.head_fed;
    bool follows = f.hold || (f.in_head && hf.valid && fabsf(f.cam_R[1][2] - hf.R[1][2]) < 0.03f);
    /* VPIX_FOLLOW_LATCH (games.ps1 FollowLatch, Zone Hunter): the game keeps InHead = 1 through its attract loop, whose cameras
       are level, so with the head level the pitch test passed by chance and the head's left/right turns were cancelled (Bobby
       10-17: 'in the attract mode you can't look right or left'). Decide only while the head clearly looks up or down (pitch
       sin > 0.12), where a level camera can't match by chance; while level, keep the last decision. */
    static const bool latch = getenv("VPIX_FOLLOW_LATCH") && atoi(getenv("VPIX_FOLLOW_LATCH"));
    if (latch && !f.hold && f.in_head && hf.valid) {
        static bool ok = true, yaw_mode = false; static unsigned long fr = ~0ul;
        if (f.frame != fr) {
            fr = f.frame;
            /* a picture screen (intro, loading) never follows the head: decide OFF at once - the start-up 'follows' guess held until the
               head looked up or down, and turning left/right fought the intro's fixed camera (Bobby 10-24: 'it jittered') */
            bool pic = false; for (const VPIX_Blit &b : f.blits) if (b.backdrop) { pic = true; break; }
            if (pic) follows = false;
            /* VPIX_FOLLOW_YAW (games.ps1 FollowYaw, Zone): decide by left/right instead - Zone's camera tilt never matches the head's, so
               the tilt test answered by luck and play started with head turns cancelled (Bobby 10-24: 'first few steps we cant look
               left or right'). Once the head has turned 8+ deg: the camera turned the same way (within 35%) = follows; it stayed = not. */
            static const bool fyaw = getenv("VPIX_FOLLOW_YAW") && atoi(getenv("VPIX_FOLLOW_YAW"));
            if (fyaw && !pic) {
                static float hy0 = 1e9f, cy0 = 0;
                auto wrap = [](float a) { while (a > 3.14159265f) a -= 6.2831853f; while (a < -3.14159265f) a += 6.2831853f; return a; };
                const float hy = yaw_of(hf.R[1]), cy = yaw_of(f.cam_R[1]);
                if (hy0 > 1e8f) { hy0 = hy; cy0 = cy; }
                const float dh = wrap(hy - hy0), dc = wrap(cy - cy0);
                if (fabsf(dh) > 0.14f) {
                    if (fabsf(dc - dh) < 0.35f * fabsf(dh)) { if (!ok) rl("follow latch ON f=%lu (camera turned with the head)", f.frame); ok = true; }
                    else if (fabsf(dc) < 0.35f * fabsf(dh)) { if (ok) rl("follow latch OFF f=%lu (camera stayed while the head turned)", f.frame); ok = false; }
                    hy0 = hy; cy0 = cy;
                }
            }
            yaw_mode = fyaw && !pic;
            if (!yaw_mode) {
                if (!follows) { if (ok) rl("follow latch OFF f=%lu (game camera ignores the head%s)", f.frame, pic ? ", picture screen" : ""); ok = false; }
                else if (fabsf(hf.R[1][2]) > 0.12f) { if (!ok) rl("follow latch ON f=%lu (game camera follows the head)", f.frame); ok = true; }
            }
        }
        follows = (yaw_mode || follows) && ok;   /* yaw mode: the latch alone decides (the tilt test never matches in Zone) */
    }
    /* VPIX_FOLLOW_PITCH (games.ps1 FollowPitch, Missile Command): the game camera is the fed head pitched a constant amount up
       (AIM log 10-17: camera = head + 42.0 deg every frame: our saved aim trim 12 + the game's own ~30), so the pitch test failed,
       the view fell to free look and the head pitch was added a second time on top of the already pitched camera: level matched,
       but looking up 20 put the view 40 up while the shots went 20 (Bobby: 'the gun is not shooting the center of the screen').
       Follow the head with that offset once it has held (within 0.5 deg) over 10 game frames in which the head pitch moved; then the view centre is the
       game's aim, where the sight and the shots are. */
    float follow_po = 0;
    static const bool fpitch = getenv("VPIX_FOLLOW_PITCH") && atoi(getenv("VPIX_FOLLOW_PITCH"));
    if (fpitch && !follows && !f.hold && f.in_head && hf.valid) {
        static float last_po = 1e9f, last_hp = 1e9f; static int steady = 0; static unsigned long pfr = ~0ul; static bool on = false;
        float hp = asinf(hf.R[1][2]), po = asinf(f.cam_R[1][2]) - hp;
        if (f.frame != pfr) {
            pfr = f.frame;
            /* steady = the camera pitch moved WITH the head: only frames where the head pitch changed count (a still head over a
               still menu camera also gives a constant difference: test 10-17 switched on in attract and glued the view to the head) */
            if (fabsf(po - last_po) >= 0.0087f) steady = 0;
            else if (fabsf(hp - last_hp) > 0.004f && steady < 1000) steady++;
            last_po = po; last_hp = hp;
            bool now = steady >= 10;
            if (now != on) { rl("follow pitch %s f=%lu (camera = head %+.1f deg)", now ? "ON" : "OFF", f.frame, po * 57.29578f); on = now; }
        }
        if (on) { follows = true; follow_po = po; }
    }
    {   /* dev VPIX_AIMLOG (Missile Command sight vs shots, Bobby 10-17): game camera pitch vs the fed and live head pitch */
        static const bool al = getenv("VPIX_AIMLOG") && atoi(getenv("VPIX_AIMLOG"));
        static unsigned long fr = ~0ul;
        if (al && f.frame != fr && f.frame % 30 == 0) { fr = f.frame;
            const float d2r = 57.29578f;
            rl("AIM f=%lu in_head %d follows %d cam pitch %.1f yaw %.1f | fed head pitch %.1f yaw %.1f | live eye pitch %.1f", f.frame, f.in_head ? 1 : 0, follows ? 1 : 0,
               asinf(f.cam_R[1][2]) * d2r, yaw_of(f.cam_R[1]) * d2r, hf.valid ? asinf(hf.R[1][2]) * d2r : 0.f, hf.valid ? yaw_of(hf.R[1]) * d2r : 0.f, asinf(eye.R[1][2]) * d2r); }
    }
    eye_follows = follows;
    if (follows) {
        float b = yaw_of(f.cam_R[1]) - yaw_of(hf.R[1]), c = cosf(b), s = sinf(b);
        for (int k = 0; k < 3; k++) { R[k][0] = c * eye.R[k][0] - s * eye.R[k][1]; R[k][1] = s * eye.R[k][0] + c * eye.R[k][1]; R[k][2] = eye.R[k][2]; }
        if (follow_po != 0) {                          /* VPIX_FOLLOW_PITCH: camera = the fed head pitched up po about its own right axis */
            /* exact (Bobby 10-17: 'great up and down, far left and right it gets off a bit'): the yaw-then-pitch split above drifts
               once the head rolls a little. W = the world rotation taking the pitched fed head onto the game camera; the view is
               W applied to the pitched live eye. */
            float cp = cosf(follow_po), sp = sinf(follow_po), ph[3][3], pe[3][3], W[3][3];
            for (int k = 0; k < 3; k++) {
                ph[0][k] = hf.R[0][k]; ph[1][k] = hf.R[1][k] * cp + hf.R[2][k] * sp; ph[2][k] = hf.R[2][k] * cp - hf.R[1][k] * sp;
                pe[0][k] = eye.R[0][k]; pe[1][k] = eye.R[1][k] * cp + eye.R[2][k] * sp; pe[2][k] = eye.R[2][k] * cp - eye.R[1][k] * sp;
            }
            for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) W[i][j] = f.cam_R[0][i] * ph[0][j] + f.cam_R[1][i] * ph[1][j] + f.cam_R[2][i] * ph[2][j];
            for (int k = 0; k < 3; k++) for (int i = 0; i < 3; i++) R[k][i] = W[i][0] * pe[k][0] + W[i][1] * pe[k][1] + W[i][2] * pe[k][2];
        }
        /* crouch button (VPIX_CROUCH): head_fed was fed f.crouch_mm lower; lower the eye the same, so the
           view is exactly what a physical squat that deep gives (and a real squat on top just adds) */
        const float ez = eye.p[2] - f.crouch_mm;
        float d[3] = {eye.p[0] - hf.p[0], eye.p[1] - hf.p[1], ez - hf.p[2]};
        /* the game camera ignores head height (except a crouch state below player_height-200):
           add the head's height above the calibrated standing height while standing */
        static float auto_ref = 0;                     /* games without player_height: first standing height seen */
        if (f.player_height <= 500 && auto_ref == 0 && hf.p[2] + f.crouch_mm > 500) auto_ref = hf.p[2] + f.crouch_mm;
        float ref_h = f.player_height > 500 ? f.player_height : auto_ref;
        /* not with VPIX_FOLLOW_PITCH: Missile Command's eye sits at the game camera (as in free look before); the first-frame
           height reference put Bobby under the gun barrel (10-17: 'we are still too low and under the gun barrel view') */
        /* VPIX_EYE_NO_REF (run_game.sh: ghost): the game camera already sits at the fed head's height (Ghost Train has no
           player_height either, so the reference was the first head height seen: seated at boot, ~1.1 m), and this added the
           fed-minus-reference again on frames where the camera's tilt matched the head, but not on hills and drops where it
           didn't: the view jumped ~0.5 m between "sitting" and "standing" (Bobby 10-28, rides 2 + 3) */
        static const bool no_ref = getenv("VPIX_EYE_NO_REF") && atoi(getenv("VPIX_EYE_NO_REF"));
        if (no_ref) ref_h = 0;
        if (ref_h > 500 && hf.p[2] > ref_h - 200 && follow_po == 0) d[2] = ez - ref_h;
        if (follow_po != 0) {
            static unsigned long nz = 0;
            if (nz++ % 600 == 0) rl("follow pitch eye: head z %.0f, ref %.0f, eye offset z %.0f mm, cam z %.0f", hf.p[2], ref_h, d[2], f.cam_T[2]);
        }
        T[0] = f.cam_T[0] + world_scale * (c * d[0] - s * d[1]);
        T[1] = f.cam_T[1] + world_scale * (s * d[0] + c * d[1]);
        T[2] = f.cam_T[2] + world_scale * d[2];
        return;
    }
    /* VPIX_DESK_ATTRACT_LOCK=1 (run_su3k.sh, window only): no mouse look while the game camera is scripted (attract, menus) -
       Bobby 10-18 'you can still look up and down in the attract mode, maybe should be locked'. Never in the headset. */
    static const bool desk_lock = getenv("VPIX_DESK_ATTRACT_LOCK") && atoi(getenv("VPIX_DESK_ATTRACT_LOCK"));
    if (desk_lock && desk_view) {   /* the view stays locked, the eyes keep their offset: side-by-side Pac-Man VR had two identical pictures (DevilMaster 11-02) */
        if (head_now.valid) { float d[3]; for (int i = 0; i < 3; i++) d[i] = eye.p[i] - head_now.p[i];
            for (int j = 0; j < 3; j++) { const float c = d[0] * head_now.R[j][0] + d[1] * head_now.R[j][1] + d[2] * head_now.R[j][2];
                for (int i = 0; i < 3; i++) T[i] += world_scale * c * f.cam_R[j][i]; } }
        return;
    }
    /* free look: eye orientation relative to the player's reference yaw, on top of the camera. The reference is taken once when free
       look starts (VPIX_FREE_REF_LATCH, Zone): re-taken every frame from the fed head it cancelled every left/right turn while InHead
       stayed 1 over a camera that ignores the head - the intro wouldn't look left/right and jittered (Bobby 10-24) */
    static const bool ref_latch = getenv("VPIX_FREE_REF_LATCH") && atoi(getenv("VPIX_FREE_REF_LATCH"));
    static float ref_yaw = 0, ref_pitch = 0; static unsigned long long last_free = 0;
    float a;
    if (ref_latch) {
        const unsigned long long now = GetTickCount64();
        if (now - last_free > 250) {   /* free look just started (none for 250 ms): this head direction = straight at the screen */
            ref_yaw = (f.in_head && hf.valid) ? yaw_of(hf.R[1]) : yaw_of(eye.R[1]);
            /* the pitch too: the desktop's default head looks ~8 deg down and a VR head anywhere - the intro started on the floor and
               had to be looked up to (Bobby 10-24) */
            ref_pitch = asinf((std::max)(-1.f, (std::min)(1.f, (f.in_head && hf.valid) ? hf.R[1][2] : eye.R[1][2])));
        }
        last_free = now; a = -ref_yaw;
        /* VPIX_FREE_YAW_MAX_DEG (games.ps1 FreeYawMax, Zone 40): desktop window only - free look turns at most this far from straight
           ahead (Bobby 10-24: attract 'not so far'). Not in the headset: holding the view while the real head turns makes people sick. */
        static const float ymax = getenv("VPIX_FREE_YAW_MAX_DEG") ? (float)atof(getenv("VPIX_FREE_YAW_MAX_DEG")) * 0.0174533f : 0.f;
        if (ymax > 0.f && desk_view) {
            float d = yaw_of(eye.R[1]) - ref_yaw;
            while (d > 3.14159265f) d -= 6.2831853f; while (d < -3.14159265f) d += 6.2831853f;
            if (d > ymax) a += d - ymax; else if (d < -ymax) a += d + ymax;   /* turn the frame back so the eye sits at the limit */
        }
    } else a = -((f.in_head && hf.valid) ? yaw_of(hf.R[1]) : 0.f);
    const float c = cosf(a), s = sinf(a);
    float N[3][3];
    for (int k = 0; k < 3; k++) { N[k][0] = c * eye.R[k][0] - s * eye.R[k][1]; N[k][1] = s * eye.R[k][0] + c * eye.R[k][1]; N[k][2] = eye.R[k][2]; }
    if (ref_latch && ref_pitch != 0) {
        /* take the reference pitch off the eye's pitch only: rebuilt from yaw, pitch - ref, roll. Tilting the whole frame instead turned
           left/right looks into a roll (Bobby 10-24: attract + loading roll when looking left and right) */
        const float y = yaw_of(N[1]), e = asinf((std::max)(-1.f, (std::min)(1.f, N[1][2]))) - ref_pitch, r = atan2f(N[0][2], N[2][2]);
        const float sy = sinf(y), cy = cosf(y), se = sinf(e), ce = cosf(e), sr = sinf(r), cr = cosf(r);
        const float fw[3] = {-sy * ce, cy * ce, se}, r0[3] = {cy, sy, 0}, u0[3] = {sy * se, -cy * se, ce};
        for (int k = 0; k < 3; k++) { N[0][k] = r0[k] * cr + u0[k] * sr; N[1][k] = fw[k]; N[2][k] = u0[k] * cr - r0[k] * sr; }
    }
    for (int k = 0; k < 3; k++) for (int i = 0; i < 3; i++) R[k][i] = f.cam_R[0][i] * N[k][0] + f.cam_R[1][i] * N[k][1] + f.cam_R[2][i] * N[k][2];
    float d[3] = {eye.p[0] - head_now.p[0], eye.p[1] - head_now.p[1], eye.p[2] - head_now.p[2]};
    float dn[3] = {c * d[0] - s * d[1], s * d[0] + c * d[1], d[2]};
    for (int i = 0; i < 3; i++) T[i] += world_scale * (f.cam_R[0][i] * dn[0] + f.cam_R[1][i] * dn[1] + f.cam_R[2][i] * dn[2]);
}

/* GL texture of a .TEX with its mask colour see-through (PIXTEXTURE type bit 0x100000, maskcolor
   PIXCOL = 0x00BBGGRR like our texels). Masked texels take their neighbours' colour so linear
   filtering doesn't fringe the edges with the key colour; drawn with an alpha test. */
static unsigned masked_gl(Tex *t, uint32_t mask) {
    mask &= 0xFFFFFF;
    auto it = t->keyed.find((int)mask);
    if (it != t->keyed.end()) return it->second;
    const uint32_t cmp = t->b16 ? 0xF0F0F0u : 0xFFFFFFu;     /* 16-bit texels only hold the top nibble */
    std::vector<uint32_t> px(t->rgba);
    for (uint32_t &v : px) if ((v & cmp) == (mask & cmp)) v = 0;
    for (int pass = 0; pass < 4; pass++) {                   /* bleed opaque colours into the key */
        std::vector<uint32_t> nx(px);
        for (int y = 0; y < t->h; y++)
            for (int x = 0; x < t->w; x++) {
                if (px[(size_t)y * t->w + x] >> 24) continue;
                unsigned r = 0, g = 0, b = 0, k = 0;
                for (int dy = -1; dy <= 1; dy++)
                    for (int dx = -1; dx <= 1; dx++) {
                        int xx = (x + dx + t->w) % t->w, yy = (y + dy + t->h) % t->h;
                        uint32_t q = px[(size_t)yy * t->w + xx];
                        if (!(q >> 24) && !(q & 0xFFFFFF)) continue;
                        r += q & 255; g += (q >> 8) & 255; b += (q >> 16) & 255; k++;
                    }
                if (k) nx[(size_t)y * t->w + x] = ((b / k) << 16) | ((g / k) << 8) | (r / k);
            }
        px.swap(nx);
    }
    GLuint id; glGenTextures(1, &id); glBindTexture(GL_TEXTURE_2D, id);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, t->w, t->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    t->keyed[(int)mask] = id;
    return id;
}

#ifdef _WIN32
static vr::IVRSystem *vrsys = NULL;    /* set when SteamVR starts */
#else
static void *vrsys = NULL;             /* no OpenVR on this platform, added by Devil Master */
#endif
static void draw_blits(const VPIX_Frame &f, const float proj[16], bool backdrop = false, bool mid = false);
static void draw_sprites(const VPIX_Frame &f, const float camR[3][3], const float camT[3], int which = 0);
/* PEARL mid bitmaps (see draw_scene): the highest priority among them, false if none */
static bool mid_split(const VPIX_Frame &f, int32_t &sp) {
    bool any = false; sp = INT32_MIN;
    for (const VPIX_Blit &b : f.blits) if (b.mid) { any = true; if (b.prio > sp) sp = b.prio; }
    return any;
}
static bool rev_z = false;                 /* reversed-Z float depth active (VPIX_DEPTH_FIX + glClipControl, see frustum) */
static float z_near = 20.f;                /* near plane, world units */
static bool zf_rev = false;                /* VPIX_ZFIGHT probe (dev): models + polygons in reverse order */
/* Draw the scene. proj = column-major GL projection; cam R/T in PIX world. */
/* VPIX_PANEL_WORLD (games.ps1 PanelWorld, Zone Hunter): while the game camera does not follow the head (attract, menus: free look)
   the 2D layer is drawn fixed to the game camera, not to the eye - the attract high-score table's 3D faces stayed put while its
   2D scores moved with the head (Bobby 10-24). Picture screens too, unless their models are locked to the view (PictureLock 1). */
static bool panel_world_on = false; static float panel_mv[16];
/* VPIX_HUD_STEREO=<metres> (Bobby 10-27: "all text should be stereoscopic where it can be"): the 2D layer (tutorial text, score,
   counter, menus) was drawn at the same place in front of each eye = no depth (it sits at infinity). In the headset it is now drawn
   at that distance in front of the head, shifted for each eye by the eye's offset from the head centre: both eyes see it at a
   real depth. 0 / unset = the old flat layer. */
static float hud_off[3] = {0, 0, 0};       /* this eye's offset to the head centre, eye GL coords (set per eye) */
static float hud_m_live = -1.f;            /* VPIX_SBS: F12 steps it */
static float hud_stereo_m() { if (hud_m_live < 0.f) hud_m_live = getenv("VPIX_HUD_STEREO") ? (float)atof(getenv("VPIX_HUD_STEREO")) : 0.f; return hud_m_live; }
/* VPIX_SBS=full|half (launcher MODE: 3D SBS / 3D HALF-SBS; DevilMaster 10-27, a head-mounted display fed a 1920 x 1080 side-by-side
   picture): window only, no SteamVR. The left eye fills the left half, the right eye the right half, each at the game's own 4:3:
   'full' = letterboxed in its 960 x 1080 half (960 x 720); 'half' = squeezed to half width (720 x 1080), for displays that stretch
   each half back out to 1440 x 1080. Eyes VPIX_SBS_IPD mm apart (default 64). VPIX_SBS_MONITOR=N: borderless on the Nth display
   (the log lists them), else on the main display. The window takes that display's size (1920 x 1080 on DevilMaster's HMD).
   Keys in the SBS window (Bobby 10-27: 'give him all the options one would need'), saved in the settings file (sbs_*):
   F1 readout on/off, F2/F3 eye distance, F4/F5 picture size, F6/F7 pictures closer/apart (lens centres), F8/F9 pictures down/up,
   F10 swap eyes, F11 SBS <-> HALF-SBS, F12 2D text depth, Page Down next display, Page Up render detail (slow PCs), Home reset.
   Start values: VPIX_SBS_IPD / _ZOOM / _SEP / _VY / _SWAP / _DETAIL; saved values win over them. */
struct SbsAdj { float ipd = 64.f, zoom = 1.f, sep = 0.f, vy = 0.f, detail = 1.f; bool swap = false; };
static SbsAdj sbs_env_adj() {
    SbsAdj a; const char *e;
    if ((e = getenv("VPIX_SBS_IPD")) && *e) a.ipd = (float)atof(e);
    if ((e = getenv("VPIX_SBS_ZOOM")) && *e) a.zoom = (float)atof(e);
    if ((e = getenv("VPIX_SBS_SEP")) && *e) a.sep = (float)atof(e);
    if ((e = getenv("VPIX_SBS_VY")) && *e) a.vy = (float)atof(e);
    if ((e = getenv("VPIX_SBS_DETAIL")) && *e) a.detail = (float)atof(e);
    if ((e = getenv("VPIX_SBS_SWAP")) && *e) a.swap = atoi(e) != 0;
    return a;
}
static int sbs_mode() {
    static const int m = [] { const char *e = getenv("VPIX_SBS"); if (!e || !*e) return 0;
                              if (!_stricmp(e, "half") || !strcmp(e, "2")) return 2; return (!_stricmp(e, "full") || !strcmp(e, "1")) ? 1 : 0; }();
    return m;
}
static void panel_world_set(const VPIX_Frame &f, const float camR[3][3]) {
    static const bool on = getenv("VPIX_PANEL_WORLD") && atoi(getenv("VPIX_PANEL_WORLD"));
    panel_world_on = false;
    if (!on || eye_follows) return;
    for (const VPIX_Instance &in : f.inst) if (in.headlock == 2) return;   /* picture screen with its models locked to the view: keep the panel on the view too */
    static const float C[3][3] = {{1, 0, 0}, {0, 0, 1}, {0, -1, 0}};
    float A[3][3], B[3][3], M[3][3];   /* M = C * Re * Rg^T * C^T: game-camera GL coords -> eye GL coords */
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) { A[i][j] = 0; for (int k = 0; k < 3; k++) A[i][j] += camR[i][k] * f.cam_R[j][k]; }
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) { B[i][j] = 0; for (int k = 0; k < 3; k++) B[i][j] += C[i][k] * A[k][j]; }
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) { M[i][j] = 0; for (int k = 0; k < 3; k++) M[i][j] += B[i][k] * C[j][k]; }
    for (int c = 0; c < 4; c++) for (int r = 0; r < 4; r++) panel_mv[c * 4 + r] = (r < 3 && c < 3) ? M[r][c] : (r == c ? 1.f : 0.f);
    panel_world_on = true;
}
static void draw_scene(const VPIX_Frame &f, const float proj[16], const float camR[3][3], const float camT[3], int vw, int vh) {
    snow_update(f);
    glViewport(0, 0, vw, vh);
    panel_world_set(f, camR);
    {   /* VPIX_FULLPIC_LOCK: a full-screen picture is 351 x 247 on the 352 x 248 screen - a pixel of the game's blue showed along the
           bottom and right (Bobby 10-24): clear black on those screens */
        static const bool fpl = getenv("VPIX_FULLPIC_LOCK") && atoi(getenv("VPIX_FULLPIC_LOCK"));
        bool full = false; if (fpl) for (const VPIX_Blit &b : f.blits) if (b.backdrop && b.dh >= 0.85f * screen_h) { full = true; break; }
        if (full) glClearColor(0, 0, 0, 1); else glClearColor(f.clear[0] / 255.f, f.clear[1] / 255.f, f.clear[2] / 255.f, f.clear0 ? 0.f : 1.f);
    }
    glClearDepth(rev_z ? 0.0 : 1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    for (const VPIX_Blit &b : f.blits) if (b.backdrop) { draw_blits(f, proj, true); break; }   /* VPIX_BLIT_PRIORITY backdrops */
    glEnable(GL_DEPTH_TEST); glDepthFunc(rev_z ? GL_GEQUAL : GL_LEQUAL);
    glDisable(GL_CULL_FACE);
    glShadeModel(GL_SMOOTH);
    glMatrixMode(GL_PROJECTION); glLoadMatrixf(proj);
    glMatrixMode(GL_MODELVIEW);
    if (f.fog_end > 0) {                                  /* SU3000 view fog (Zero Hour's blue-grey haze) */
        const float fc[4] = {f.fog_col[0] / 255.f, f.fog_col[1] / 255.f, f.fog_col[2] / 255.f, 1.f};
        glEnable(GL_FOG); glFogi(GL_FOG_MODE, GL_LINEAR); glFogf(GL_FOG_START, f.fog_start); glFogf(GL_FOG_END, f.fog_end);
        glFogfv(GL_FOG_COLOR, fc); glHint(GL_FOG_HINT, GL_NICEST);
    } else glDisable(GL_FOG);

    /* PIX camera space (X right, Y fwd, Z up) -> GL eye (x right, y up, -z fwd) */
    static const float C[3][3] = {{1, 0, 0}, {0, 0, 1}, {0, -1, 0}};
    float CRv[3][3]; mat_mul3(C, camR, CRv);
    const float L[3] = {-0.35f, 0.75f, 0.55f};          /* eye-space light, from above-left */
    /* VPIX_GAME_LIGHT (default on): shade with the game's own light table like the card (reference mode, Zone 10-24: walls much
       darker, floor bright); 0 = the old fixed eye-space light. VPIX_LIGHT_ABS=1: two-sided (|n.L|) instead of max(0, n.L) */
    static const bool game_light_on = !getenv("VPIX_GAME_LIGHT") || atoi(getenv("VPIX_GAME_LIGHT"));
    static const bool light_abs = getenv("VPIX_LIGHT_ABS") && atoi(getenv("VPIX_LIGHT_ABS"));
    const bool game_light = game_light_on && f.n_lights > 0;
    static const bool tex_unlit = getenv("VPIX_TEX_UNLIT") && atoi(getenv("VPIX_TEX_UNLIT"));   /* dev test only: the card DOES light textures (Pac-Man walls) */
    /* several lights (DAC, DN2 have 3): the card uses LIGHT 0 ONLY. White floors on the card: DAC 238 (light 0 alone 0.90 -> 230,
       4-bit colour rounds to 238), DN2 187 (0.96 x 200 -> 192 -> 187); one ambient + all diffuse gave 255 / 204 (Bobby: too bright).
       VPIX_LIGHT_MODE (dev): 0 = every light's ambient + diffuse, 1 = largest ambient + all diffuse, 2 = light 0 only */
    static const int light_mode = getenv("VPIX_LIGHT_MODE") ? atoi(getenv("VPIX_LIGHT_MODE")) : 3;
    /* mode 3 (default): the model's own light mask (slot +0x5C, bit n = light n), each light's ambient + diffuse summed. DAC/DN2/Zone
       models carry 1 (= the "light 0 only" that matched their floors), Missile Command's 3 (10-25) */
    float amb_max = 0.f; for (int li = 0; li < f.n_lights; li++) amb_max = (std::max)(amb_max, f.lights[li].amb);
    auto light_amb = [&](int li) { return light_mode == 1 ? (li == 0 ? amb_max : 0.f) : f.lights[li].amb; };
    const int n_lights_used = light_mode == 2 ? (std::min)(f.n_lights, 1) : f.n_lights;
    /* the card's light directions are in CAMERA space (lights move with the game camera): Missile Command's light 0 points back
       from the camera, so its top-down attract ground is lit golden; with a level camera (Zone, Dactyl) camera = world. Turned into
       world space per frame with the game camera's axes (cam_R rows: right, forward, up). VPIX_LIGHT_WORLD=1: old world-space use */
    static const bool light_world = getenv("VPIX_LIGHT_WORLD") && atoi(getenv("VPIX_LIGHT_WORLD"));
    float Lw[4][3];
    for (int li = 0; li < f.n_lights && li < 4; li++)
        for (int i = 0; i < 3; i++) Lw[li][i] = light_world ? f.lights[li].dir[i]
            : f.lights[li].dir[0] * f.cam_R[0][i] + f.lights[li].dir[1] * f.cam_R[1][i] + f.lights[li].dir[2] * f.cam_R[2][i];
    /* Pac-Man's strafe / back = a fake head turn fed to the game (VPIX_WALK_TURN): the game camera, and with it these camera-space
       lights, swing round by walk_yaw while the view stays on the real head (Bobby 10-25: "the side step left and right changes
       lighting or shading"). Turn the lights back by the same angle about world up. */
    if (!light_world && f.walk_yaw != 0.f) {
        const float c = cosf(f.walk_yaw), s = sinf(f.walk_yaw);
        for (int li = 0; li < f.n_lights && li < 4; li++) { const float x = Lw[li][0], y = Lw[li][1]; Lw[li][0] = x * c + y * s; Lw[li][1] = -x * s + y * c; }
    }

    /* VPIX_PRIO_LAYERS (games.ps1 PrioLayers, Olin Shotgun): the card drew by the slot +0x54 priority (higher = front);
       the HLE sorts the models by it and each new priority is a new layer (depth cleared), so back panels / the big-top
       dome (low prio) can't hide targets and the sight + rifle (300+) stay on top. */
    static const bool prio_layers = getenv("VPIX_PRIO_LAYERS") && atoi(getenv("VPIX_PRIO_LAYERS"));
    bool first_inst = true; int32_t last_prio = 0;
    bool any_trans = false;
    for (int i = 0; i < 32; i++) if (matalpha[i] < 1.f) any_trans = true; for (const auto &gi : f.inst) if (gi.glass) any_trans = true;   /* native rebuilds: a see-through instance (Flying Aces propeller) */
    /* mid bitmaps (HLE: a 3D model has a higher priority, PEARL): models up to the highest mid-bitmap priority first,
       then those bitmaps, depth cleared, then the models in front of them (PEARL's attract 'sell' messages 360 / 3D SOUND /
       VIRTUAL / FUTURE, prio 3000, fly over the black fade screen, prio 2100) */
    int32_t split_prio; const bool split = mid_split(f, split_prio);
    for (int phase = 0; phase < (split ? 2 : 1); phase++) {
    if (phase == 1) {
        draw_sprites(f, camR, camT, 1);                  /* world sprites (fish, pearls) at or below the split go under the fade too */
        static const bool middbg = getenv("VPIX_MIDDBG") != NULL;   /* dev: leave the mid bitmaps out */
        if (!middbg) draw_blits(f, proj, false, true);
        glClear(GL_DEPTH_BUFFER_BIT);
        glEnable(GL_DEPTH_TEST); glDepthFunc(rev_z ? GL_GEQUAL : GL_LEQUAL);
        glMatrixMode(GL_PROJECTION); glLoadMatrixf(proj);
        glMatrixMode(GL_MODELVIEW);
    }
    /* VPIX_ON_TOP models (games.ps1 OnTop, Missile Command skip.bin): drawn after everything else with the depth test off. The card
       had no depth buffer and painted the 'skip intro' sign over the gun housing round the eye (guns1.bin, 58 units away); with a
       depth test the barrels hid it whenever you looked at it (Bobby 10-17). */
    bool any_top = false, own_top = false; for (const auto &in : f.inst) if (in.on_top) { any_top = true; if (in.on_top == 2) own_top = true; }
    GLint depth_fn = GL_LEQUAL; if (any_top) glGetIntegerv(GL_DEPTH_FUNC, &depth_fn);
    /* VPIX_CARD_ORDER (games.ps1 CardOrder): paint like the PIX card, which had no depth buffer. Rule read off LeonG-ZA's card
       emulation (reference mode trace, Zone 10-25): models in ascending slot priority (+0x54), equal priorities far to near (the
       card's slot +0x40 key / eye depth); each model's polygons in the presorted list of the octant the camera is in (model space:
       x >= 0 -> 1, y >= 0 -> 2, z >= 0 -> 4), which also carries the card's back-face removal. No depth test. */
    static const bool card_order = getenv("VPIX_CARD_ORDER") && atoi(getenv("VPIX_CARD_ORDER"));
    std::vector<size_t> card_seq;
    {   static unsigned long nd = 0;                     /* dev: VPIX_POLYDBG report of the previous frame */
        if (getenv("VPIX_POLYDBG") && nd++ % 120 == 0) rl("POLYDBG slot %u prio %d eye (%.0f %.0f %.0f) culled %u drawn %u light %.2f..%.2f", dbg_slot, dbg_prio, dbg_eye[0], dbg_eye[1], dbg_eye[2], dbg_cnt[0], dbg_cnt[1], dbg_lam[0], dbg_lam[1]);
        dbg_cnt[0] = dbg_cnt[1] = 0; dbg_lam[0] = 9.f; dbg_lam[1] = -9.f; }
    if (card_order) {
        std::vector<float> dep(f.inst.size());
        for (size_t i = 0; i < f.inst.size(); i++) {
            const VPIX_Instance &in = f.inst[i]; const float *Tu = in.headlock ? f.cam_T : camT;
            float t[3] = {in.T[0] - Tu[0], in.T[1] - Tu[1], in.T[2] - Tu[2]};
            dep[i] = -(CRv[2][0] * t[0] + CRv[2][1] * t[1] + CRv[2][2] * t[2]);   /* GL eye looks down -z */
            card_seq.push_back(i);
        }
        std::stable_sort(card_seq.begin(), card_seq.end(), [&](size_t a, size_t b) {
            if (f.inst[a].prio != f.inst[b].prio) return f.inst[a].prio < f.inst[b].prio;
            return dep[a] > dep[b]; });
        /* VPIX_CARD_DEPTH=1: keep the depth test (card lists, back faces and lights still apply). For the Buggy Ball REBUILD: the lost
           BALL.EXE gave the card its priorities, ours can't, so pure painting let the bowl cover cars and the ball flicker against
           cars (Bobby 10-25). The original games keep the card's no-depth painting. */
        static const bool card_depth = getenv("VPIX_CARD_DEPTH") && atoi(getenv("VPIX_CARD_DEPTH"));
        if (!card_depth) { glDepthFunc(GL_ALWAYS); depth_fn = GL_ALWAYS; }
        static unsigned long nlog = 0;                   /* dev: the order as painted */
        if (getenv("VPIX_CARD_ORDER_LOG") && nlog++ % 300 == 0) {
            std::string sq; for (size_t k = 0; k < card_seq.size() && k < 160; k++) { char b[48]; snprintf(b, sizeof(b), " s%u:p%d:%.0f", f.inst[card_seq[k]].slot, f.inst[card_seq[k]].prio, dep[card_seq[k]]); sq += b; }
            rl("CARDORDER%s", sq.c_str());
        }
    }
    bake_pose(f);                                         /* VPIX_BAKE_POSE (dev): every few seconds, the matching figure as posed */
    for (int pass = 0; pass < (any_trans && !card_order ? 2 : 1); pass++)      /* pass 1: translucent material polygons, blended, no depth write */
    for (size_t jj = 0; jj < f.inst.size() * (any_top ? 2 : 1); jj++) {
        const size_t ii = jj % f.inst.size(); const bool top_pass = jj >= f.inst.size();
        /* the on-top pass: kept to the nearest sliver of the depth range with the normal test, so on-top models (the guns, the sword,
           the arms) are in front of everything yet still hide their own back faces (GL_ALWAYS drew a gun's far side over its near
           side); the game's own on-top models (Missile Command's skip sign) keep GL_ALWAYS */
        if (any_top && ii == 0) { glDepthFunc(top_pass && !own_top ? GL_ALWAYS : depth_fn);
            if (top_pass && own_top && f.top_clear) { glDepthMask(GL_TRUE); if (pass == 0) glClear(GL_DEPTH_BUFFER_BIT); glDepthRange(0.0, 1.0); }   /* pass 1 keeps the cockpit's depth: a see-through propeller stays behind it */
            else if (top_pass && own_top) glDepthRange(rev_z ? 0.998 : 0.0, rev_z ? 1.0 : 0.002); else glDepthRange(0.0, 1.0); }
        const auto &inst = f.inst[card_order ? card_seq[ii] : zf_rev && !prio_layers ? f.inst.size() - 1 - ii : ii];
        if ((inst.on_top != 0) != top_pass) continue;
        if (split && (inst.prio > split_prio) != (phase == 1)) continue;
        auto it = meshes.find(inst.handle);
        if (it == meshes.end()) continue;
        const Mesh &m = *it->second;
        bake_model(inst, m);                              /* VPIX_BAKE (dev): write this model's coloured polygons once */
        glDepthMask(inst.backdrop ? GL_FALSE : GL_TRUE);
        if (prio_layers) { if (!first_inst && inst.prio != last_prio) glClear(GL_DEPTH_BUFFER_BIT); first_inst = false; last_prio = inst.prio; }
        float RmT[3][3]; mat_tr3(inst.R, RmT);
        /* head-locked (PEARL sell messages): placed by the game relative to its camera (straight ahead, 3500 units) for a player who
           faced one way; drawn relative to the game camera instead of the eye, so they stay in front wherever the head looks */
        float CRh[3][3]; if (inst.headlock) mat_mul3(C, f.cam_R, CRh);
        const float (*CRu)[3] = inst.headlock ? CRh : CRv; const float *Tu = inst.headlock ? f.cam_T : camT;
        float A[3][3]; mat_mul3(CRu, RmT, A);           /* eye = A (S v) + b */
        float t[3] = {inst.T[0] - Tu[0], inst.T[1] - Tu[1], inst.T[2] - Tu[2]};
        float b[3]; for (int i = 0; i < 3; i++) b[i] = CRu[i][0] * t[0] + CRu[i][1] * t[1] + CRu[i][2] * t[2];
        { static const bool middbg2 = getenv("VPIX_MIDDBG") != NULL; static unsigned long nd = 0;   /* dev: where the high-priority models land in eye space */
          if (middbg2 && inst.prio >= 3000 && pass == 0 && nd++ % 60 == 0) rl("MIDDBG h=%u prio=%d phase=%d split=%d eye=(%.0f %.0f %.0f) polys=%u layers=%d hold=%d in_head=%d hf=%d camfwd=(%.2f %.2f %.2f) gamefwd=(%.2f %.2f %.2f)", inst.handle, inst.prio, phase, (int)split, b[0], b[1], b[2], (unsigned)m.p.size(), m.layers, (int)f.hold, (int)f.in_head, (int)f.head_fed.valid, camR[1][0], camR[1][1], camR[1][2], f.cam_R[1][0], f.cam_R[1][1], f.cam_R[1][2]); }
        float M[16] = {A[0][0] * inst.S[0], A[1][0] * inst.S[0], A[2][0] * inst.S[0], 0,
                       A[0][1] * inst.S[1], A[1][1] * inst.S[1], A[2][1] * inst.S[1], 0,
                       A[0][2] * inst.S[2], A[1][2] * inst.S[2], A[2][2] * inst.S[2], 0,
                       b[0], b[1], b[2], 1};
        glLoadMatrixf(M);
        /* stars (type 0xA model): one point each, depth-tested, unlit. PIX_SetTwinkleFrame is only ever called at load, so the twinkle runs on the frame count */
        if (m.stars) {
            if (pass != 0) continue;
            { static bool told = false; if (!told) { told = true; rl("stars drawn: h=%u %u points at (%.0f %.0f %.0f) f=%lu", inst.handle, (unsigned)(m.v.size() / 3), inst.T[0], inst.T[1], inst.T[2], f.frame); } }
            glPushAttrib(GL_ENABLE_BIT | GL_POINT_BIT | GL_CURRENT_BIT);
            glDisable(GL_TEXTURE_2D); glDisable(GL_FOG); glDisable(GL_LIGHTING); glDisable(GL_BLEND); glDisable(GL_CULL_FACE);
            glPointSize(2.f);
            glBegin(GL_POINTS);
            for (size_t i = 0, n = m.v.size() / 3; i < n; i++) {
                const uint32_t h = ((uint32_t)i * 2654435761u) ^ ((uint32_t)((f.frame + i * 13) / 12) * 40503u);
                const float g = 0.55f + 0.45f * (float)((h >> 11) & 255) / 255.f;
                glColor3f(g, g, g); glVertex3fv(&m.v[3 * i]);
            }
            glEnd();
            glPopAttrib();
            continue;
        }
        /* HIRES meshes (Phantom Freight museum, Bobby 10-28: "find a way to inject our hi res models ... mix our high res models with
           these low poly games"): 20-50k textured triangles. The path below hand-feeds every polygon every frame (CPU light, one
           glBegin each), fine for the card's few hundred, far too slow for these. Here the mesh is put in a GL display list once
           (smooth vertex normals, uv), then drawn with this same model matrix + one texture: depth-tested with the game's world
           and fogged like it, lit by GL with the fixed eye-space light (inst.lum = brightness: the museum's spotlight). */
        if (m.hires) {
            if (pass != 0) continue;
            Mesh &mm = const_cast<Mesh &>(m);
            Tex *tx = NULL; { auto ti = textures.find(m.p[0].tex); if (ti != textures.end()) tx = ti->second.get(); }
            if (tx && !tx->gl) { GLuint id; glGenTextures(1, &id); glBindTexture(GL_TEXTURE_2D, id);
                /* mipmaps built here level by level (2x2 averages; this GL is 1.1, GL_GENERATE_MIPMAP left the texture incomplete =
                   black): without them a 2048 texture seen from metres away shimmered into specks ("a few floating dots", 10-29) */
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, 0x812F /* GL_CLAMP_TO_EDGE */); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, 0x812F);
                std::vector<uint32_t> lv(tx->rgba); int lw = tx->w, lh = tx->h, level = 0;
                for (;;) {
                    glTexImage2D(GL_TEXTURE_2D, level, GL_RGBA, lw, lh, 0, GL_RGBA, GL_UNSIGNED_BYTE, lv.data());
                    if (lw == 1 && lh == 1) break;
                    const int nw = (std::max)(1, lw / 2), nh = (std::max)(1, lh / 2); std::vector<uint32_t> nx((size_t)nw * nh);
                    for (int y = 0; y < nh; y++) for (int x = 0; x < nw; x++) { uint32_t sum[4] = {0, 0, 0, 0};
                        for (int dy = 0; dy < 2; dy++) for (int dx = 0; dx < 2; dx++) { const uint32_t c = lv[(size_t)(std::min)(lh - 1, 2 * y + dy) * lw + (std::min)(lw - 1, 2 * x + dx)];
                            for (int k = 0; k < 4; k++) sum[k] += c >> (8 * k) & 255; }
                        nx[(size_t)y * nw + x] = (sum[0] / 4) | (sum[1] / 4) << 8 | (sum[2] / 4) << 16 | (sum[3] / 4) << 24; }
                    lv.swap(nx); lw = nw; lh = nh; level++;
                }
                tx->gl = id;
                const GLenum ge = glGetError(); rl("hires texture %08X %dx%d -> GL %u%s", m.p[0].tex, tx->w, tx->h, id, ge ? " ** GL error" : ""); }
            if (!mm.dl) {
                std::vector<float> vn(m.v.size(), 0.f);
                for (const Poly &p : m.p) for (int k = 0; k < p.n; k++) { vn[3 * p.idx[k]] += p.nx; vn[3 * p.idx[k] + 1] += p.ny; vn[3 * p.idx[k] + 2] += p.nz; }
                for (size_t i = 0; i + 2 < vn.size(); i += 3) { const float l = sqrtf(vn[i] * vn[i] + vn[i + 1] * vn[i + 1] + vn[i + 2] * vn[i + 2]); if (l > 1e-6f) { vn[i] /= l; vn[i + 1] /= l; vn[i + 2] /= l; } }
                mm.dl = glGenLists(1); glNewList(mm.dl, GL_COMPILE); glBegin(GL_TRIANGLES);
                for (const Poly &p : m.p) for (int k = 1; k + 1 < p.n; k++) { const int cs[3] = {0, k, k + 1};
                    for (int c : cs) { const uint32_t q = p.idx[c]; glNormal3fv(&vn[3 * q]);
                        if (p.tex) glTexCoord2f(p.uv[c][0], p.uv[c][1]);
                        else glColor3ub((GLubyte)(p.vcol[c] >> 16), (GLubyte)(p.vcol[c] >> 8), (GLubyte)p.vcol[c]);   /* vertex colours 0xRRGGBB */
                        glVertex3fv(&m.v[3 * q]); } }
                glEnd(); glEndList();
                rl("hires mesh %08X: %u polygons in a GL list", inst.handle, (unsigned)m.p.size());
            }
            const float lum = inst.bright ? 1.f : inst.lum;
            const float Lp[4] = {L[0], L[1], L[2], 0.f}, amb[4] = {0.42f * lum, 0.42f * lum, 0.42f * lum, 1.f}, dif[4] = {0.68f * lum, 0.68f * lum, 0.68f * lum, 1.f};
            glPushMatrix(); glLoadIdentity(); glLightfv(GL_LIGHT0, GL_POSITION, Lp); glPopMatrix();
            glLightfv(GL_LIGHT0, GL_AMBIENT, amb); glLightfv(GL_LIGHT0, GL_DIFFUSE, dif);
            const float g0[4] = {0, 0, 0, 1}; glLightModelfv(GL_LIGHT_MODEL_AMBIENT, g0); glLightModeli(GL_LIGHT_MODEL_TWO_SIDE, GL_TRUE);
            glEnable(GL_LIGHTING); glEnable(GL_LIGHT0); glEnable(GL_NORMALIZE); glEnable(GL_COLOR_MATERIAL); glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
            glColor4f(1, 1, 1, 1);
            if (!m.p[0].tex) tx = NULL;   /* vertex-coloured: the list carries the colours */
            /* statue (the ending's Lawn People, 10-29): no texture, one bold colour as the material; colour tracking off so a
               vertex-coloured list's own glColor calls don't paint over it */
            if (inst.statue) { tx = NULL; glDisable(GL_COLOR_MATERIAL);
                const float sc[4] = {(inst.statue >> 16 & 255) / 255.f, (inst.statue >> 8 & 255) / 255.f, (inst.statue & 255) / 255.f, 1.f};
                glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE, sc); }
            if (tx) { glEnable(GL_TEXTURE_2D); glBindTexture(GL_TEXTURE_2D, tx->gl); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE); }
            /* gloss (Bobby 10-29 "add gloss in game": the TRELLIS pods looked flat next to the glossy plastic in the photos): a white
               specular highlight added AFTER the texture (separate specular colour, GL 1.2's light-model switch, values written out as
               the build has 1.1 headers), so dark navy plastic gets a bright sheen instead of being washed grey */
            const bool shiny = inst.gloss > 0.f;
            if (shiny) { const float sp[4] = {inst.gloss * lum, inst.gloss * lum, inst.gloss * lum, 1.f}, ms[4] = {1, 1, 1, 1};
                glLightfv(GL_LIGHT0, GL_SPECULAR, sp); glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, ms); glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, 48.f);
                glLightModeli(0x81F8 /* GL_LIGHT_MODEL_COLOR_CONTROL */, 0x81FA /* GL_SEPARATE_SPECULAR_COLOR */);
                glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, GL_TRUE); }
            glCallList(mm.dl);
            if (shiny) { const float z4[4] = {0, 0, 0, 1}; glLightfv(GL_LIGHT0, GL_SPECULAR, z4); glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, z4);
                glLightModeli(0x81F8, 0x81F9 /* GL_SINGLE_COLOR */); glLightModeli(GL_LIGHT_MODEL_LOCAL_VIEWER, GL_FALSE); }
            glDisable(GL_TEXTURE_2D); glDisable(GL_LIGHTING); glDisable(GL_LIGHT0); glDisable(GL_NORMALIZE); glDisable(GL_COLOR_MATERIAL);
            continue;
        }
        const std::vector<uint32_t> *olist = NULL;      /* VPIX_CARD_ORDER: the octant list for this view */
        if (card_order) {
            /* the card picks the list by VIEW DIRECTION: the camera's forward axis in model space, negative x -> 1, y -> 2, z -> 4
               (second Zone trace 10-25: 15 of 15 visible models; camera POSITION was wrong for rooms, doors, rocks, the VR logo).
               The card only ever looked straight through its fixed screen; looking around (VR, desktop free look) an object off
               the view centre then got the wrong list (Bobby 10-25: looking back, the ship showed its inside). So: the line of sight
               from the eye to the model's box centre, which is the forward axis at the view centre; the eye inside the box (rooms,
               halls) keeps the forward axis. Model space from A = model -> GL eye rotation and b = model origin in eye space. */
            float cm[3];                                  /* eye in model space: S v = A^T (0 - b) */
            for (int i = 0; i < 3; i++) cm[i] = -(A[0][i] * b[0] + A[1][i] * b[1] + A[2][i] * b[2]) / (inst.S[i] != 0.f ? inst.S[i] : 1.f);
            bool inside = true; float d[3];
            for (int i = 0; i < 3; i++) {
                const float pad = 0.05f * (m.bmax[i] - m.bmin[i]);
                if (cm[i] < m.bmin[i] - pad || cm[i] > m.bmax[i] + pad) inside = false;
                d[i] = 0.5f * (m.bmin[i] + m.bmax[i]) - cm[i];
            }
            int o = 0;
            for (int i = 0; i < 3; i++) {
                const float fw = inside ? -A[2][i] * (inst.S[i] < 0.f ? -1.f : 1.f) : d[i];
                if (fw < 0.f) o |= 1 << i;
            }
            if (!m.oct[o].empty()) olist = &m.oct[o];
        }
        for (int layer = 0; layer < (card_order ? 1 : m.layers); layer++) {
            /* VPIX_NEAR_MODELS: the whole model counts 4 decal layers up (a separate model on the same plane as another's polygons:
               Zone's doorl/doorr against the room wall, Bobby 10-17 'this door flickers') */
            const int lay = layer + inst.near_bias;   /* near_bias = decal layers (4 by default, NearModels 'name^n') */
            if (lay && (decal_bias() > 0 || inst.near_bias)) {   /* VPIX_DECAL_BIAS: layer n drawn n * bias of its distance nearer */
                float Pl[16]; memcpy(Pl, proj, sizeof(Pl)); Pl[14] *= 1.f + (decal_bias() > 0 ? decal_bias() : 2e-5f) * lay;
                glMatrixMode(GL_PROJECTION); glLoadMatrixf(Pl); glMatrixMode(GL_MODELVIEW);
                glEnable(GL_POLYGON_OFFSET_FILL); glPolygonOffset(rev_z ? (float)lay : -(float)lay, 0.f);   /* + slope term */
            }
            else if (layer) { glEnable(GL_POLYGON_OFFSET_FILL); glPolygonOffset(rev_z ? 1.f : -1.f, rev_z ? 4.f : -4.f); }   /* toward the eye */
            const size_t npi = olist ? olist->size() : m.p.size();
            for (size_t pi = 0; pi < npi; pi++) {
                const Poly &p = olist ? m.p[(*olist)[pi]] : m.p[!card_order && zf_rev ? m.p.size() - 1 - pi : pi];
                if (!card_order && p.layer != layer) continue;
                if (inst.poly_select && p.sel && !(p.sel & inst.select)) continue;   /* VPIX_POLY_SELECT models: only the polygons the instance picks */
                bool trans = (((p.flags >> 24) == 0x68 || (mat28 && (p.flags >> 24) == 0x28)) && matalpha[p.flags & 31] < 1.f) || inst.glass;
                const bool snow_poly = (p.flags >> 24) == 0x68 && snow_slot(mattex[p.flags & 31]);
                if (snow_poly) trans = false;   /* the game's random opacity on this material: the card's snow is solid */
                if (!card_order && trans != (pass == 1)) continue;
                float ex = A[0][0] * p.nx + A[0][1] * p.ny + A[0][2] * p.nz;
                float ey = A[1][0] * p.nx + A[1][1] * p.ny + A[1][2] * p.nz;
                float ez = A[2][0] * p.nx + A[2][1] * p.ny + A[2][2] * p.nz;
                if (card_order && inst.headlock != 1) {
                    /* the card's back-face removal: every octant list holds ALL of a model's polygons (only the order differs), the
                       card drops the ones whose normal faces away from the eye (Bobby 10-25: crates, ship, doors, skin seen from inside) */
                    const float nn[3] = {p.nx / inst.S[0], p.ny / inst.S[1], p.nz / inst.S[2]};
                    if (nn[0] != 0.f || nn[1] != 0.f || nn[2] != 0.f) {
                        const float *v0 = &m.v[3 * p.idx[0]]; float e0[3], ne[3];
                        for (int i = 0; i < 3; i++) {
                            e0[i] = A[i][0] * v0[0] * inst.S[0] + A[i][1] * v0[1] * inst.S[1] + A[i][2] * v0[2] * inst.S[2] + b[i];
                            ne[i] = A[i][0] * nn[0] + A[i][1] * nn[1] + A[i][2] * nn[2];
                        }
                        if (ne[0] * e0[0] + ne[1] * e0[1] + ne[2] * e0[2] >= 0.f) { if (dbg_poly(inst.handle)) dbg_cnt[0]++; continue; }   /* eye behind the polygon's plane */
                    }
                }
                float lam;
                if (inst.headlock == 1 || p.tex || inst.bright) lam = 1.f;   /* sell messages: full colour; lit from within */
                else if (game_light && (p.flags >> 24) == 0x22) lam = 1.f;   /* type 0x22 = unlit on the card (Zone sight, building windows) */
                else if (game_light && tex_unlit && (p.flags >> 24) >= 0x60) lam = 1.f;   /* textured: texel colour as-is (VPIX_TEX_UNLIT, Missile Command's golden ground) */
                else if (game_light) {
                    /* the card's lighting: each game light = ambient + diffuse * (world normal . direction), summed, clamped.
                       World normal = R^T (n / S) (a scaled or mirrored instance bends / flips it) */
                    float ns[3] = {p.nx / inst.S[0], p.ny / inst.S[1], p.nz / inst.S[2]}, wn[3];
                    for (int i = 0; i < 3; i++) wn[i] = RmT[i][0] * ns[0] + RmT[i][1] * ns[1] + RmT[i][2] * ns[2];
                    float k = wn[0] * wn[0] + wn[1] * wn[1] + wn[2] * wn[2]; k = k > 1e-12f ? 1.f / sqrtf(k) : 0.f;
                    lam = 0.f;
                    for (int li = 0; li < n_lights_used; li++) {
                        if (light_mode == 3 && !(inst.light_mask >> li & 1)) continue;
                        const VPIX_Frame::Light &gl = f.lights[li];
                        float d = k * (wn[0] * Lw[li][0] + wn[1] * Lw[li][1] + wn[2] * Lw[li][2]); (void)gl;
                        lam += light_amb(li) + gl.diff * (light_abs ? fabsf(d) : (d > 0.f ? d : 0.f));
                    }
                    if (lam > 1.f) lam = 1.f;
                }
                else lam = 0.45f + 0.55f * fabsf(ex * L[0] + ey * L[1] + ez * L[2]);
                if (dbg_poly(inst.handle)) { dbg_cnt[1]++; dbg_lam[0] = (std::min)(dbg_lam[0], lam); dbg_lam[1] = (std::max)(dbg_lam[1], lam);
                    dbg_eye[0] = b[0]; dbg_eye[1] = b[1]; dbg_eye[2] = b[2]; dbg_slot = inst.slot; dbg_prio = inst.prio; }
                /* SU3000 textures are UNSHADED (GFX.DAT): full texel colour, so the cloud cards' sky background matches the sky */
                uint32_t top = p.flags >> 24, rgb;
                /* VPIX_ONE_SIDED models only (HLE: model file name match): type 0x22 drawn ONE-SIDED (the card's back-face removal): drawn only when its face
                   normal points away from the eye, the card's front-facing winding. Zone Hunter: the building windows (44 per
                   BUILDING.BIN, wound like their walls) and the VIRTUALITY logo's white visor quads, which sit on the blue disc faces
                   with the V + headset cut out: from the front the near quad is culled and the far one shows through the V, the
                   same from the back (Bobby 10-17: the back showed the whole white quad over the disc). */
                bool inside = false;                         /* mode 3: back side seen -> flat suit grey */
                if ((top == 0x22 && inst.one_sided) || inst.one_sided >= 2) {   /* 2: every polygon (VPIX_ONE_SIDED 'name*'), 3: 'name#' */
                    /* winding of the corners as placed in eye space (a mirrored instance flips it, as on the card's screen test) */
                    float ve[3][3];
                    for (int c = 0; c < 3; c++) { const float *v = &m.v[3 * p.idx[c]];
                        for (int i = 0; i < 3; i++) ve[c][i] = A[i][0] * v[0] * inst.S[0] + A[i][1] * v[1] * inst.S[1] + A[i][2] * v[2] * inst.S[2] + b[i]; }
                    float e1[3] = {ve[1][0] - ve[0][0], ve[1][1] - ve[0][1], ve[1][2] - ve[0][2]}, e2[3] = {ve[2][0] - ve[0][0], ve[2][1] - ve[0][1], ve[2][2] - ve[0][2]};
                    float cn[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
                    if (cn[0] * ve[0][0] + cn[1] * ve[0][1] + cn[2] * ve[0][2] <= 0.f) { if (inst.one_sided != 3) continue; inside = true; }
                }
                const TexSlot *ts = NULL; Tex *tx = NULL;
                if (p.tex) {                                 /* SU3000: own texture + per-corner uv */
                    auto ti = textures.find(p.tex);
                    if (ti != textures.end()) tx = ti->second.get();
                }
                else if (top >= 0x60) {
                    /* 0x78 = palette-textured: the low bits pick a model palette entry holding the texture
                       number, so one model can wear each instance's own face (Boxing) */
                    uint32_t tn = top == 0x78 ? inst.palw[p.flags & 15] & 0x3FF : p.flags & 0x3FF;
                    if (top == 0x68 && mattex[p.flags & 31] >= 0 && (!snow_on || snow_poly)) tn = (uint32_t)mattex[p.flags & 31];
                    if (inst.scared && top == 0x60) { if (tn == 0xB || tn == 0xC) tn = 0xD; else if (tn == 0xE) tn = 0xF; }   /* Pac-Man scared eyes / mouth */
                    if (texslot[tn].set) {
                        ts = &texslot[tn];
                        auto ti = textures.find(ts->handle);
                        if (ti != textures.end()) tx = ti->second.get();
                        if (snow_poly) tx = &snow_tex;
                    }
                }
                if (mat28 && top == 0x28) rgb = matcol[p.flags & 31];       /* PEARL: material colour (RGB like the palette) */
                else if (top == 0x28 || top == 0x38 || top == 0x30) {
                    rgb = inst.pal[p.flags & 15];
                    static const bool pal6 = getenv("VPIX_PAL6") && atoi(getenv("VPIX_PAL6"));   /* Olin's shelf rails 0F0500 = brown (see the Gouraud case) */
                    if (pal6 && rgb && !(rgb & 0xC0C0C0)) rgb = (rgb << 2) | ((rgb >> 4) & 0x030303);
                }
                else if (top >= 0x60) rgb = tx ? 0xFFFFFF : 0xB08C5A;     /* untextured fallback */
                else rgb = p.flags & 0xFFFFFF;
                if (inst.grime) {   /* VPIX_GRIME (Phantom Freight, Bobby 10-27: "dirty up the track wood and rail textures"): each polygon of the
                                       track a little darker or lighter (fixed per polygon) and pulled toward dirty brown; textures darkened too */
                    const uint32_t hh = (uint32_t)(((uintptr_t)&p) >> 3) * 2654435761u;
                    const float dk = 0.55f + 0.45f * ((hh >> 8) & 255) / 255.f;
                    lam *= dk;
                    if (!tx) { const float mix = 0.30f; int r = (int)((rgb >> 16 & 255) * (1 - mix) + 95 * mix), g = (int)((rgb >> 8 & 255) * (1 - mix) + 70 * mix), bb = (int)((rgb & 255) * (1 - mix) + 45 * mix);
                               rgb = (uint32_t)(r << 16 | g << 8 | bb); }
                }
                if (tx) {
                    if (!tx->gl) {
                        GLuint id; glGenTextures(1, &id); glBindTexture(GL_TEXTURE_2D, id);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
                        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tx->w, tx->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, tx->rgba.data());
                        tx->gl = id;
                    }
                    if (tx->dirty) {                         /* SU3000 video texture: new MPEG frame */
                        glBindTexture(GL_TEXTURE_2D, tx->gl);
                        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tx->w, tx->h, GL_RGBA, GL_UNSIGNED_BYTE, tx->rgba.data());
                        tx->dirty = false;
                    }
                    bool masked = ts && (ts->flags & 0x100000) != 0;
                    glEnable(GL_TEXTURE_2D); glBindTexture(GL_TEXTURE_2D, masked ? masked_gl(tx, ts->mask) : tx->gl);
                    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
                    /* soft alpha (Zero Hour's LASER.tga glow, 8888 alpha 0..251): blend it, no depth write - the alpha test drew it solid (Bobby 10-18) */
                    if (tx->soft && !masked && !trans) { glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); glDepthMask(GL_FALSE); glEnable(GL_ALPHA_TEST); glAlphaFunc(GL_GREATER, 0.01f); }
                    else if (masked || tx->cut) { glEnable(GL_ALPHA_TEST); glAlphaFunc(GL_GREATER, 0.5f); }
                }
                int ua = 0, va = 2;                          /* projection plane: XZ unless flagged */
                if (ts) { if (ts->flags & 0x20000) { ua = 0; va = 1; } else if (ts->flags & 0x80000) { ua = 1; va = 2; } }
                if (trans) { glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); glDepthMask(GL_FALSE); }
                /* VPIX_SEAL models (Zone rooms): base polygons get a 2nd pass as their outline, which fills the hairline cracks
                   where one polygon's edge meets another's corner (T-junction). Room5's door bevel showed the dark tunnel through
                   such cracks (Bobby 10-17, circled); the card's rasterizer did not leave them. */
                for (int sp = 0; sp < ((inst.seal && !layer && !trans) ? 2 : 1); sp++) {
                glBegin(sp ? GL_LINE_LOOP : GL_POLYGON);
                for (int k = 0; k < p.n; k++) {
                    /* flat/Gouraud/texel colours are 0xBBGGRR on this hardware; the palette is RGB */
                    uint32_t c = (top == 0x40 || top == 0x48) ? p.vcol[k] : rgb;
                    bool palc = top == 0x28 || top == 0x38 || top == 0x30;
                    /* Gouraud vertex words 0x20BBGGRR = colour; 0x18 (palette bit 0x08) = model palette
                       index in the low bits (Boxing's gloves take each boxer's colour) */
                    if ((top == 0x40 || top == 0x48) && (c >> 24 & 0x08)) {
                        c = inst.pal[c & 15]; palc = true;
                        /* VPIX_PAL6 (Olin Shotgun): palette colours that fit in 6 bits are VGA-style 0..63. The big-top tent (BIGTOP1, Gouraud
                           corners 0x18000000-3) is set to 2D2D2D / 2D0000 fading to 020202 / 020000: read as 8 bits the tent and shelves
                           went near black and the targets' black boards vanished into it; x4 = the bright red + white stripes of the
                           1990s footage (quickshot_isdn) and Bobby's early MallVR captures */
                        static const bool pal6 = getenv("VPIX_PAL6") && atoi(getenv("VPIX_PAL6"));
                        if (pal6 && c && !(c & 0xC0C0C0)) c = (c << 2) | ((c >> 4) & 0x030303);
                    }
                    if (!palc) c = ((c & 0xFF) << 16) | (c & 0xFF00) | ((c >> 16) & 0xFF);
                    if (inside) c = 0xB4B4B4;                /* kickW suit grey, unlit-looking */
                    float lv = lam;
                    if (game_light && (top == 0x40 || top == 0x48) && k < 4 && inst.headlock != 1) {
                        /* Gouraud: the card lights each corner by its vertex normal, two-sided (|n.L|) (reference pairs 10-25: unlit made
                           doors / suits too bright, one-sided made faces brown and the down-facing hall ceiling lights dark) */
                        const float *vn = p.vn[k];
                        if (vn[0] == 0.f && vn[1] == 0.f && vn[2] == 0.f) vn = &p.nx;   /* no vertex normals read (0x2000D): face normal */
                        float ns[3] = {vn[0] / inst.S[0], vn[1] / inst.S[1], vn[2] / inst.S[2]}, wn[3];
                        for (int i = 0; i < 3; i++) wn[i] = RmT[i][0] * ns[0] + RmT[i][1] * ns[1] + RmT[i][2] * ns[2];
                        float kk = wn[0] * wn[0] + wn[1] * wn[1] + wn[2] * wn[2]; kk = kk > 1e-12f ? 1.f / sqrtf(kk) : 0.f;
                        lv = 0.f;
                        for (int li = 0; li < n_lights_used; li++) { if (light_mode == 3 && !(inst.light_mask >> li & 1)) continue; const VPIX_Frame::Light &gl = f.lights[li];
                            lv += light_amb(li) + gl.diff * fabsf(kk * (wn[0] * Lw[li][0] + wn[1] * Lw[li][1] + wn[2] * Lw[li][2])); }
                        if (lv > 1.f) lv = 1.f;
                    }
                    glColor4f(((c >> 16) & 255) / 255.f * lv, ((c >> 8) & 255) / 255.f * lv, (c & 255) / 255.f * lv, inst.glass ? inst.glass / 255.f : trans ? matalpha[p.flags & 31] : 1.f);
                    const float *v = &m.v[3 * p.idx[k]];
                    if (tx && p.tex) glTexCoord2f(p.uv[k][0], p.uv[k][1]);
                    else if (tx) glTexCoord2f((v[ua] - ts->o[ua]) * ts->su / tx->w, (v[va] - ts->o[va]) * ts->sv / tx->h);
                    if (inst.ymove && fabsf(v[1] - inst.ymove_from) < 0.5f) { float vc[3] = {v[0], inst.ymove_to, v[2]}; glVertex3fv(vc); }   /* VPIX_MOVE_Y */
                    else if (v[1] < inst.ymin || v[1] > inst.ymax) { float vc[3] = {v[0], v[1] < inst.ymin ? inst.ymin : inst.ymax, v[2]}; glVertex3fv(vc); }   /* VPIX_CLAMP_Y trim */
                    else glVertex3fv(v);
                }
                glEnd();
                }
                if (trans) { glDisable(GL_BLEND); glDepthMask(GL_TRUE); }
                if (tx) { glDisable(GL_TEXTURE_2D); glDisable(GL_ALPHA_TEST); if (tx->soft && !trans) { glDisable(GL_BLEND); glDepthMask(GL_TRUE); } }
            }
            if (layer || inst.near_bias) glDisable(GL_POLYGON_OFFSET_FILL);
            if ((layer && decal_bias() > 0) || inst.near_bias) { glMatrixMode(GL_PROJECTION); glLoadMatrixf(proj); glMatrixMode(GL_MODELVIEW); }
        }
    }
    glDepthMask(GL_TRUE);
    if (any_top) { glDepthFunc(depth_fn); glDepthRange(0.0, 1.0); }   /* VPIX_ON_TOP pass done */
    }   /* phase */
    if (f.aim_beam) {                                           /* see-through red aim beam, 30 m, world space */
        float t[3] = {-camT[0], -camT[1], -camT[2]}, b[3];
        for (int i = 0; i < 3; i++) b[i] = CRv[i][0] * t[0] + CRv[i][1] * t[1] + CRv[i][2] * t[2];
        float M[16] = {CRv[0][0], CRv[1][0], CRv[2][0], 0, CRv[0][1], CRv[1][1], CRv[2][1], 0, CRv[0][2], CRv[1][2], CRv[2][2], 0, b[0], b[1], b[2], 1};
        glLoadMatrixf(M);
        glDisable(GL_FOG); glDisable(GL_TEXTURE_2D); glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); glDepthMask(GL_FALSE);
        const float L = 30000.f, *o = f.aim_o, *d = f.aim_d;
        glLineWidth(4.f); glBegin(GL_LINES);
        glColor4f(1.f, 0.15f, 0.1f, 0.55f); glVertex3f(o[0], o[1], o[2]);
        glColor4f(1.f, 0.15f, 0.1f, 0.05f); glVertex3f(o[0] + d[0] * L, o[1] + d[1] * L, o[2] + d[2] * L);
        glEnd(); glLineWidth(1.f);
        glDisable(GL_BLEND); glDepthMask(GL_TRUE);
    }
}

static void upload(Tex *tx, bool nearest) {
    if (tx->gl) return;
    GLuint id; glGenTextures(1, &id); glBindTexture(GL_TEXTURE_2D, id);
    GLint f = nearest ? GL_NEAREST : GL_LINEAR;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, f); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, f);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, nearest ? GL_CLAMP : GL_REPEAT); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, nearest ? GL_CLAMP : GL_REPEAT);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, tx->w, tx->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, tx->rgba.data());
    tx->gl = id;
}

/* PIX_DrawStatic (frame.static_tex): the game's own 'TV static' screen, e.g. Dactyl Nightmare 2 while it loads. The noise texture
   (elect.tex) fills the 2D panel, repeated at one texel per screen pixel, shifted by the call's two random words every frame. */
static void draw_static(const VPIX_Frame &f, const float proj[16]) {
    /* only on frames with nothing else in them: Dactyl Nightmare 1 calls it every frame of play and attract (GRAPH_update), yet the
       arcade footage (promo_videos/dactly_isdn.mp4) shows a black sky - a rendered scene replaced it on the card. It showed only
       while a game drew nothing (DN2's load); drawn over DAC's scene it covered everything (Bobby 10-24) */
    if (!f.static_tex || !f.inst.empty() || !f.blits.empty() || flic_on) return;
    auto it = textures.find(f.static_tex);
    if (it == textures.end() || !it->second || it->second->w <= 0) return;
    Tex *t = it->second.get(); upload(t, false);
    glMatrixMode(GL_PROJECTION); glLoadMatrixf(proj);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND);
    glEnable(GL_TEXTURE_2D); glBindTexture(GL_TEXTURE_2D, t->gl);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE); glColor4f(1, 1, 1, 1);
    const float z = -1000.f, tx_ = -z * tanf(f.fov_deg * 3.14159265f / 360.f), ty_ = tx_ / screen_aspect;
    const float wx = (f.static_w ? f.static_w : t->w), wy = (f.static_h ? f.static_h : t->h);
    const float u0 = (float)(f.static_rx % (unsigned)wx) / t->w, v0 = (float)(f.static_ry % (unsigned)wy) / t->h;
    const float u1 = u0 + screen_w / t->w, v1 = v0 + screen_h / t->h;
    glBegin(GL_QUADS);
    glTexCoord2f(u0, v0); glVertex3f(-tx_, -ty_, z); glTexCoord2f(u1, v0); glVertex3f(tx_, -ty_, z);
    glTexCoord2f(u1, v1); glVertex3f(tx_, ty_, z); glTexCoord2f(u0, v1); glVertex3f(-tx_, ty_, z);
    glEnd();
    glDisable(GL_TEXTURE_2D); glEnable(GL_DEPTH_TEST);
}

/* The 2D layer, drawn in eye space as a panel filling the game's original field of view
   (the Visette overlaid it on the 3D image). proj = this eye's projection. */
static GLuint draw_rtt(const VPIX_Frame &f, int w, int h);
static void draw_blits(const VPIX_Frame &f, const float proj[16], bool backdrop, bool mid) {
    glDisable(GL_FOG);
    if (f.blits.empty()) return;
    GLuint rtt_tex = 0;   /* VPIX_RTT3K: the view drawn into its picture first (once per frame), then pasted like the game's bitmaps */
    for (const VPIX_Blit &b : f.blits) if (b.handle == VPIX_RTT_HANDLE && b.backdrop == backdrop && b.mid == mid) { rtt_tex = draw_rtt(f, b.sw, b.sh); break; }
    glMatrixMode(GL_PROJECTION); glLoadMatrixf(proj);
    glMatrixMode(GL_MODELVIEW); if (panel_world_on) glLoadMatrixf(panel_mv); else glLoadIdentity();   /* VPIX_PANEL_WORLD */
    glDisable(GL_DEPTH_TEST);
    if (hud_stereo_m() > 0.f) glTranslatef(hud_off[0], hud_off[1], hud_off[2]);   /* VPIX_HUD_STEREO: from the head, not the eye */
    glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glEnable(GL_TEXTURE_2D); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    const float z = hud_stereo_m() > 0.f ? -hud_stereo_m() * 1000.f * world_scale : -1000.f;   /* beyond the near plane (20); VPIX_HUD_STEREO: the layer's distance */
    float tx_ = -z * tanf(f.fov_deg * 3.14159265f / 360.f), ty_ = tx_ / screen_aspect;   /* PAL pixels aren't square: shown 4:3 */
    /* VPIX_HUD_SCALE=<0..1> (games.ps1 HudScale, Pac-Man, VR only): the panel spans the game's whole field of view, which puts the
       HUD out at the headset's lens edges ('the HUD isn't scaled right ... kind of off-screen', bug list 10-24): shrink it toward
       the centre. Backdrops (full-screen pictures under the scene) keep the full size. */
    static const float hud_sc = getenv("VPIX_HUD_SCALE") ? (float)atof(getenv("VPIX_HUD_SCALE")) : 1.f;
    if (!backdrop && vrsys && hud_sc > 0.f && hud_sc < 1.f) { tx_ *= hud_sc; ty_ *= hud_sc; }
    /* VPIX_BLIT_NUDGE="dx,dy" (games.ps1 BlitNudge, screen pixels, + = right / down): Missile Command draws its 16x16 sight at
       (167,115) = centre (175,123), a pixel up-left of the 3D centre (176,124), and its laser beams end ~55 units under the
       centre line: the shots sat 'a hair' under the sight (Bobby 10-17). */
    static float nud[2] = {0, 0}; static bool nrd = false;
    if (!nrd) { nrd = true; const char *e = getenv("VPIX_BLIT_NUDGE"); if (e && *e) sscanf(e, "%f,%f", &nud[0], &nud[1]); }
    glTranslatef(nud[0] / screen_w * 2 * tx_, -nud[1] / screen_h * 2 * ty_, 0);
    for (const VPIX_Blit &b : f.blits) {
        if (b.world || b.backdrop != backdrop || b.mid != mid) continue;   /* VPIX_BLIT_PRIORITY: backdrops go under the 3D scene; mid: between models (draw_scene) */
        static Tex rtt_t;   /* stands in for the picture: its size = the pasted rectangle, the whole texture */
        Tex *t;
        if (b.handle == VPIX_RTT_HANDLE) {
            if (!rtt_tex) continue;
            rtt_t.w = b.sx + b.sw; rtt_t.h = b.sy + b.sh; t = &rtt_t;
            glBindTexture(GL_TEXTURE_2D, rtt_tex);
        } else {
        auto it = bitmaps.find(b.handle);
        if (it == bitmaps.end()) continue;
        t = it->second.get();
        glBindTexture(GL_TEXTURE_2D, bitmap_gl(t, b.key));
        }
        if (t->clear0 && b.pal0[0] >= 0.f && !b.glyph) glColor4f(b.pal0[0], b.pal0[1], b.pal0[2], b.alpha);   /* 4-shade bitmap: slot colour 0 */
        else if (t->mono || t->raw.empty() || b.glyph) glColor4f(b.tint[0], b.tint[1], b.tint[2], b.alpha); else glColor4f(1, 1, 1, b.alpha);   /* raw empty = SU3000 RGBA bitmap (tint +1DC) */
        /* screen y runs top-down; source rect is measured from the bitmap's top row; texture row 0 = bottom */
        float u0 = (float)b.sx / t->w, u1 = (float)(b.sx + b.sw) / t->w;
        float v1 = 1.f - (float)b.sy / t->h, v0 = 1.f - (float)(b.sy + b.sh) / t->h;
        /* clip to the visible screen: the card drew nothing past its bottom edge, and games park
           sprites there (Ghost Train's start-prompt letters wait at y 268 before flying up) */
        float dh = b.dh, bot = (std::min)(screen_h, clip_h > 0 ? clip_h : screen_h);
        if (b.y >= bot) continue;
        if (b.y + dh > bot) { v0 += (v1 - v0) * (b.y + dh - bot) / dh; dh = bot - b.y; }
        float x0 = (b.x / screen_w * 2 - 1) * tx_, x1 = ((b.x + b.dw) / screen_w * 2 - 1) * tx_;
        float y1 = (1 - b.y / screen_h * 2) * ty_, y0 = (1 - (b.y + dh) / screen_h * 2) * ty_;
        glBegin(GL_QUADS);
        if (b.grad) {                                    /* colour pair: top row tint, bottom row tint2 (clipped bottom: in between) */
            const float k = b.dh > 0.f ? dh / b.dh : 1.f; float cb[3];
            for (int c = 0; c < 3; c++) cb[c] = b.tint[c] + (b.tint2[c] - b.tint[c]) * k;
            glColor4f(cb[0], cb[1], cb[2], b.alpha); glTexCoord2f(u0, v0); glVertex3f(x0, y0, z); glTexCoord2f(u1, v0); glVertex3f(x1, y0, z);
            glColor4f(b.tint[0], b.tint[1], b.tint[2], b.alpha); glTexCoord2f(u1, v1); glVertex3f(x1, y1, z); glTexCoord2f(u0, v1); glVertex3f(x0, y1, z);
        } else {
        glTexCoord2f(u0, v0); glVertex3f(x0, y0, z); glTexCoord2f(u1, v0); glVertex3f(x1, y0, z);
        glTexCoord2f(u1, v1); glVertex3f(x1, y1, z); glTexCoord2f(u0, v1); glVertex3f(x0, y1, z);
        }
        glEnd();
    }
    glDisable(GL_TEXTURE_2D);
    if (!backdrop && !mid && !f.lines.empty()) {   /* PIX_DrawLine over the bitmaps (Sea Diving's air needle), ~1 screen pixel wide */
        GLint vp[4]; glGetIntegerv(GL_VIEWPORT, vp);
        glLineWidth((std::max)(1.f, (float)vp[3] / screen_h));
        glBegin(GL_LINES);
        for (const VPIX_Frame::Line &l : f.lines) {
            glColor4f(l.rgb[0] / 255.f, l.rgb[1] / 255.f, l.rgb[2] / 255.f, 1.f);
            glVertex3f((l.x0 / screen_w * 2 - 1) * tx_, (1 - l.y0 / screen_h * 2) * ty_, z);
            glVertex3f((l.x1 / screen_w * 2 - 1) * tx_, (1 - l.y1 / screen_h * 2) * ty_, z);
        }
        glEnd(); glLineWidth(1.f);
    }
    glDisable(GL_BLEND); glEnable(GL_DEPTH_TEST);
}

/* VPIX_DESK_DOT=1 (run_su3k.sh: Total Recoil in a window): a small sight at the screen centre. The trap game has no crosshair
   (CROSS_create only for game_type 1, the carnival) - on the pod you sighted down the barrel; in a window the gun = the view axis. */
static void draw_desk_dot(const VPIX_Frame &f, const float proj[16]) {
    static const bool on = getenv("VPIX_DESK_DOT") && atoi(getenv("VPIX_DESK_DOT"));
    if (!on) return;
    glMatrixMode(GL_PROJECTION); glLoadMatrixf(proj);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glDisable(GL_DEPTH_TEST); glDisable(GL_TEXTURE_2D); glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    const float z = -1000.f, t = -z * tanf(f.fov_deg * 3.14159265f / 360.f), r = t * 0.012f, g = t * 0.004f;
    glLineWidth(2.f);
    for (int pass = 0; pass < 2; pass++) {           /* dark outline, then the light cross */
        if (pass == 0) { glColor4f(0, 0, 0, 0.6f); glLineWidth(4.f); } else { glColor4f(1, 0.85f, 0.2f, 0.9f); glLineWidth(2.f); }
        glBegin(GL_LINES);
        glVertex3f(-r, 0, z); glVertex3f(-g, 0, z); glVertex3f(g, 0, z); glVertex3f(r, 0, z);
        glVertex3f(0, -r, z); glVertex3f(0, -g, z); glVertex3f(0, g, z); glVertex3f(0, r, z);
        glEnd();
    }
    glLineWidth(1.f); glDisable(GL_BLEND); glEnable(GL_DEPTH_TEST);
}

/* the FLIC video layer, same 2D panel space as the bitmaps */
static void draw_flic(const VPIX_Frame &f, const float proj[16]) {
    if (!flic_on || flic_w <= 0) return;
    if (!flic_gl) { glGenTextures(1, &flic_gl); }
    glBindTexture(GL_TEXTURE_2D, flic_gl);
    if (flic_dirty) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, flic_w, flic_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, flic_px.data());
        flic_dirty = false;
    }
    glMatrixMode(GL_PROJECTION); glLoadMatrixf(proj);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glDisable(GL_DEPTH_TEST); glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glEnable(GL_TEXTURE_2D); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE); glColor4f(1, 1, 1, 1);
    const float z = -1000.f;
    float tx_ = -z * tanf(f.fov_deg * 3.14159265f / 360.f), ty_ = tx_ / screen_aspect;
    /* VPIX_FLIC_CENTRE (Pac-Man): the board movie fills the whole screen behind the texts, no blue border */
    static const bool fill = getenv("VPIX_FLIC_CENTRE") && atoi(getenv("VPIX_FLIC_CENTRE"));
    float fx = fill ? 0.f : (float)flic_x, fy = fill ? 0.f : (float)flic_y, fw = fill ? screen_w : (float)flic_w, fh = fill ? screen_h : (float)flic_h;
    float x0 = (fx / screen_w * 2 - 1) * tx_, x1 = ((fx + fw) / screen_w * 2 - 1) * tx_;
    float y0 = (1 - fy / screen_h * 2) * ty_, y1 = (1 - (fy + fh) / screen_h * 2) * ty_;   /* row 0 = top */
    glBegin(GL_QUADS);
    glTexCoord2f(0, 0); glVertex3f(x0, y0, z); glTexCoord2f(1, 0); glVertex3f(x1, y0, z);
    glTexCoord2f(1, 1); glVertex3f(x1, y1, z); glTexCoord2f(0, 1); glVertex3f(x0, y1, z);
    glEnd();
    glDisable(GL_TEXTURE_2D); glDisable(GL_BLEND); glEnable(GL_DEPTH_TEST);
}

/* Studio splash: a head-locked card over whatever is showing for the first SPLASH_SECS
   seconds of the session, fading out over the last one. */
static const double SPLASH_SECS = 0.0;   /* off until the splash art is made; 5.0 to show it */
static GLuint splash_gl = 0;
/* VPIX_REF (reference mode, desktop window): LeonG-ZA's emulated PIX 1000 draws the same frames from the game's real calls.
   Hold X = the card's own picture instead of ours (flip to see every difference); P = save both pictures of this moment as
   <log>_refNNN_ours.ppm / _card.ppm. The card picture is cropped to the game's screen (VPIX_REF_W x VPIX_SCREEN_H, default
   352 x 288) and shown 4:3 across the window width, like our view (horizontal field of view across the width). */
static void write_ppm(const char *path, const uint8_t *rgb, int w, int h) {
    FILE *f = fopen(path, "wb"); if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h); fwrite(rgb, 1, (size_t)w * h * 3, f); fclose(f);
}
#ifdef _WIN32
static bool ref_focus() { DWORD pid = 0; GetWindowThreadProcessId(GetForegroundWindow(), &pid); return pid == GetCurrentProcessId(); }
#else /* added by Devil Master */
static bool ref_focus() { return true; }
#endif
static void draw_ref_view(int ww, int wh) {
    static const std::string log_base = getenv("VPIX_LOG") ? getenv("VPIX_LOG") : "vpix";
    static const bool on = getenv("VPIX_REF") && atoi(getenv("VPIX_REF"));
    if (!on || ww <= 0 || wh <= 0) return;
    static std::vector<uint32_t> px; static unsigned pw = 0, ph = 0, serial = 0, up_serial = ~0u; static GLuint tex = 0;
    if (!SU2000_Picture(px, pw, ph, serial) || !pw) return;
    static const unsigned cw0 = getenv("VPIX_REF_W") ? (unsigned)atoi(getenv("VPIX_REF_W")) : 352;
    static const unsigned ch0 = getenv("VPIX_SCREEN_H") ? (unsigned)atoi(getenv("VPIX_SCREEN_H")) : 288;
    const unsigned cw = (std::min)(cw0, pw), ch = (std::min)(ch0, ph);
    static bool pw_down = false; bool p_now = (GetAsyncKeyState('P') & 0x8000) != 0 && ref_focus();
    {   /* VPIX_REF_AUTOPAIR=<s>: also save a pair every s seconds (unattended runs) */
        static const double ap = getenv("VPIX_REF_AUTOPAIR") ? atof(getenv("VPIX_REF_AUTOPAIR")) : 0; static ULONGLONG next_ap = GetTickCount64() + 5000;
        if (ap > 0 && GetTickCount64() >= next_ap) { next_ap = GetTickCount64() + (ULONGLONG)(ap * 1000); pw_down = false; p_now = true; }
    }
    if (p_now && !pw_down) {
        static int no = 0; char path[600];
        std::vector<uint8_t> ours((size_t)ww * wh * 3), flip((size_t)ww * wh * 3);
        glPixelStorei(GL_PACK_ALIGNMENT, 1); glReadPixels(0, 0, ww, wh, GL_RGB, GL_UNSIGNED_BYTE, ours.data());
        for (int y = 0; y < wh; y++) memcpy(&flip[(size_t)y * ww * 3], &ours[(size_t)(wh - 1 - y) * ww * 3], (size_t)ww * 3);
        snprintf(path, sizeof(path), "%s_ref%03d_ours.ppm", log_base.c_str(), no); write_ppm(path, flip.data(), ww, wh);
        std::vector<uint8_t> card((size_t)cw * ch * 3);
        for (unsigned y = 0; y < ch; y++) for (unsigned x = 0; x < cw; x++) { uint32_t p = px[(size_t)y * pw + x]; uint8_t *d = &card[((size_t)y * cw + x) * 3]; d[0] = p >> 16; d[1] = p >> 8; d[2] = (uint8_t)p; }
        snprintf(path, sizeof(path), "%s_ref%03d_card.ppm", log_base.c_str(), no); write_ppm(path, card.data(), (int)cw, (int)ch);
        rl("reference pair %d saved (card %ux%u of %ux%u, frame seq %u) at %lld", no, cw, ch, pw, ph, serial, (long long)time(NULL)); no++;
    }
    pw_down = p_now;
    if (!((GetAsyncKeyState('X') & 0x8000) && ref_focus())) return;
    if (!tex) glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    if (up_serial != serial) {
        glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)pw); glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB8, (GLsizei)cw, (GLsizei)ch, 0, 0x80E1 /* GL_BGRA */, GL_UNSIGNED_BYTE, px.data());
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        up_serial = serial;
    }
    glViewport(0, 0, ww, wh); glDisable(GL_DEPTH_TEST); glDisable(GL_BLEND); glDisable(GL_ALPHA_TEST);
    glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    const float hh = (float)ww * 0.75f / wh;               /* 4:3 picture across the full width, centred */
    glEnable(GL_TEXTURE_2D); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    glBegin(GL_QUADS);
    glTexCoord2f(0, 1); glVertex2f(-1, -hh); glTexCoord2f(1, 1); glVertex2f(1, -hh);
    glTexCoord2f(1, 0); glVertex2f(1, hh); glTexCoord2f(0, 0); glVertex2f(-1, hh);
    glEnd();
    glDisable(GL_TEXTURE_2D);
}

static void draw_splash(const float proj[16], float alpha) {
    if (alpha <= 0.f) return;
    if (!splash_gl) {
        glGenTextures(1, &splash_gl); glBindTexture(GL_TEXTURE_2D, splash_gl);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, VPIX_SPLASH_W, VPIX_SPLASH_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, VPIX_SPLASH_RGBA);
    }
    glMatrixMode(GL_PROJECTION); glLoadMatrixf(proj);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glDisable(GL_DEPTH_TEST); glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glEnable(GL_TEXTURE_2D); glBindTexture(GL_TEXTURE_2D, splash_gl);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE); glColor4f(1, 1, 1, alpha);
    const float z = -1000.f, hw = 380.f, hh = hw * VPIX_SPLASH_H / VPIX_SPLASH_W;   /* ~42 degrees wide */
    glBegin(GL_QUADS);                             /* texture rows are top-down */
    glTexCoord2f(0, 1); glVertex3f(-hw, -hh, z); glTexCoord2f(1, 1); glVertex3f(hw, -hh, z);
    glTexCoord2f(1, 0); glVertex3f(hw, hh, z); glTexCoord2f(0, 0); glVertex3f(-hw, hh, z);
    glEnd();
    glDisable(GL_TEXTURE_2D); glDisable(GL_BLEND); glEnable(GL_DEPTH_TEST);
}

/* World-space sprites (flag 0x20): camera-facing quads at the slot position, depth tested.
   Call with the same camera as draw_scene. */
static void draw_sprites(const VPIX_Frame &f, const float camR[3][3], const float camT[3], int which) {
    /* which: 0 = all (with mid bitmaps: only those above the split), 1 = only those at or below the split */
    int32_t sp; const bool split = mid_split(f, sp);
    if (which == 1 && !split) return;
    const GLboolean fog_on0 = glIsEnabled(GL_FOG);   /* b.nofog sprites switch it off for themselves */
    if (which == 2) glDepthFunc(GL_ALWAYS);   /* top sprites: over everything, the 2D layer included */
    if (which == 2) { bool anyt = false; for (const VPIX_Blit &b : f.blits) anyt |= b.world && b.top; if (!anyt) return; }
    auto pick = [&](const VPIX_Blit &b) { return b.world && (which == 2 ? b.top : !b.top && (!split || ((b.prio <= sp) == (which == 1)))); };
    bool any = false;
    for (const VPIX_Blit &b : f.blits) any |= pick(b);
    if (!any) return;
    static const float C[3][3] = {{1, 0, 0}, {0, 0, 1}, {0, -1, 0}};
    float CRv[3][3]; mat_mul3(C, camR, CRv);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glEnable(GL_ALPHA_TEST); glAlphaFunc(GL_GREATER, 0.01f);
    glEnable(GL_TEXTURE_2D); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    {   /* VPIX_CARD_ORDER: world sprites carry the highest priorities (Olin Shotgun's score digits 498-504) and the card painted them last
           over the 3D, no depth test (Bobby 10-25: score behind the white cards) */
        static const bool card_order = getenv("VPIX_CARD_ORDER") && atoi(getenv("VPIX_CARD_ORDER"));
        static const bool card_depth = getenv("VPIX_CARD_DEPTH") && atoi(getenv("VPIX_CARD_DEPTH"));
        /* VPIX_SPRITE_CARD (Olin Shotgun): only this sprite part of the card rules, in the normal build (Bobby 10-27: score digits behind
           their cards, the stopwatch shows no countdown number - both world sprites a few units BEHIND the sprite they belong on) */
        static const bool sprite_card = getenv("VPIX_SPRITE_CARD") && atoi(getenv("VPIX_SPRITE_CARD"));
        if ((card_order || sprite_card) && !card_depth) glDepthFunc(GL_ALWAYS);
    }
    for (const VPIX_Blit &b : f.blits) {
        if (!pick(b)) continue;
        auto it = bitmaps.find(b.handle);
        if (it == bitmaps.end()) continue;
        Tex *t = it->second.get();
        glBindTexture(GL_TEXTURE_2D, bitmap_gl(t, b.key));
        /* glyph colour as in draw_blits: Ghost Train's 3D initials letters come in pairs, the second 100 units behind and
           below in black = drop shadow (it drew white: a doubled letter, Bobby 10-24) */
        if (t->clear0 && b.pal0[0] >= 0.f && !b.glyph) glColor4f(b.pal0[0], b.pal0[1], b.pal0[2], b.alpha);   /* 4-shade bitmap: slot colour 0 */
        else if (t->mono || t->raw.empty() || b.glyph) glColor4f(b.tint[0], b.tint[1], b.tint[2], b.alpha); else glColor4f(1, 1, 1, b.alpha);
        /* glyphs test depth against the 3D but don't write it: the card drew a pair by priority (letter 350 over shadow 349).
           Olin Shotgun's blue bottle numbers sit 10-30 units BEHIND their black shadow, so the shadow's depth hid them
           (Bobby: numbers missing). Shadows come first in the list (GlyphColour partition), the letter paints over. */
        /* MallVR's own soft effects (handles 0x7FFD0000-0x7FFD00FF: smoke, glows, beams, sparks, sky flyers) never write depth: their faint
           edges hid the monster targets behind them in a wavy pattern (Bobby 10-27) */
        glDepthMask((b.glyph || (b.handle >= 0x7FFD0000u && b.handle < 0x7FFD0100u)) ? GL_FALSE : GL_TRUE);
        if (b.nofog) glDisable(GL_FOG); else if (fog_on0) glEnable(GL_FOG);
        float d[3] = {b.pos[0] - camT[0], b.pos[1] - camT[1], b.pos[2] - camT[2]}, e[3];
        for (int i = 0; i < 3; i++) e[i] = CRv[i][0] * d[0] + CRv[i][1] * d[1] + CRv[i][2] * d[2];   /* eye space */
        /* the pivot is measured from the bitmap's top-left, y DOWN (screen style): Shoot For Loot's 'shoot me' robot (SH00-19, 2298 x 3000,
           pivot 1149, 3000 = bottom centre) stands on its spot. Measured up, it hung 3000 units under the floor (Bobby 10-17: invisible,
           the gun still locked on). Every other game's sprites pivot at the centre, unchanged. */
        float ss = 1.f;
        if (b.screen_size) { float Pm[16]; glGetFloatv(GL_PROJECTION_MATRIX, Pm); ss = 2.f * fabsf(e[2]) / (Pm[0] * 352.f); }
        /* Missile Command's moons (mid world sprites, painted after the sky, no depth): brought near inside the far plane, same size on screen */
        if (b.mid) { glDisable(GL_DEPTH_TEST); if (e[2] < -1000.f) { ss = -1000.f / e[2]; for (int i = 0; i < 3; i++) e[i] *= ss; } }
        float x0 = e[0] - ss * b.pivot[0], x1 = x0 + ss * b.dw, y1 = e[1] + ss * b.pivot[1], y0 = y1 - ss * b.dh;
        float u0 = (float)b.sx / t->w, u1 = (float)(b.sx + b.sw) / t->w;
        float v1 = 1.f - (float)b.sy / t->h, v0 = 1.f - (float)(b.sy + b.sh) / t->h;
        glBegin(GL_QUADS);
        if (b.grad) glColor4f(b.tint2[0], b.tint2[1], b.tint2[2], b.alpha);   /* colour pair: bottom row tint2, top row tint */
        glTexCoord2f(u0, v0); glVertex3f(x0, y0, e[2]); glTexCoord2f(u1, v0); glVertex3f(x1, y0, e[2]);
        if (b.grad) glColor4f(b.tint[0], b.tint[1], b.tint[2], b.alpha);
        glTexCoord2f(u1, v1); glVertex3f(x1, y1, e[2]); glTexCoord2f(u0, v1); glVertex3f(x0, y1, e[2]);
        glEnd();
    }
    glDepthMask(GL_TRUE);
    glDisable(GL_TEXTURE_2D); glDisable(GL_BLEND); glDisable(GL_ALPHA_TEST);
}

/* VPIX_DEPTH_FIX (games.ps1 DepthFix): depth precision. The default is near 20 / far 400000 into a 24-bit
   fixed-point depth buffer: the depth step at distance z is ~z^2 / (20 * 2^24) units (1.2 units at 20000,
   7.5 at 50000), so surfaces a few units apart (raised decals on the floors, Dactyl's feet/head details,
   the game's 0.5-5 unit "stickers") z-fight in the distance. With the flag: reversed Z (glClipControl
   0..1, depth = near / distance, GL_GEQUAL, cleared to 0), an infinite far plane and a 32-bit float depth
   buffer for every 3D pass (eyes, spectator, and the desktop window through its own FBO): ~2^-23 relative
   precision at every distance (0.005 units at 40000). Without glClipControl it falls back to a near plane
   of 60 units (3x the precision; the own gun stays well beyond 32 mm). */
static bool depth_fix() { static const bool d = getenv("VPIX_DEPTH_FIX") && atoi(getenv("VPIX_DEPTH_FIX")); return d; }
/* standard GL projection -> reversed-Z infinite (clip z = near, w = -z_eye): depth 1 at the near plane, 0 at infinity */
static void rev_proj(float P[16]) { if (rev_z) { P[10] = 0; P[14] = z_near; } }
static void frustum(float fov_deg, float aspect, float out[16]) {
    float zn = z_near, zf = 400000.f;
    float hx = zn * tanf(fov_deg * 3.14159265f / 360.f), hy = hx / aspect;
    memset(out, 0, 64);
    out[0] = zn / hx; out[5] = zn / hy; out[10] = -(zf + zn) / (zf - zn); out[11] = -1; out[14] = -2 * zf * zn / (zf - zn);
    rev_proj(out);
}

#ifdef _WIN32
LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_SIZE) { win_w = LOWORD(l); win_h = HIWORD(l); return 0; }
    if (m == WM_CLOSE) { ShowWindow(h, SW_MINIMIZE); return 0; }   /* closing is DOSBox-X's job */
    return DefWindowProc(h, m, w, l);
}
#endif

static void save_bmp(const char *path, int fw = 0, int fh = 0) {   /* fw > 0: the bound framebuffer object (a VR eye) */
    int w = (fw > 0 ? fw : win_w) & ~3, h = fh > 0 ? fh : win_h;
    if (w <= 0 || h <= 0) return;
    std::vector<uint8_t> px((size_t)w * h * 3);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadBuffer(fw > 0 ? 0x8CE0 /* GL_COLOR_ATTACHMENT0 */ : GL_BACK);
    glReadPixels(0, 0, w, h, GL_BGR_EXT, GL_UNSIGNED_BYTE, px.data());
    FILE *f = fopen(path, "wb"); if (!f) return;
    uint32_t sz = 54 + (uint32_t)px.size();
    uint8_t hd[54] = {'B', 'M'}; memcpy(hd + 2, &sz, 4); hd[10] = 54; hd[14] = 40;
    memcpy(hd + 18, &w, 4); memcpy(hd + 22, &h, 4); hd[26] = 1; hd[28] = 24;
    fwrite(hd, 1, 54, f); fwrite(px.data(), 1, px.size(), f); fclose(f);
}

/* VPIX_ZFIGHT=<base path> (dev, desktop window with DepthFix): every 5 s draw the 3D scene twice, the second
   time with every model and polygon in reverse order and the camera nudged 0.05 units. Surfaces that are
   properly in front of each other look the same; z-fighting pixels (equal or rounding-close depths) flip.
   Logs "zfight <n> px changed" in <log>.render and saves the first image with the changed pixels in magenta. */
static void zfight_probe(const VPIX_Frame &vf, const float P[16], const float R[3][3], const float T[3], int w, int h, bool fbo, const char *path) {
    w &= ~3; if (w <= 0 || h <= 0) return;
    std::vector<uint8_t> a((size_t)w * h * 3), b(a.size());
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadBuffer(fbo ? 0x8CE0 /* GL_COLOR_ATTACHMENT0 */ : GL_BACK);
    draw_scene(vf, P, R, T, w, h);
    glReadPixels(0, 0, w, h, GL_BGR_EXT, GL_UNSIGNED_BYTE, a.data());
    float T2[3] = {T[0] + 0.05f, T[1] + 0.05f, T[2] + 0.05f};
    zf_rev = true; draw_scene(vf, P, R, T2, w, h); zf_rev = false;
    glReadPixels(0, 0, w, h, GL_BGR_EXT, GL_UNSIGNED_BYTE, b.data());
    long n = 0, nlow = 0;
    for (size_t i = 0; i < a.size(); i += 3) {
        int dd = abs(a[i] - b[i]) + abs(a[i + 1] - b[i + 1]) + abs(a[i + 2] - b[i + 2]);
        if (dd > 24) { n++; if (i / 3 < (size_t)w * h / 2) nlow++; a[i] = 255; a[i + 1] = 0; a[i + 2] = 255; }
    }
    rl("zfight %s: %ld px changed of %d (%ld in the lower half)", path, n, w * h, nlow);
    FILE *f = fopen(path, "wb"); if (!f) return;
    uint32_t sz = 54 + (uint32_t)a.size();
    uint8_t hd[54] = {'B', 'M'}; memcpy(hd + 2, &sz, 4); hd[10] = 54; hd[14] = 40;
    memcpy(hd + 18, &w, 4); memcpy(hd + 22, &h, 4); hd[26] = 1; hd[28] = 24;
    fwrite(hd, 1, 54, f); fwrite(a.data(), 1, a.size(), f); fclose(f);
}

/* ---- GL framebuffer objects (GL 3.0 / ARB_fbo entry points) --------------------- */
#define GL_FRAMEBUFFER 0x8D40
#define GL_READ_FRAMEBUFFER 0x8CA8
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#define GL_RENDERBUFFER 0x8D41
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_DEPTH_ATTACHMENT 0x8D00
#define GL_DEPTH_COMPONENT24 0x81A6
#define GL_DEPTH_COMPONENT32F 0x8CAC
#define GL_LOWER_LEFT 0x8CA1
#define GL_ZERO_TO_ONE 0x935F
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_RGBA8 0x8058
typedef void (APIENTRY *PGenBuf)(GLsizei, GLuint *);
typedef void (APIENTRY *PBindBuf)(GLenum, GLuint);
typedef void (APIENTRY *PFbTex)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef void (APIENTRY *PRbStore)(GLenum, GLenum, GLsizei, GLsizei);
typedef void (APIENTRY *PFbRb)(GLenum, GLenum, GLenum, GLuint);
typedef GLenum (APIENTRY *PFbStatus)(GLenum);
typedef void (APIENTRY *PBlit)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
PGenBuf glGenFramebuffers_, glGenRenderbuffers_; PBindBuf glBindFramebuffer_, glBindRenderbuffer_;
PFbTex glFramebufferTexture2D_; PRbStore glRenderbufferStorage_; PFbRb glFramebufferRenderbuffer_;
PFbStatus glCheckFramebufferStatus_; PBlit glBlitFramebuffer_;

static bool load_fbo() {
#define GP(v, t, n) v = (t)VPIX_GLPROC(n)
    GP(glGenFramebuffers_, PGenBuf, "glGenFramebuffers"); GP(glGenRenderbuffers_, PGenBuf, "glGenRenderbuffers");
    GP(glBindFramebuffer_, PBindBuf, "glBindFramebuffer"); GP(glBindRenderbuffer_, PBindBuf, "glBindRenderbuffer");
    GP(glFramebufferTexture2D_, PFbTex, "glFramebufferTexture2D"); GP(glRenderbufferStorage_, PRbStore, "glRenderbufferStorage");
    GP(glFramebufferRenderbuffer_, PFbRb, "glFramebufferRenderbuffer"); GP(glCheckFramebufferStatus_, PFbStatus, "glCheckFramebufferStatus");
    GP(glBlitFramebuffer_, PBlit, "glBlitFramebuffer");
#undef GP
    return glGenFramebuffers_ && glBindFramebuffer_ && glFramebufferTexture2D_ && glGenRenderbuffers_ && glBindRenderbuffer_ &&
           glRenderbufferStorage_ && glFramebufferRenderbuffer_ && glCheckFramebufferStatus_ && glBlitFramebuffer_;
}

struct EyeFB { GLuint fbo = 0, tex = 0, depth = 0; };
static bool make_eye_fb(EyeFB &e, int w, int h) {
    glGenTextures(1, &e.tex); glBindTexture(GL_TEXTURE_2D, e.tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenRenderbuffers_(1, &e.depth); glBindRenderbuffer_(GL_RENDERBUFFER, e.depth);
    glRenderbufferStorage_(GL_RENDERBUFFER, rev_z ? GL_DEPTH_COMPONENT32F : GL_DEPTH_COMPONENT24, w, h);
    glGenFramebuffers_(1, &e.fbo); glBindFramebuffer_(GL_FRAMEBUFFER, e.fbo);
    glFramebufferTexture2D_(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, e.tex, 0);
    glFramebufferRenderbuffer_(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, e.depth);
    bool ok = glCheckFramebufferStatus_(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer_(GL_FRAMEBUFFER, 0);
    return ok;
}
static void free_fb(EyeFB &e) {
    if (e.fbo) { typedef void (APIENTRY *PDel)(GLsizei, const GLuint *);
                 PDel df = (PDel)VPIX_GLPROC("glDeleteFramebuffers"), dr = (PDel)VPIX_GLPROC("glDeleteRenderbuffers");
                 if (df) df(1, &e.fbo); if (dr) dr(1, &e.depth); }
    if (e.tex) glDeleteTextures(1, &e.tex);
    e = EyeFB();
}
/* VPIX_RTT3K: the game's render-to-picture view (Pac-Man VR's alarm clock, view 5), 4x the picture's size, once per frame: its screen
   bitmaps (the red face) into picture A, its 3D models (the CLKMSK pie slices, material "K BLUE") into picture B, then A is kept only
   where B drew: elsewhere the picture is see-through and the clock body's white dial shows, so only the red sweep is left (the masks
   drawn as they are were Bobby's grey screen / "blue needle", 11-01). draw_blits calls it with mtx held, in the middle of
   another pass: that pass's framebuffer, viewport and 2D panel placement are put back */
static GLuint draw_rtt(const VPIX_Frame &f, int w, int h) {
    static EyeFB fa, fbm; static int fw = 0, fh = 0; static unsigned long done = ~0ul; static bool bad = false;
    if (!f.rtt || w <= 0 || h <= 0 || bad || !load_fbo()) return 0;
    const int W = 4 * w, H = 4 * h;
    if (fw != W || fh != H) {
        free_fb(fa); free_fb(fbm); fw = W; fh = H;
        if (!make_eye_fb(fa, W, H) || !make_eye_fb(fbm, W, H)) { free_fb(fa); free_fb(fbm); bad = true; rl("render-to-picture FBO failed"); return 0; }
    }
    if (done == f.frame) return fa.tex;
    done = f.frame;
    GLint prev = 0, vp[4]; glGetIntegerv(0x8CA6 /* GL_FRAMEBUFFER_BINDING */, &prev); glGetIntegerv(GL_VIEWPORT, vp);
    const bool pw_on = panel_world_on; float pw_mv[16]; memcpy(pw_mv, panel_mv, sizeof(pw_mv));
    /* B: the masks, on see-through */
    VPIX_Frame a; a.frame = f.frame; a.fov_deg = f.fov_deg; a.clear0 = true;
    memcpy(a.cam_R, f.rtt_R, sizeof(a.cam_R)); memcpy(a.cam_T, f.rtt_T, sizeof(a.cam_T));
    a.n_lights = f.n_lights; for (int i = 0; i < 4; i++) a.lights[i] = f.lights[i];
    a.inst = f.rtt_inst;
    float R[3][3], T[3], P[16]; VPIX_Pose none;
    eye_camera(a, none, none, R, T);
    frustum(a.fov_deg, (float)w / h, P);
    glBindFramebuffer_(GL_FRAMEBUFFER, fbm.fbo);
    draw_scene(a, P, R, T, W, H);
    if (const char *dp = getenv("VPIX_RTTDUMP")) {   /* dev: the mask picture's alpha (white = drawn), a few times */
        static int nd = 0; if (nd < 6 && f.frame % 200 == 0) { std::vector<uint8_t> px((size_t)W * H * 4), g((size_t)W * H * 3);
            glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
            for (size_t i = 0; i < (size_t)W * H; i++) { g[3 * i] = px[4 * i + 3]; g[3 * i + 1] = px[4 * i + 1]; g[3 * i + 2] = px[4 * i + 2]; }
            char fn[600]; snprintf(fn, sizeof(fn), "%s_%d_f%lu_n%u.ppm", dp, nd++, f.frame, (unsigned)f.rtt_inst.size()); write_ppm(fn, g.data(), W, H); } }
    /* A: the face bitmaps, in the picture's own pixels (y down) */
    glBindFramebuffer_(GL_FRAMEBUFFER, fa.fbo); glViewport(0, 0, W, H);
    glClearColor(0, 0, 0, 0); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, w, h, 0, -1, 1);
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glDisable(GL_DEPTH_TEST); glDisable(GL_LIGHTING); glDisable(GL_FOG); glDisable(GL_CULL_FACE); glDisable(GL_ALPHA_TEST);
    glEnable(GL_TEXTURE_2D); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); glColor4f(1, 1, 1, 1);
    for (const VPIX_Blit &b : f.rtt_blits) {
        auto it = bitmaps.find(b.handle); if (it == bitmaps.end()) continue;
        Tex *t = it->second.get(); if (t->w <= 0 || t->h <= 0) continue;
        glBindTexture(GL_TEXTURE_2D, bitmap_gl(t, b.key >= 0 ? b.key : 0));   /* black = see-through: the game pastes the picture with colour key 0 */
        float u0 = (float)b.sx / t->w, u1 = (float)(b.sx + b.sw) / t->w, v1 = 1.f - (float)b.sy / t->h, v0 = 1.f - (float)(b.sy + b.sh) / t->h;
        float x0 = (float)b.x, y0 = (float)b.y, x1 = x0 + b.dw, y1 = y0 + b.dh;
        glBegin(GL_QUADS);
        glTexCoord2f(u0, v1); glVertex2f(x0, y0); glTexCoord2f(u1, v1); glVertex2f(x1, y0);
        glTexCoord2f(u1, v0); glVertex2f(x1, y1); glTexCoord2f(u0, v0); glVertex2f(x0, y1);
        glEnd();
    }
    /* keep A only where B drew: A *= B.alpha (colour and alpha). The masks grow with time, and the clock starts all white and uncovers
       its red (the timer art AL0000-0010, Bobby 11-01 "should be all white from the start"; cut the other way it started all red).
       Bobby 11-03, having watched the other cut run: this way is the accurate one, the other "was reverse time" */
    glLoadIdentity(); glMatrixMode(GL_PROJECTION); glLoadIdentity();
    glBindTexture(GL_TEXTURE_2D, fbm.tex); glBlendFunc(GL_ZERO, GL_SRC_ALPHA);
    glBegin(GL_QUADS);
    glTexCoord2f(0, 0); glVertex2f(-1, -1); glTexCoord2f(1, 0); glVertex2f(1, -1);
    glTexCoord2f(1, 1); glVertex2f(1, 1); glTexCoord2f(0, 1); glVertex2f(-1, 1);
    glEnd();
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glBindFramebuffer_(GL_FRAMEBUFFER, (GLuint)prev); glViewport(vp[0], vp[1], vp[2], vp[3]);
    panel_world_on = pw_on; memcpy(panel_mv, pw_mv, sizeof(pw_mv));
    return fa.tex;
}
/* VPIX_DEPTH_FIX setup (needs the FBO entry points: every 3D pass then renders into a float-depth FBO) */
static void depth_setup() {
    if (!depth_fix()) return;
    typedef void (APIENTRY *PClip)(GLenum, GLenum);
    PClip cc = (PClip)VPIX_GLPROC("glClipControl");
    if (!cc) cc = (PClip)VPIX_GLPROC("glClipControlARB");
    if (cc && load_fbo()) { cc(GL_LOWER_LEFT, GL_ZERO_TO_ONE); rev_z = true; rl("depth fix: reversed Z, 32-bit float depth, infinite far plane (near %.0f)", z_near); }
    else { z_near = 60.f; rl("depth fix: no glClipControl/FBO -> 24-bit depth with near plane %.0f", z_near); }
}

/* ---- poses ------------------------------------------------------------------
   OpenVR standing space: x right, y up, -z forward, metres. Tracker space: X right,
   Y forward, Z up, mm.  A(v) = (v.x, -v.z, v.y). */
static float yaw_off = 0;              /* player's snap-turn offset, radians */
static float loco[2] = {0, 0};         /* right-stick back/strafe movement, mm (tracker space, after yaw_off) */
static float walk_yaw = 0;             /* VPIX_WALK_TURN: head turn fed to the game while back/strafe is held */
static float stick_back = 0, stick_side = 0;
static bool vr_voice_mute = false;           /* Index left stick click this frame (voice chat mute) */
static std::atomic<bool> bot_shot_now(false);   /* test player: screenshot now (VPIX_BOTCTL) */
static float test_hand_az = 0;   /* test player: hand azimuth on top of the aim, radians (VPIX_TESTHANDAZ) */
static float test_hand[3] = {0, 0, 0};       /* test player: extra hand offset, mm (desktop) */
/* VPIX_LEAN=<mm> (games.ps1 Lean, Boxing): the game moves you by how far your head leans off centre
   ("lean or move forwards or backwards in the CS unit ... lean to the sides" - its help text), so the
   sticks hold a lean of up to this many mm while pushed instead of sliding you permanently */
static float lean_mm() { static const float l = getenv("VPIX_LEAN") ? (float)atof(getenv("VPIX_LEAN")) : 0.f; return l; }
static float lean_in[2] = {0, 0}, lean_off[2] = {0, 0};
/* VPIX_JOYAXES (games.ps1 JoyAxes: Ghost Train push/pull, Missile Command circling): the pod joystick
   had x / y axes as well as buttons; the thumbsticks feed them (the stronger stick wins) */
static bool joy_axes() { static const bool j = getenv("VPIX_JOYAXES") && atoi(getenv("VPIX_JOYAXES")); return j; }
static float joy_in[2] = {0, 0};   /* stick (side, forward) -1..1; offset mm (tracker space) */
static float joy_r_in[2] = {0, 0}, joy_l_in[2] = {0, 0};   /* each thumbstick on its own */
static void lean_update(const VPIX_Pose &head) {
    float fx = head.R[1][0], fy = head.R[1][1], fl = sqrtf(fx * fx + fy * fy), L = lean_mm();
    lean_off[0] = lean_off[1] = 0;
    if (L <= 0 || fl < 0.1f) return;
    fx /= fl; fy /= fl;
    lean_off[0] = (fx * lean_in[1] + fy * lean_in[0]) * L;
    lean_off[1] = (fy * lean_in[1] - fx * lean_in[0]) * L;
}   /* desktop keys S/A/D (or the test player): -1..0 back, -1..1 side */
/* back/strafe for games that walk where the head faces (Pac-Man: locked to the maze, head position
   ignored): instead of sliding the position, hold the game's walk and turn the fed head that way */
static bool walk_turn() { static const bool w = getenv("VPIX_WALK_TURN") && atoi(getenv("VPIX_WALK_TURN")); return w; }
static bool walk_turn_set(float back, float side, uint32_t &btn) {
    if (!walk_turn()) return false;
    walk_yaw = (back != 0 || side != 0) ? atan2f(-side, back) : 0.f;   /* back = pi, right = -pi/2 */
    if (walk_yaw != 0 || back != 0) btn |= VPIX_BTN_WALK;
    return true;
}
static const float SNAP = 0.5235988f;  /* 30 degree snap turn */
/* vrsys (set when SteamVR starts) is declared above draw_blits */
static void trim_press(float px, float py);

/* SteamVR Input (action manifest next to the exe: mallvr_actions.json + default bindings for Index
   and Vive wands). The old controller-state API mixes the Index stick and touchpad onto one axis;
   actions keep them apart and let players remap in SteamVR. Without the manifest: legacy input. */
struct VPIX_Acts { float thr = 0, brk = 0; bool fire = false, menu = false, walk = false, top = false, trim = false, turnl = false, turnr = false, aim = false, reach = false, crouch = false, mode = false, voice_mute = false;
                   float rmove[2] = {0, 0}, lmove[2] = {0, 0}, pad[2] = {0, 0}, aimpad[2] = {0, 0}, reachpad[2] = {0, 0}; };
#ifdef VPIX_OPENVR
static struct { bool ok = false; vr::VRActionSetHandle_t set = 0;
                vr::VRActionHandle_t mode = 0, fire = 0, menu = 0, walk = 0, top = 0, rmove = 0, lmove = 0, pad = 0, trim = 0, turnl = 0, turnr = 0,
                                     aimpad = 0, aim = 0, reachpad = 0, reach = 0, crouch = 0, haptic = 0, thr = 0, brk = 0, voice_mute = 0;
                vr::VRInputValueHandle_t hand_src[2] = {0, 0}; } acts;
static void acts_init() {
    char exe[MAX_PATH] = {0}; GetModuleFileNameA(NULL, exe, MAX_PATH);
    std::string man(exe); man = man.substr(0, man.find_last_of("\\/") + 1) + "mallvr_actions.json";
    if (GetFileAttributesA(man.c_str()) == INVALID_FILE_ATTRIBUTES) { rl("no %s: legacy controller input", man.c_str()); return; }
    vr::IVRInput *in = vr::VRInput();
    if (!in) return;
    vr::EVRInputError e = in->SetActionManifestPath(man.c_str());
    if (e != vr::VRInputError_None) { rl("SetActionManifestPath error %d: legacy controller input", (int)e); return; }
    in->GetActionSetHandle("/actions/main", &acts.set);
    in->GetActionHandle("/actions/main/in/fire", &acts.fire);
    in->GetActionHandle("/actions/main/in/menu", &acts.menu);
    in->GetActionHandle("/actions/main/in/walk", &acts.walk);
    in->GetActionHandle("/actions/main/in/top", &acts.top);
    in->GetActionHandle("/actions/main/in/move_right", &acts.rmove);
    in->GetActionHandle("/actions/main/in/move_left", &acts.lmove);
    in->GetActionHandle("/actions/main/in/trim_pad", &acts.pad);
    in->GetActionHandle("/actions/main/in/trim_press", &acts.trim);
    in->GetActionHandle("/actions/main/in/turn_left", &acts.turnl);
    in->GetActionHandle("/actions/main/in/turn_right", &acts.turnr);
    in->GetActionHandle("/actions/main/in/aim_pad", &acts.aimpad);
    in->GetActionHandle("/actions/main/in/aim_press", &acts.aim);
    in->GetActionHandle("/actions/main/in/reach_pad", &acts.reachpad);
    in->GetActionHandle("/actions/main/in/reach_press", &acts.reach);
    in->GetActionHandle("/actions/main/in/crouch", &acts.crouch);
    in->GetActionHandle("/actions/main/in/mode", &acts.mode);
    in->GetActionHandle("/actions/main/in/voice_mute", &acts.voice_mute);   /* Index left stick click (every game) */
    in->GetActionHandle("/actions/main/in/throttle", &acts.thr);
    in->GetActionHandle("/actions/main/in/brake", &acts.brk);
    in->GetActionHandle("/actions/main/out/haptic", &acts.haptic);
    in->GetInputSourceHandle("/user/hand/right", &acts.hand_src[0]);
    in->GetInputSourceHandle("/user/hand/left", &acts.hand_src[1]);
    acts.ok = true;
    rl("SteamVR input actions: %s", man.c_str());
}
#else
static struct { bool ok = false; int haptic = 0; } acts;
static void acts_init() {}
#endif
/* VPIX_Haptic: the HLE queues rumbles (game sound events, VPIX_HAPTIC); the render thread plays them after its input update */
struct HapticReq { int hand; float secs, amp; };
static std::mutex hap_mtx;
static std::vector<HapticReq> hap_q;
static void haptic_queue(int hand, float seconds, float amplitude) {
    std::lock_guard<std::mutex> lk(hap_mtx);
    if (hap_q.size() < 16) hap_q.push_back({hand, seconds, amplitude});
}
#ifdef VPIX_OPENVR
static void haptics_play() {
    std::vector<HapticReq> q;
    { std::lock_guard<std::mutex> lk(hap_mtx); q.swap(hap_q); }
    if (q.empty() || !acts.ok || !acts.haptic) return;
    vr::IVRInput *in = vr::VRInput();
    if (!in) return;
    for (const HapticReq &r : q)
        for (int h = 0; h < 2; h++)
            if (r.hand == 2 || r.hand == h)
                in->TriggerHapticVibrationAction(acts.haptic, 0.f, r.secs, 160.f, r.amp > 1.f ? 1.f : r.amp, acts.hand_src[h]);
}
#else
static void haptics_play() {}
#endif
#ifdef VPIX_OPENVR
static void acts_read(VPIX_Acts &a) {
    vr::IVRInput *in = vr::VRInput();
    vr::VRActiveActionSet_t as = {}; as.ulActionSet = acts.set;
    in->UpdateActionState(&as, sizeof(as), 1);
    auto b = [&](vr::VRActionHandle_t h) {
        vr::InputDigitalActionData_t d = {};
        return in->GetDigitalActionData(h, &d, sizeof(d), vr::k_ulInvalidInputValueHandle) == vr::VRInputError_None && d.bActive && d.bState;
    };
    auto v = [&](vr::VRActionHandle_t h, float o[2]) {
        vr::InputAnalogActionData_t d = {};
        if (in->GetAnalogActionData(h, &d, sizeof(d), vr::k_ulInvalidInputValueHandle) == vr::VRInputError_None && d.bActive) { o[0] = d.x; o[1] = d.y; }
    };
    a.fire = b(acts.fire); a.menu = b(acts.menu); a.walk = b(acts.walk); a.top = b(acts.top); a.trim = b(acts.trim);
    a.turnl = b(acts.turnl); a.turnr = b(acts.turnr);
    v(acts.rmove, a.rmove); v(acts.lmove, a.lmove); v(acts.pad, a.pad);
    a.aim = b(acts.aim); a.reach = b(acts.reach); v(acts.aimpad, a.aimpad); v(acts.reachpad, a.reachpad);
    a.crouch = b(acts.crouch); a.mode = b(acts.mode); a.voice_mute = b(acts.voice_mute);
    { float t[2] = {0, 0}; v(acts.thr, t); a.thr = t[0]; float k[2] = {0, 0}; v(acts.brk, k); a.brk = k[0]; }
}
#else
static void acts_read(VPIX_Acts &a) { a = VPIX_Acts(); }
#endif
/* VPIX_CROUCH (games.ps1 Crouch: Dactyl Nightmare 1 + 2, whose move_players crouches the player when the
   head is 200+ mm below the height calibrated at "focus visette"): hold the crouch button (a plain digital
   button: Vive = left menu button, Index = right B) to feed the head and hand VPIX_CROUCH_MM lower (default 400: past the
   game's deepest crouch frame at 375 mm). Inert in every other game. */
static float crouch_amount() {
    static const float c = !(getenv("VPIX_CROUCH") && atoi(getenv("VPIX_CROUCH"))) ? 0.f
                         : getenv("VPIX_CROUCH_MM") && atof(getenv("VPIX_CROUCH_MM")) > 0 ? (float)atof(getenv("VPIX_CROUCH_MM")) : 400.f;
    return c;
}
static float crouch_now = 0;           /* mm the head/hand are fed lower right now */
static void crouch_set(bool held) {
    float c = held ? crouch_amount() : 0.f;
    if (c != crouch_now) rl("crouch %s (%.0f mm)", c > 0 ? "ON" : "off", c);
    crouch_now = c;
}

/* VPIX_HOLD_VIEW (games.ps1 HoldView: Dactyl Nightmare 1 + 2). When a round ends (DAC game_mode 3, "GAME OVER"
   until the initials screen) the game keeps reading the tracker and keeps InHead set, but stops updating its
   camera and every model. eye_camera's late head correction only applies while the camera pitch matches the
   fed head; with a frozen camera that test fails and the free-look branch cancels the head's yaw (and all head
   translation), so the view locked rigid to the face (Bobby 10-10: sickening). Here: once the camera stays
   identical while the fed head keeps moving, hold the last camera as the position anchor together with the
   head pose that built it (head_fed of the last frame the camera changed), so eye_camera keeps applying the
   live head rotation and offset. The own body, gun, forearm and shots (tagged by the HLE) are hidden
   meanwhile (DAC: only at GAME OVER, game_mode 3). Ends the moment the game moves its camera again or leaves the in-head view. */
static bool hold_view_on() { static const bool h = getenv("VPIX_HOLD_VIEW") && atoi(getenv("VPIX_HOLD_VIEW")); return h; }
static struct HoldView {
    bool on = false, anchor = false, prev = false; int still = 0; unsigned long frame = ~0ul;
    float camR[3][3], camT[3]; VPIX_Pose prev_hf, hf, hand0;
} hold;
static bool differs(const float *a, const float *b, int n, float eps) {
    for (int i = 0; i < n; i++) if (fabsf(a[i] - b[i]) > eps) return true;
    return false;
}
/* once per new game frame the renderer picks up */
static void hold_update(const VPIX_Frame &f, const VPIX_Pose &hand) {
    if (!hold_view_on() || f.frame == hold.frame) return;
    hold.frame = f.frame;
    if (!f.in_head || !f.head_fed.valid) {
        if (hold.on) rl("hold view OFF f=%lu (left the in-head view)", f.frame);
        hold.on = hold.anchor = hold.prev = false; hold.still = 0; return;
    }
    /* games with the game_mode symbol (DAC): hold only at GAME OVER (mode 3, after the clock runs out), never
       for the brief freezes in play (death / respawn); others (DN2: no symbols) keep the frozen-camera test alone */
    const bool mode_ok = f.game_mode < 0 || f.game_mode == 3;
    if (!mode_ok && hold.on) { rl("hold view OFF f=%lu (game_mode %d)", f.frame, f.game_mode); hold.on = false; hold.still = 0; }
    bool cam = !hold.prev || differs(&f.cam_R[0][0], &hold.camR[0][0], 9, 1e-4f) || differs(f.cam_T, hold.camT, 3, 0.5f);
    bool head = hold.prev && (differs(f.head_fed.p, hold.prev_hf.p, 3, 0.5f) || differs(&f.head_fed.R[0][0], &hold.prev_hf.R[0][0], 9, 1e-3f));
    if (cam) {
        if (hold.on) rl("hold view OFF f=%lu (game camera moves again)", f.frame);
        hold.on = false; hold.still = 0;
        /* anchor only a frame whose camera really is the fed head (pitch matches, as eye_camera tests) */
        hold.anchor = fabsf(f.cam_R[1][2] - f.head_fed.R[1][2]) < 0.03f
                   && fabsf(f.cam_T[0]) + fabsf(f.cam_T[1]) + fabsf(f.cam_T[2]) < 1e7f;   /* not the parked camera (1e8) before play */
        if (hold.anchor) { hold.hf = f.head_fed; hold.hand0 = hand; }
    } else if (head && ++hold.still >= 4 && !hold.on && hold.anchor && mode_ok) {
        hold.on = true;
        rl("hold view ON f=%lu: game camera frozen at T=(%.0f %.0f %.0f) fwd=(%.3f %.3f %.3f), anchor head (%.0f %.0f %.0f)", f.frame,
           f.cam_T[0], f.cam_T[1], f.cam_T[2], f.cam_R[1][0], f.cam_R[1][1], f.cam_R[1][2], hold.hf.p[0], hold.hf.p[1], hold.hf.p[2]);
    }
    memcpy(hold.camR, f.cam_R, sizeof(hold.camR)); memcpy(hold.camT, f.cam_T, sizeof(hold.camT));
    hold.prev_hf = f.head_fed; hold.prev = true;
}
/* the frame to draw: f itself, or (holding) a copy with the anchor head and without the own rig.
   The player's own body (HLE tag 3: model slots 0-15), gun (1), gun forearm (2) and own shots (4) are NOT drawn
   while the view is held (DAC: GAME OVER only). Moving them instead failed: the body turned with the head and the
   gun with the controller, so the forearm + gun floated off the upper arm (Bobby 10-10, in the headset); his
   call: hide the own rig at GAME OVER, keep full head tracking. */
static const VPIX_Frame &hold_apply(const VPIX_Frame &f) {
    if (!hold.on) return f;
    static VPIX_Frame v;
    v = f; v.hold = true; v.head_fed = hold.hf; v.crouch_mm = crouch_now;   /* anchor z already has its crouch taken off */
    v.inst.erase(std::remove_if(v.inst.begin(), v.inst.end(), [](const VPIX_Instance &in) { return in.own_hand != 0; }), v.inst.end());
    static unsigned long nlog = 0;
    if (nlog++ % 450 == 0) rl("hold view f=%lu: own rig hidden (%u of %u models drawn)", f.frame, (unsigned)v.inst.size(), (unsigned)f.inst.size());
    return v;
}
/* VPIX_BOX_GLOVE_TRACK (games.ps1 GloveTrack, Boxing): draw your own gloves where the controllers ARE, the way Dactyl's gun
   sits on the controller. The game's arm IK only ever knows ONE punching arm (one pod joystick: the further-forward controller
   is fed, with reach / height / spread fudges and a 60 mm hand switch), so its gloves lagged, jumped and crossed (Bobby 10-16:
   'arm tracking is still horrible'). The hand feed to the game is unchanged (punch detection, hits, scoring); only the picture
   moves. The HLE tags your forced gloves (own_hand 5: man5\chgl.bin = forearm + glove, local +Y elbow -> fist, fist centre at
   +Y ~280) and their biceps (6, hidden: they would point at the game's glove spot). Each glove's pose = the controller's pose
   relative to the head, put on the late-corrected head camera exactly like the eyes (so it stays glued to the controller).
   Right glove = right controller, left = left; the game's glove to your right becomes the right one.
   Tuning: VPIX_BOX_GLOVE_PITCH (degrees about the controller's right axis, + = knuckles up), VPIX_BOX_GLOVE_OFF="x,y,z" mm
   in the controller's frame (grip centre vs the controller origin), VPIX_BOX_GLOVE_FIST (model units, fist centre along +Y). */
/* pose tilted by deg about its own right axis */
static VPIX_Pose pose_pitched(const VPIX_Pose &h, float deg) {
    VPIX_Pose g = h;
    float a = deg * 3.14159265f / 180.f, c = cosf(a), sn = sinf(a);
    for (int i = 0; i < 3; i++) { g.R[1][i] = h.R[1][i] * c + h.R[2][i] * sn; g.R[2][i] = h.R[2][i] * c - h.R[1][i] * sn; }
    return g;
}
/* VPIX_DUAL_GUN_MODEL=<.BIN file> (Phantom Freight, Bobby 10-26: "double machine guns from Zone Hunter"): a gun drawn on EACH
   controller. Ghost Train has no hand gun of its own (its shots are laser.bin), so the model comes from disk: Zone Hunter's
   kickW\gun.bin when the player has Zone (its 36 select-bit-1 polygons past the barrel = the muzzle flash), else Ghost's unused
   cart\gun.bin. The firing hand's flash shows for 60 ms per shot (frame.dual_flash, from the HLE's VPIX_DUAL_GUN). The left gun is
   the right one mirrored. Pose = the controller relative to the head, put on the head's camera like the eyes (glued to the hand).
   Tuning: VPIX_DUAL_GUN_POSE="pitch_deg,scale,x,y,z" (pitch about the controller's right axis, model scale, grip offset mm); the
   player's aim trim (touchpad up / down, gun_pitch_GHOST) tilts both guns on top (Bobby 10-27: "the gun angle needs adjusting"). */
static const VPIX_Frame &dual_guns_apply(const VPIX_Frame &f, const VPIX_Pose &head_now, const VPIX_Pose &rh, const VPIX_Pose &lh, float trim) {
    static const char *mp = getenv("VPIX_DUAL_GUN_MODEL");
    if (!mp || !*mp || !head_now.valid || !f.in_head || f.lock_view) return f;   /* not in the locked attract (it floated in the picture, Bobby 10-27) */
    const uint32_t H = 0x7FFF0D01u;
    static int state = 0;                                                  /* 0 = not loaded yet, 1 = ready, -1 = failed */
    if (state == 0) {
        state = -1;
        if (FILE *fp = fopen(mp, "rb")) {
            std::vector<uint8_t> d; uint8_t buf[65536]; size_t n;
            while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) d.insert(d.end(), buf, buf + n);
            fclose(fp);
            if (VPIX_Render_AddModel(H, d.data(), d.size())) state = 1;
        }
        rl("dual gun model %s: %s", mp, state == 1 ? "loaded" : "** FAILED");
    }
    if (state != 1) return f;
    static float pitch = 0, sc = 0.35f, off[3] = {0, 0, -20}; static bool rd = false;
    if (!rd) { rd = true; if (const char *e = getenv("VPIX_DUAL_GUN_POSE")) sscanf(e, "%f,%f,%f,%f,%f", &pitch, &sc, &off[0], &off[1], &off[2]);
        rl("dual guns: pitch %.0f deg, scale %.2f, grip offset (%.0f %.0f %.0f) mm", pitch, sc, off[0], off[1], off[2]); }
    float HR[3][3], HT[3];
    eye_camera(f, head_now, head_now, HR, HT);
    /* tracker vector -> world: its components along the head's axes, put on the head camera's axes */
    auto tw = [&](const float v[3], float o[3]) {
        for (int i = 0; i < 3; i++) o[i] = 0;
        for (int k = 0; k < 3; k++) { float c = v[0] * head_now.R[k][0] + v[1] * head_now.R[k][1] + v[2] * head_now.R[k][2];
            for (int i = 0; i < 3; i++) o[i] += c * HR[k][i]; }
    };
    static VPIX_Frame v;
    v = f;
    const VPIX_Pose *hands[2] = {&rh, &lh};
    for (int i = 0; i < 2; i++) {
        const VPIX_Pose &h = *hands[i];
        if (!h.valid) continue;
        VPIX_Pose hp = pose_pitched(h, pitch + trim);   /* + the aim trim: the HLE's right-gun shot leaves along this barrel */
        VPIX_Instance g = {};
        g.handle = H;
        float grip[3], d[3], w[3];
        for (int k = 0; k < 3; k++) grip[k] = h.p[k] + (i ? -off[0] : off[0]) * h.R[0][k] + off[1] * h.R[1][k] + off[2] * h.R[2][k];
        for (int k = 0; k < 3; k++) d[k] = grip[k] - head_now.p[k];
        tw(d, w);
        for (int k = 0; k < 3; k++) g.T[k] = HT[k] + world_scale * w[k];
        for (int r = 0; r < 3; r++) tw(hp.R[r], g.R[r]);
        g.S[0] = i ? -sc : sc; g.S[1] = sc; g.S[2] = sc;                    /* left = mirrored */
        for (int c = 0; c < 16; c++) { uint32_t gr = 0x40 + 0x0C * c; if (gr > 0xF0) gr = 0xF0; g.pal[c] = gr << 16 | gr << 8 | gr; g.palw[c] = g.pal[c]; }
        g.prio = 300; g.light_mask = 1;
        g.poly_select = 1; g.select = f.dual_flash == i ? 1 : 0;
        g.on_top = 2;   /* the guns, sword and arms are drawn over the world: they never clip into the cart, track or props (Bobby 10-29) */
        v.inst.push_back(g);
        /* VPIX_SWORD=<blade mm> (Phantom Freight, Bobby 10-27: "one gun ... your right hand and a sword like the skeletons have for your
           left hand", long enough to reach the other cart across the track): the left hand holds a sword instead (steel blade, gold
           cross-guard, brown hilt, MallVR mesh); the HLE tests the blade against the other carts (hits, jams, sparks) */
        static const float sword_mm = getenv("VPIX_SWORD") ? (float)atof(getenv("VPIX_SWORD")) : 0.f;
        if (i == 1 && sword_mm > 0.f) {
            v.inst.pop_back();
            const uint32_t HS = 0x7FFF0D03u; static bool made = false;
            if (!made) {
                made = true; std::vector<float> sv; std::vector<VPIX_MeshPoly> sp;
                auto box = [&](float x0, float x1, float y0, float y1, float z0, float z1, uint32_t col) {
                    const uint32_t b0 = (uint32_t)(sv.size() / 3);
                    const float c8[8][3] = {{x0, y0, z0}, {x1, y0, z0}, {x1, y1, z0}, {x0, y1, z0}, {x0, y0, z1}, {x1, y0, z1}, {x1, y1, z1}, {x0, y1, z1}};
                    for (auto &q : c8) { sv.push_back(q[0]); sv.push_back(q[1]); sv.push_back(q[2]); }
                    const int f6[6][4] = {{0, 1, 5, 4}, {1, 2, 6, 5}, {2, 3, 7, 6}, {3, 0, 4, 7}, {4, 5, 6, 7}, {3, 2, 1, 0}};
                    const float nn[6][3] = {{0, -1, 0}, {1, 0, 0}, {0, 1, 0}, {-1, 0, 0}, {0, 0, 1}, {0, 0, -1}};
                    for (int fi = 0; fi < 6; fi++) { VPIX_MeshPoly q; q.n = 4; for (int k = 0; k < 4; k++) q.idx[k] = b0 + (uint32_t)f6[fi][k];
                        q.flags = 0x20000000 | col; q.nx = nn[fi][0]; q.ny = nn[fi][1]; q.nz = nn[fi][2]; sp.push_back(q); }
                };
                box(-22, 22, -170, 0, -22, 22, 0x183048);                 /* hilt (0xBBGGRR flat colours) */
                box(-130, 130, 0, 36, -24, 24, 0x30B0D8);                 /* cross-guard */
                box(-32, 32, 36, sword_mm - 120.f, -6, 6, 0xC8C0B8);      /* blade */
                box(-16, 16, sword_mm - 120.f, sword_mm, -5, 5, 0xE0D8D0);  /* point */
                VPIX_Render_AddMesh(HS, sv, sp);
            }
            VPIX_Instance s = g; s.handle = HS; s.poly_select = 0; s.select = 0;
            s.on_top = 2;   /* drawn over everything: held low it went behind the cart / track and vanished (Bobby 10-28: "cant clip get hung up on anything") */
            for (int k = 0; k < 3; k++) s.S[k] = world_scale;
            v.inst.push_back(s);
        }
        /* the arm holding it (Bobby 10-27: "give it an arm attached to body like dac"): shoulder (23 cm under the eyes, 19 cm out to
           that side, along the head's level heading) -> elbow -> the grip; upper arm 30 cm, forearm 32 cm, the elbow bent down and out
           when the hand comes in closer. Two boxes of a dark sleeve, MallVR meshes. */
        {
            const uint32_t HA = 0x7FFF0D02u;
            static bool arm_made = false;
            if (!arm_made) {   /* a box 1 long along +Y (0..1), 1 x 1 across, centred */
                arm_made = true;
                std::vector<float> av; std::vector<VPIX_MeshPoly> ap;
                const float c8[8][3] = {{-.5f, 0, -.5f}, {.5f, 0, -.5f}, {.5f, 0, .5f}, {-.5f, 0, .5f}, {-.5f, 1, -.5f}, {.5f, 1, -.5f}, {.5f, 1, .5f}, {-.5f, 1, .5f}};
                for (auto &q : c8) { av.push_back(q[0]); av.push_back(q[1]); av.push_back(q[2]); }
                const int f6[6][4] = {{0, 1, 5, 4}, {1, 2, 6, 5}, {2, 3, 7, 6}, {3, 0, 4, 7}, {4, 5, 6, 7}, {3, 2, 1, 0}};
                const float nn[6][3] = {{0, 0, -1}, {1, 0, 0}, {0, 0, 1}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}};
                for (int fi = 0; fi < 6; fi++) { VPIX_MeshPoly q; q.n = 4; for (int k = 0; k < 4; k++) q.idx[k] = (uint32_t)f6[fi][k];
                    q.flags = 0x202A1C36; q.nx = nn[fi][0]; q.ny = nn[fi][1]; q.nz = nn[fi][2]; ap.push_back(q); }
                VPIX_Render_AddMesh(HA, av, ap);
            }
            float hf[3] = {head_now.R[1][0], head_now.R[1][1], 0}; const float hl = sqrtf(hf[0] * hf[0] + hf[1] * hf[1]);
            if (hl > 1e-3f) {
                hf[0] /= hl; hf[1] /= hl;
                const float side = i ? -1.f : 1.f, hr[3] = {hf[1], -hf[0], 0};
                float S[3], E[3];
                for (int k = 0; k < 3; k++) S[k] = head_now.p[k] + hr[k] * 190.f * side - hf[k] * 40.f + (k == 2 ? -230.f : 0.f);
                float dv[3], d = 0; for (int k = 0; k < 3; k++) { dv[k] = grip[k] - S[k]; d += dv[k] * dv[k]; } d = sqrtf(d);
                const float L1 = 300.f, L2 = 320.f, dd = (std::min)(d, L1 + L2 - 1.f);
                const float a = (L1 * L1 - L2 * L2 + dd * dd) / (2.f * dd), hgt = sqrtf((std::max)(0.f, L1 * L1 - a * a));
                float bend[3] = {hr[0] * side * 0.4f, hr[1] * side * 0.4f, -1.f};   /* elbow: down and out */
                float bl = 0; for (int k = 0; k < 3; k++) { bend[k] -= dv[k] / (d > 1 ? d : 1) * (bend[0] * dv[0] + bend[1] * dv[1] + bend[2] * dv[2]) / (d > 1 ? d : 1); bl += bend[k] * bend[k]; }
                /* arm limits (Bobby 10-28: "make arm limits maybe for it ... so it does not flip under"): the elbow always ends up below
                   the shoulder-to-hand line and to the outside; with the hand held high or across, the projection could point the
                   elbow up or inward and the arm flipped over */
                if (bend[2] > -0.15f * sqrtf(bl)) bend[2] = -0.15f * sqrtf(bl) - 1e-3f;
                if ((bend[0] * hr[0] + bend[1] * hr[1]) * side < 0.f) { const float o = bend[0] * hr[0] + bend[1] * hr[1]; bend[0] -= o * hr[0]; bend[1] -= o * hr[1]; }
                {   const float dn = d > 1 ? d : 1, pr = (bend[0] * dv[0] + bend[1] * dv[1] + bend[2] * dv[2]) / (dn * dn);   /* back square to the arm line */
                    bl = 0; for (int k = 0; k < 3; k++) { bend[k] -= dv[k] * pr; bl += bend[k] * bend[k]; } }
                bl = sqrtf(bl); if (bl < 1e-3f) { bend[0] = bend[1] = 0; bend[2] = -1; bl = 1; }
                for (int k = 0; k < 3; k++) E[k] = S[k] + dv[k] / (d > 1 ? d : 1) * a + bend[k] / bl * hgt;
                auto seg = [&](const float A[3], const float B[3], float thick) {
                    float dir[3], len = 0; for (int k = 0; k < 3; k++) { dir[k] = B[k] - A[k]; len += dir[k] * dir[k]; } len = sqrtf(len); if (len < 1.f) return;
                    for (float &q : dir) q /= len;
                    float p1[3] = {dir[1], -dir[0], 0}; float pl = sqrtf(p1[0] * p1[0] + p1[1] * p1[1]); if (pl < 1e-3f) { p1[0] = 1; p1[1] = 0; pl = 1; } for (float &q : p1) q /= pl;
                    const float p2[3] = {dir[1] * p1[2] - dir[2] * p1[1], dir[2] * p1[0] - dir[0] * p1[2], dir[0] * p1[1] - dir[1] * p1[0]};
                    VPIX_Instance s = {}; s.handle = HA; s.light_mask = 1; s.prio = 300; s.on_top = 2;
                    float a3[3], w3[3]; for (int k = 0; k < 3; k++) a3[k] = A[k] - head_now.p[k];
                    tw(a3, w3); for (int k = 0; k < 3; k++) s.T[k] = HT[k] + world_scale * w3[k];
                    tw(p1, s.R[0]); tw(dir, s.R[1]); tw(p2, s.R[2]);
                    s.S[0] = s.S[2] = world_scale * thick; s.S[1] = world_scale * len;
                    for (int c = 0; c < 16; c++) s.pal[c] = s.palw[c] = 0xFFFFFF;
                    v.inst.push_back(s);
                };
                seg(S, E, 95.f); seg(E, grip, 80.f);
            }
        }
    }
    return v;
}
static bool glove_track_on() { static const bool g = getenv("VPIX_BOX_GLOVE_TRACK") && atoi(getenv("VPIX_BOX_GLOVE_TRACK")); return g; }
static const VPIX_Frame &glove_apply(const VPIX_Frame &f, const VPIX_Pose &head_now, const VPIX_Pose &rh, const VPIX_Pose &lh) {
    if (!glove_track_on() || !head_now.valid || !f.in_head || !f.head_fed.valid) return f;
    if (fabsf(f.cam_R[1][2] - f.head_fed.R[1][2]) >= 0.03f) return f;        /* not the head camera (pan, cut-scene): leave the game's */
    int ng = 0; for (const VPIX_Instance &in : f.inst) if (in.own_hand == 5) ng++;
    if (!ng || (!rh.valid && !lh.valid)) return f;
    static float pitch = 0, off[3] = {0, -30, -30}, fist = 280; static bool rd = false;
    if (!rd) { rd = true; const char *e;
        if ((e = getenv("VPIX_BOX_GLOVE_PITCH"))) pitch = (float)atof(e);
        if ((e = getenv("VPIX_BOX_GLOVE_OFF"))) sscanf(e, "%f,%f,%f", &off[0], &off[1], &off[2]);
        if ((e = getenv("VPIX_BOX_GLOVE_FIST"))) fist = (float)atof(e);
        rl("glove track: pitch %.0f deg, grip offset (%.0f %.0f %.0f) mm, fist at +Y %.0f", pitch, off[0], off[1], off[2], fist); }
    float HR[3][3], HT[3];
    eye_camera(f, head_now, head_now, HR, HT);                              /* the head's own camera (eyes are offsets from it) */
    float b = yaw_of(f.cam_R[1]) - yaw_of(f.head_fed.R[1]), c = cosf(b), sn = sinf(b);
    auto rz = [&](const float v[3], float o[3]) { o[0] = c * v[0] - sn * v[1]; o[1] = sn * v[0] + c * v[1]; o[2] = v[2]; };
    static VPIX_Frame v;
    v = f; v.inst.clear();
    /* the game's gloves, sorted left -> right by their head-camera x (the game's right glove becomes the right controller's) */
    std::vector<VPIX_Instance> gl, bi;
    for (const VPIX_Instance &in : f.inst) {
        if (in.own_hand == 6) bi.push_back(in);                            /* bicep: re-aimed at its glove below */
        else if (in.own_hand == 5) gl.push_back(in); else v.inst.push_back(in);
    }
    auto camx = [&](const VPIX_Instance &in) { return (in.T[0] - HT[0]) * HR[0][0] + (in.T[1] - HT[1]) * HR[0][1] + (in.T[2] - HT[2]) * HR[0][2]; };
    std::sort(gl.begin(), gl.end(), [&](const VPIX_Instance &a, const VPIX_Instance &bb) { return camx(a) < camx(bb); });
    std::sort(bi.begin(), bi.end(), [&](const VPIX_Instance &a, const VPIX_Instance &bb) { return camx(a) < camx(bb); });
    const std::vector<VPIX_Instance> gl0 = gl;                             /* the game's own glove spots (its elbows) */
    if (gl.size() == 1) gl.push_back(gl[0]);                               /* one glove in the scene: both hands get one */
    const VPIX_Pose *hands[2] = {&lh, &rh};
    /* smallest rotation taking unit vector a onto unit vector t, applied to a model's local axes (rows of R) */
    auto turn = [](float R[3][3], const float a[3], const float t[3]) {
        float ax[3] = {a[1] * t[2] - a[2] * t[1], a[2] * t[0] - a[0] * t[2], a[0] * t[1] - a[1] * t[0]};
        float sn = sqrtf(ax[0] * ax[0] + ax[1] * ax[1] + ax[2] * ax[2]), cs = a[0] * t[0] + a[1] * t[1] + a[2] * t[2];
        if (sn < 1e-6f) return;
        for (int k = 0; k < 3; k++) ax[k] /= sn;
        for (int r = 0; r < 3; r++) {
            const float *p = R[r]; float kx[3] = {ax[1] * p[2] - ax[2] * p[1], ax[2] * p[0] - ax[0] * p[2], ax[0] * p[1] - ax[1] * p[0]};
            float kd = ax[0] * p[0] + ax[1] * p[1] + ax[2] * p[2], q[3];
            for (int k = 0; k < 3; k++) q[k] = p[k] * cs + kx[k] * sn + ax[k] * kd * (1 - cs);
            memcpy(R[r], q, sizeof(q));
        }
    };
    auto unit = [](float v3[3]) { float l = sqrtf(v3[0] * v3[0] + v3[1] * v3[1] + v3[2] * v3[2]); if (l > 1e-6f) for (int k = 0; k < 3; k++) v3[k] /= l; return l; };
    /* two-bone IK (Bobby 10-17: biceps back, but 'the elbows were not staying together'): the fist sits on the controller, the
       shoulder where the game puts it (the bicep's origin), the elbow is solved from the two bone lengths (bicep = the game's own
       shoulder -> elbow distance, forearm = the glove's elbow -> fist) and bends down and outward. The bicep aims at that elbow,
       the glove runs elbow -> fist (keeping the controller's roll), so the two always meet. Past full reach both stretch alike
       (up to x1.4). VPIX_BOX_BICEP=0: biceps hidden, gloves on the controllers (the 10-16 behaviour). */
    static const bool bicep_on = !(getenv("VPIX_BOX_BICEP") && !atoi(getenv("VPIX_BOX_BICEP")));
    for (int i = 0; i < 2; i++) {
        VPIX_Instance g = gl[i == 0 ? 0 : gl.size() - 1];
        const VPIX_Pose &h = *hands[i];
        /* this side's bicep: left-most <-> left glove, right-most <-> right; a lone one by its side of the head */
        int bj = -1;
        if (bi.size() >= 2) bj = i == 0 ? 0 : (int)bi.size() - 1;
        else if (bi.size() == 1 && (camx(bi[0]) < 0) == (i == 0)) bj = 0;
        if (!h.valid) { v.inst.push_back(g); if (bj >= 0) v.inst.push_back(bi[bj]); continue; }   /* that controller lost: the game's arm stays */
        VPIX_Pose hp = pose_pitched(h, pitch);
        float grip[3], d[3], w[3], F[3];
        for (int k = 0; k < 3; k++) grip[k] = h.p[k] + off[0] * h.R[0][k] + off[1] * h.R[1][k] + off[2] * h.R[2][k];
        for (int k = 0; k < 3; k++) d[k] = (grip[k] - head_now.p[k]) * world_scale;
        rz(d, w);
        for (int r = 0; r < 3; r++) rz(hp.R[r], g.R[r]);
        for (int k = 0; k < 3; k++) F[k] = HT[k] + w[k];                    /* fist centre = the controller */
        float gy0 = 0;                                                      /* the glove mesh's elbow end (lowest local y) */
        {   std::shared_ptr<Mesh> gm;
            { std::lock_guard<std::mutex> lk(mtx); auto it = meshes.find(g.handle); if (it != meshes.end()) gm = it->second; }
            if (gm && gm->v.size() >= 3) { gy0 = 1e30f; for (size_t q = 1; q < gm->v.size(); q += 3) gy0 = (std::min)(gy0, gm->v[q]); if (gy0 > fist - 50.f) gy0 = 0; }
        }
        float L2 = (fist - gy0) * g.S[1];
        bool ik = false;
        if (bicep_on && bj >= 0 && !gl0.empty()) {
            VPIX_Instance b = bi[bj];
            const VPIX_Instance *o = &gl0[0]; float best = 1e30f;           /* the game's glove on this bicep: its elbow sets the bicep length */
            for (const VPIX_Instance &g0 : gl0) { float d2 = 0; for (int k = 0; k < 3; k++) { float dd = g0.T[k] - b.T[k]; d2 += dd * dd; } if (d2 < best) { best = d2; o = &g0; } }
            float a[3], u[3];
            for (int k = 0; k < 3; k++) { a[k] = o->T[k] - b.T[k]; u[k] = F[k] - b.T[k]; }
            float L1 = unit(a), dist = unit(u);
            float tipw[3] = {0, 0, 0}; bool have_tip = false;               /* the bicep mesh's elbow tip, world offset from the shoulder */
            {   /* the bicep's real length: its mesh's furthest point along the shoulder -> elbow line. The game's own elbow gap
                   varies (486..775 in one round, log boxplay4), and using it opened a gap between bicep and forearm (Bobby 10-17) */
                std::shared_ptr<Mesh> bm;
                { std::lock_guard<std::mutex> lk(mtx); auto it = meshes.find(b.handle); if (it != meshes.end()) bm = it->second; }
                if (bm && bm->v.size() >= 3) {
                    float c[3]; for (int r = 0; r < 3; r++) c[r] = b.S[r] * (b.R[r][0] * a[0] + b.R[r][1] * a[1] + b.R[r][2] * a[2]);
                    /* the tip vertex is picked once per bicep model, then kept: re-picking it every frame made the joint wobble */
                    static std::map<uint32_t, size_t> tip_q;
                    auto tq = tip_q.find(b.handle);
                    if (tq == tip_q.end()) {
                        float mx = 0; size_t qt = 0;
                        for (size_t q = 0; q + 2 < bm->v.size(); q += 3) { float pr = bm->v[q] * c[0] + bm->v[q + 1] * c[1] + bm->v[q + 2] * c[2]; if (pr > mx) { mx = pr; qt = q; } }
                        if (mx > 100.f) tq = tip_q.emplace(b.handle, qt).first;
                    }
                    if (tq != tip_q.end() && tq->second + 2 < bm->v.size()) {
                        size_t qt = tq->second;
                        for (int k = 0; k < 3; k++) tipw[k] = b.S[0] * bm->v[qt] * b.R[0][k] + b.S[1] * bm->v[qt + 1] * b.R[1][k] + b.S[2] * bm->v[qt + 2] * b.R[2][k];
                        float lw = sqrtf(tipw[0] * tipw[0] + tipw[1] * tipw[1] + tipw[2] * tipw[2]);
                        if (lw > 100.f) { L1 = lw; have_tip = true; }
                    }
                }
            }
            /* VPIX_BOX_ARM=hinge (option; IK is the default, Bobby's pick 10-17 after trying both. Bobby 10-17: 'the glove should be the parent to the arm, and the elbow a hinge ... the
               upper arm just follows'): the glove stays locked to the controller exactly (the 10-16 tracking he called perfect), the
               elbow is its back end, and the bicep swings from the shoulder to that point, stretched or shortened along its own
               shoulder -> elbow line so its tip lands on it (x0.6..1.8). Default: the two-bone IK below (glove angle follows the arm). */
            static const bool hinge = getenv("VPIX_BOX_ARM") && !_stricmp(getenv("VPIX_BOX_ARM"), "hinge");
            if (hinge && have_tip) {
                float E[3], t[3], tw[3] = {tipw[0], tipw[1], tipw[2]};
                for (int k = 0; k < 3; k++) { E[k] = F[k] - (fist - gy0) * g.S[1] * g.R[1][k]; t[k] = E[k] - b.T[k]; }
                float lt = unit(t), lw = unit(tw);
                if (lt > 1.f && lw > 1.f) {
                    turn(b.R, tw, t);                                       /* tip direction onto the elbow */
                    float k2 = lt / lw; k2 = k2 < 0.6f ? 0.6f : k2 > 1.8f ? 1.8f : k2;
                    for (int r = 0; r < 3; r++) {                           /* stretch along t only: rows need not stay orthonormal (world = sum S v R) */
                        float pr = b.R[r][0] * t[0] + b.R[r][1] * t[1] + b.R[r][2] * t[2];
                        for (int k = 0; k < 3; k++) b.R[r][k] += (k2 - 1.f) * pr * t[k];
                    }
                    for (int k = 0; k < 3; k++) g.T[k] = F[k] - fist * g.S[1] * g.R[1][k];
                    v.inst.push_back(b); v.inst.push_back(g);
                    static unsigned long nh = 0;
                    if (nh++ % 1800 == 0) rl("glove track: %s arm hinge, bicep %.0f -> %.0f (x%.2f)", i ? "right" : "left", lw, lt, lt / lw);
                    continue;
                }
            }
            /* the arm has limits (Bobby 10-17: 'make it so the elbow and arm always stay together, the arm just has limits'):
               the reach is clamped to the arm's range, so past full reach the arm stays straight and the glove stops at its end
               (the game still gets the real controller: punches score as before). Never falls back to a detached arm. */
            if (have_tip && L1 < 1200.f && dist > 1.f) {
                float dmin = fabsf(L1 - L2) + 1.f, dmax = L1 + L2 - 0.5f;
                float dc = dist < dmin ? dmin : dist > dmax ? dmax : dist;
                float Fc[3]; for (int k = 0; k < 3; k++) Fc[k] = b.T[k] + dc * u[k];
                float ea = (L1 * L1 - L2 * L2 + dc * dc) / (2 * dc), eh2 = L1 * L1 - ea * ea, eh = eh2 > 0 ? sqrtf(eh2) : 0;
                /* bend direction (Bobby 10-17: the right elbow 'kept flipping' with a fixed down + outward pole): toward where the
                   controller's own angle puts the elbow, square to the shoulder -> fist line; down + outward when that is degenerate. Smoothed per arm. */
                float side = i == 0 ? -1.f : 1.f, pole[3];
                for (int k = 0; k < 3; k++) pole[k] = Fc[k] - L2 * g.R[1][k] - b.T[k];
                float pu = pole[0] * u[0] + pole[1] * u[1] + pole[2] * u[2];
                for (int k = 0; k < 3; k++) pole[k] -= pu * u[k];
                if (unit(pole) < 0.15f * L1) {
                    for (int k = 0; k < 3; k++) pole[k] = (k == 2 ? -1.f : 0.f) + 0.6f * side * HR[0][k];
                    pu = pole[0] * u[0] + pole[1] * u[1] + pole[2] * u[2];
                    for (int k = 0; k < 3; k++) pole[k] -= pu * u[k];
                    if (unit(pole) < 1e-3f) { pole[0] = HR[2][0]; pole[1] = HR[2][1]; pole[2] = HR[2][2]; }
                }
                static float prev_pole[2][3]; static bool have_prev[2] = {false, false};
                if (have_prev[i]) {
                    float pp[3]; for (int k = 0; k < 3; k++) pp[k] = 0.5f * pole[k] + 0.5f * prev_pole[i][k];
                    pu = pp[0] * u[0] + pp[1] * u[1] + pp[2] * u[2];
                    for (int k = 0; k < 3; k++) pp[k] -= pu * u[k];
                    if (unit(pp) > 1e-3f) memcpy(pole, pp, sizeof(pp));
                }
                memcpy(prev_pole[i], pole, sizeof(pole)); have_prev[i] = true;
                float E[3], be[3], ef[3], tw[3] = {tipw[0], tipw[1], tipw[2]};
                for (int k = 0; k < 3; k++) { E[k] = b.T[k] + ea * u[k] + eh * pole[k]; be[k] = E[k] - b.T[k]; ef[k] = Fc[k] - E[k]; }
                unit(be); unit(ef); unit(tw);
                turn(b.R, tw, be);                                          /* bicep: its tip vertex exactly onto the elbow */
                float gy[3] = {g.R[1][0], g.R[1][1], g.R[1][2]};
                turn(g.R, gy, ef);                                          /* glove: elbow -> fist, controller roll kept */
                for (int k = 0; k < 3; k++) g.T[k] = E[k] - gy0 * g.S[1] * g.R[1][k];   /* the glove's elbow end on the elbow */
                v.inst.push_back(b);
                ik = true;
                static unsigned long nb = 0;
                if (nb++ % 1800 == 0) rl("glove track: %s arm IK bicep %.0f (game gap %.0f) forearm %.0f (elbow end y %.0f) reach %.0f -> %.0f", i ? "right" : "left", L1, sqrtf(best), L2, gy0, dist, dc);
            }
            if (!ik) v.inst.push_back(b);                                   /* no sane IK this frame: the game's bicep as it drew it */
        }
        if (!ik) for (int k = 0; k < 3; k++) g.T[k] = F[k] - fist * g.S[1] * g.R[1][k];
        v.inst.push_back(g);
    }
    static unsigned long nlog = 0;
    if (nlog++ % 900 == 0) rl("glove track f=%lu: %d game glove(s), right %s, left %s", f.frame, ng, rh.valid ? "on" : "lost", lh.valid ? "on" : "lost");
    return v;
}
/* the controller axis that is a thumbstick (Index: not axis 0, which is its touchpad); 0 if none */
#ifdef VPIX_OPENVR
static int stick_axis(vr::TrackedDeviceIndex_t d) {
    static std::map<vr::TrackedDeviceIndex_t, int> cache;
    auto it = cache.find(d);
    if (it != cache.end()) return it->second;
    int a = 0;
    if (vrsys)
        for (int i = 0; i < 5; i++) {
            int32_t t = vrsys->GetInt32TrackedDeviceProperty(d, (vr::ETrackedDeviceProperty)(vr::Prop_Axis0Type_Int32 + i));
            if (t == vr::k_eControllerAxis_Joystick) { a = i; break; }
        }
    rl("controller %u: stick on axis %d", (unsigned)d, a);
    return cache[d] = a;
}
#endif
/* VPIX_STICK_TURN=1 (Phantom Freight, Bobby 10-28: "can we make our character rotate around 360 with a joystick? ... if game is not
   centered and ur off you cant adjust"): the right stick left/right smooth-turns you in the cart (all the way round), even in a
   VPIX_NOTURN / VPIX_JOYAXES game; up/down stays the move, the left stick alone feeds the cart's joystick (the jump tricks) */
static bool stick_turn() { static const bool on = getenv("VPIX_STICK_TURN") && atoi(getenv("VPIX_STICK_TURN")); return on; }
static float head_xy_now[2] = {0, 0};  /* last head position (after yaw_off), mm: the turn pivot */
/* turn the player about their own head: yaw_off rotates the tracked space about its origin, so
   shift the stick offset to keep the head where it was (no orbiting around the room centre) */
static void snap_turn(float a) {
    static const bool no_turn = getenv("VPIX_NOTURN") && atoi(getenv("VPIX_NOTURN"));   /* games you only look around in (Ghost Train) */
    if (no_turn && !stick_turn()) return;
    yaw_off += a;
    float c = cosf(a), s = sinf(a), x = head_xy_now[0], y = head_xy_now[1];
    loco[0] += x - (c * x - s * y);
    loco[1] += y - (s * x + c * y);
    head_xy_now[0] = c * x - s * y; head_xy_now[1] = s * x + c * y;
}

static void rotz(float a, float v[3]) {
    float c = cosf(a), s = sinf(a), x = v[0], y = v[1];
    v[0] = x * c - y * s; v[1] = x * s + y * c;
}
#ifdef VPIX_OPENVR
static VPIX_Pose vr_to_pose(const vr::HmdMatrix34_t &m) {
    VPIX_Pose p; p.valid = true;
    float col[4][3];
    for (int c = 0; c < 4; c++) { col[c][0] = m.m[0][c]; col[c][1] = -m.m[2][c]; col[c][2] = m.m[1][c]; }
    for (int i = 0; i < 3; i++) { p.R[0][i] = col[0][i]; p.R[1][i] = -col[2][i]; p.R[2][i] = col[1][i]; p.p[i] = col[3][i] * 1000.f; }
    for (int r = 0; r < 3; r++) rotz(yaw_off, p.R[r]);
    rotz(yaw_off, p.p);
    return p;
}
#endif
#ifdef VPIX_OPENVR
static vr::HmdMatrix34_t mul34(const vr::HmdMatrix34_t &a, const vr::HmdMatrix34_t &b) {
    vr::HmdMatrix34_t o;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 4; j++)
            o.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j] + (j == 3 ? a.m[i][3] : 0.f);
    return o;
}
#endif

/* per-player settings that persist between sessions, per game: aim pitch trim (gun_pitch_<GAME>; games
   without one start from the old all-games gun_pitch, head-aimed games from 0) and hand reach
   (hand_reach_<GAME>). Every key in the file is kept, so games don't wipe each other's. */
static float gun_pitch = -20.f, hand_reach = 1.f, hand_zr = 0.f, gun_dx = 0.f, gun_dz = 0.f, gun_dy = 0.f;
static float punch_gain = 1.f, spread_mm = 0.f, box_arm_mm = 0.f;   /* Boxing keyboard adjusters (saved: box_punch_gain / box_spread_mm / box_arm_mm) */
static int aim_mode = 0;
static bool aim_modes() { static const bool on = getenv("VPIX_AIM_MODES") && atoi(getenv("VPIX_AIM_MODES")); return on; }
static bool gun_nudge() { static const bool on = getenv("VPIX_GUN_NUDGE") && atoi(getenv("VPIX_GUN_NUDGE")); return on; }
static std::map<std::string, float> settings;
static const char *settings_path() {         /* VPIX_SETTINGS (the package sets it), else the dev copy */
    const char *e = getenv("VPIX_SETTINGS");
    return e && *e ? e : "H:/Games/Virtuality/_work/vpix_settings.txt";
}
static std::string game_code() {             /* from the hook table name: .../GUN.hooks -> GUN */
    const char *e = getenv("VPIX_HOOKS");
    std::string g = e ? e : "";
    size_t s = g.find_last_of("/\\");
    if (s != std::string::npos) g = g.substr(s + 1);
    return g.substr(0, g.find('.'));
}
static std::string reach_key() { return "hand_reach_" + game_code(); }
static std::string pitch_key() { return "gun_pitch_" + game_code(); }
static std::string zr_key() { return "hand_zr_" + game_code(); }
static bool is_box() { return game_code() == "BOX"; }
static bool aim_head() { const char *e = getenv("VPIX_AIM_HEAD"); return e && atoi(e) != 0; }
/* VPIX_TRIM_LOCK=1 (games.ps1 TrimLock, Boxing): the touchpad trims are off and the saved reach / arm height are ignored. A boxer's
   thumbs brush the Index touchpads mid-punch: reach drifted to 0.33 in one match (Bobby 10-20 'no punch registers a hit'), so a
   full jab only reached a third of the way to the game's punch line */
static bool trim_lock() { static const bool on = getenv("VPIX_TRIM_LOCK") && atoi(getenv("VPIX_TRIM_LOCK")); return on; }
static void load_settings() {
    FILE *f = fopen(settings_path(), "r");
    if (f) {
        char k[64]; float v;
        while (fscanf(f, "%63s %f", k, &v) == 2) settings[k] = v;
        fclose(f);
    }
    if (aim_head()) gun_pitch = 0.f;
    else if (settings.count("gun_pitch")) gun_pitch = settings["gun_pitch"];
    if (settings.count(pitch_key())) gun_pitch = settings[pitch_key()];
    if (settings.count(reach_key()) && !trim_lock()) hand_reach = settings[reach_key()];
    if (settings.count("gun_dx_" + game_code())) gun_dx = settings["gun_dx_" + game_code()];
    if (settings.count("gun_dz_" + game_code())) gun_dz = settings["gun_dz_" + game_code()];
    if (settings.count("gun_dy_" + game_code())) gun_dy = settings["gun_dy_" + game_code()];
    if (settings.count("aim_mode_" + game_code())) aim_mode = (int)settings["aim_mode_" + game_code()];
    if (is_box()) { const char *e = getenv("VPIX_HAND_Z_RIGHT"); if (e) hand_zr = (float)atof(e); if (settings.count(zr_key()) && !trim_lock()) hand_zr = settings[zr_key()]; }
    if (is_box()) {   /* keyboard adjusters: own keys, so a touchpad-drifted hand_reach_BOX / hand_zr_BOX from before TrimLock never comes back */
        if (settings.count("box_punch_gain")) punch_gain = settings["box_punch_gain"];
        if (settings.count("box_spread_mm")) spread_mm = settings["box_spread_mm"];
        if (settings.count("box_arm_mm")) { box_arm_mm = settings["box_arm_mm"]; hand_zr += box_arm_mm; }
    }
}
static void save_settings() {
    settings[pitch_key()] = gun_pitch; settings[reach_key()] = hand_reach;
    if (gun_nudge()) { settings["gun_dx_" + game_code()] = gun_dx; settings["gun_dz_" + game_code()] = gun_dz; settings["gun_dy_" + game_code()] = gun_dy; }
    if (aim_modes()) settings["aim_mode_" + game_code()] = (float)aim_mode;
    if (is_box()) { settings[zr_key()] = hand_zr; settings["box_punch_gain"] = punch_gain; settings["box_spread_mm"] = spread_mm; settings["box_arm_mm"] = box_arm_mm; }
    FILE *f = fopen(settings_path(), "w"); if (!f) return;
    for (auto &kv : settings) fprintf(f, "%s %.3f\n", kv.first.c_str(), kv.second);
    fclose(f);
}
/* touchpad press: up/down = aim pitch trim (2 degree steps), left/right = hand reach x/÷1.25; both saved
   per game. On the right touchpad for Index controllers (their right stick moves), else the left pad. */
static void trim_press(float px, float py) {
    if (trim_lock()) return;
    if (is_box() && fabsf(py) > 0.4f && fabsf(py) >= fabsf(px)) {   /* Boxing: up/down = the right arm's height (the pitch trim does nothing there), 20 mm steps */
        hand_zr = (std::min)(300.f, (std::max)(-300.f, hand_zr + (py > 0 ? -20.f : 20.f))); save_settings(); rl("%s %.0f", zr_key().c_str(), hand_zr);
    }
    else if (fabsf(py) > 0.4f && fabsf(py) >= fabsf(px)) { gun_pitch += py > 0 ? 2.f : -2.f; save_settings(); rl("%s %.0f", pitch_key().c_str(), gun_pitch); }
    else if (fabsf(px) > 0.4f) {
        hand_reach = (std::min)(20.f, (std::max)(0.1f, px > 0 ? hand_reach * 1.25f : hand_reach / 1.25f));
        save_settings(); rl("%s %.2f", reach_key().c_str(), hand_reach);
    }
}

/* desktop fallback: a standing head at 1.7 m, keyboard look/fire (only while our process has focus) */
static VPIX_Pose desk_head, desk_hand, desk_hand2;   /* desk_hand2: only the dev test player sets it (VPIX_TESTHAND=2) */
static float desk_az = 0, desk_el = 0, mouse_az = 0, mouse_el = 0;   /* mouse_*: gun aim offset from the view, arrow keys (desktop) */
static int desk_coins = 0;
#ifdef _WIN32
static bool focused() {
    DWORD pid = 0; GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}
#else
static bool focused() { return SDL_GetKeyboardFocus() != NULL; }   /* any window of this process (DOSBox-X's own too) */
#endif
/* Boxing, keyboard only (TrimLock keeps the touchpads out of it): Meta Quest players report in-ring punches not landing (bug list 10-24)
   while Bobby's Index is fine, so they get their own adjusters. Right / left = shorter / longer jab needed (gain x/÷1.15),
   up / down = right arm higher / lower (20 mm), [ / ] = gloves closer / wider (15 mm per side). Saved; a tick in both hands confirms. */
static void box_key(int k) {
    if (k == 2 || k == 3) punch_gain = (std::min)(4.f, (std::max)(0.4f, k == 3 ? punch_gain * 1.15f : punch_gain / 1.15f));
    else if (k == 0 || k == 1) { float d = k == 0 ? -20.f : 20.f; box_arm_mm = (std::min)(300.f, (std::max)(-300.f, box_arm_mm + d)); hand_zr += d; }
    else spread_mm = (std::min)(200.f, (std::max)(-100.f, spread_mm + (k == 5 ? 15.f : -15.f)));
    save_settings(); VPIX_Haptic(2, 0.03f, 0.6f);
    rl("box keys: punch gain x%.2f, arm %+.0f mm, glove spread %+.0f mm", punch_gain, box_arm_mm, spread_mm);
}
/* keyboard arrows (game window focused): up/down = aim trim, left/right = arm reach, for any
   controller (Vive wands have no spare pad for them) */
static void arrow_trims() {
    static bool was[6] = {false, false, false, false, false, false};
    static const int keys[6] = {VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, VK_OEM_4, VK_OEM_6};   /* [ ] : Boxing glove spread */
    static const float dx[4] = {0, 0, -1, 1}, dy[4] = {1, -1, 0, 0};
    bool f = focused();
    for (int k = 0; k < 6; k++) {
        bool on = f && (GetAsyncKeyState(keys[k]) & 0x8000) != 0;
        if (on && !was[k]) { if (is_box()) box_key(k); else if (k < 4) trim_press(dx[k], dy[k]); }
        was[k] = on;
    }
}
static void azel_pose(VPIX_Pose &p, float az, float el, float x, float y, float z) {
    float fw[3] = {-sinf(az) * cosf(el), cosf(az) * cosf(el), sinf(el)};
    float rt[3] = {cosf(az), sinf(az), 0};
    float up[3] = {rt[1] * fw[2] - rt[2] * fw[1], rt[2] * fw[0] - rt[0] * fw[2], rt[0] * fw[1] - rt[1] * fw[0]};
    memcpy(p.R[0], rt, 12); memcpy(p.R[1], fw, 12); memcpy(p.R[2], up, 12);
    p.p[0] = x; p.p[1] = y; p.p[2] = z; p.valid = true;
}
/* VPIX_STICK_TWIST=<deg> (games.ps1 StickTwist, Missile Command): twisting the gun hand moves the gun along its track
   (the pod joystick's twist); stick left / right (window mode: A / D) adds up to this many degrees of twist to the hand the
   game gets (Bobby 10-17: 'i want stick left and right to do that also'; 10-18: A/D in window mode). Right = twist right. */
static void stick_twist(VPIX_Pose &hand) {
    static const float tw = getenv("VPIX_STICK_TWIST") ? (float)atof(getenv("VPIX_STICK_TWIST")) : 0.f;
    float v = joy_in[0];
    if (tw == 0 || !hand.valid || fabsf(v) == 0.f) return;
    float a = v * tw * 3.14159265f / 180.f, c = cosf(a), sn = sinf(a), r0[3], r2[3];
    for (int k = 0; k < 3; k++) { r0[k] = hand.R[0][k] * c - hand.R[2][k] * sn; r2[k] = hand.R[2][k] * c + hand.R[0][k] * sn; }
    for (int k = 0; k < 3; k++) { hand.R[0][k] = r0[k]; hand.R[2][k] = r2[k]; }
}
/* VPIX_DESK_BOX=1 (games.ps1 DeskBox, Boxing in a window): both gloves held in a guard in front of the face; left mouse button
   throws a left jab, right button a right one (out ~0.12 s, back ~0.18 s). The HLE's two-hand feed (VPIX_TWO_HANDS) then
   picks the forward glove and holds the trigger for the left, exactly as with two VR controllers (Bobby 10-20). */
static bool desk_box() { static const bool on = getenv("VPIX_DESK_BOX") && atoi(getenv("VPIX_DESK_BOX")); return on; }
static void desk_box_hands(double dt, bool lmb, bool rmb) {
    static float ext[2] = {0, 0}; static bool out[2] = {false, false}, was[2] = {false, false};
    const bool b[2] = {lmb, rmb};
    for (int i = 0; i < 2; i++) {
        if (b[i] && !was[i] && ext[i] < 0.3f) out[i] = true;               /* a fresh click starts a punch */
        was[i] = b[i];
        if (out[i]) { ext[i] += (float)dt / 0.12f; if (ext[i] >= 1.f) { ext[i] = 1.f; out[i] = false; } }
        else ext[i] = (std::max)(0.f, ext[i] - (float)dt / 0.18f);
    }
    float fx = -sinf(desk_az), fy = cosf(desk_az), rx = cosf(desk_az), ry = sinf(desk_az);
    VPIX_Pose *hp[2] = {&desk_hand2, &desk_hand};                          /* hand2 = left, hand = right */
    for (int i = 0; i < 2; i++) {
        float fwd = 300.f + 450.f * ext[i], side = (i ? 1.f : -1.f) * (180.f - 80.f * ext[i]);
        azel_pose(*hp[i], desk_az, 0.f, fx * fwd + rx * side, fy * fwd + ry * side, 1400.f + 120.f * ext[i]);
    }
}
static void desktop_input(double dt, const VPIX_Frame *f) {
    uint32_t btn = 0;
    bool special = false;               /* Boxing: Space = trigger + top button together */
    bool start = false, bot = false;   /* bot: the dev test player aims with its own hand-drop allowance (no convergence) */
    if (focused()) {
        float rs = (float)dt * 1.5f;
        if (GetAsyncKeyState('J') & 0x8000) desk_az += rs;
        if (GetAsyncKeyState('L') & 0x8000) desk_az -= rs;
        if (GetAsyncKeyState('I') & 0x8000) desk_el = (std::min)(desk_el + rs, 1.2f);
        if (GetAsyncKeyState('K') & 0x8000) desk_el = (std::max)(desk_el - rs, -1.2f);
        if (GetAsyncKeyState(VK_SPACE) & 0x8000) { if (desk_box()) special = true; else btn |= VPIX_BTN_TRIGGER; }   /* Boxing: Space = special move (both buttons, added after the lean) */   /* Space or left mouse button = fire */
        if (!desk_box() && (GetAsyncKeyState(VK_LBUTTON) & 0x8000)) btn |= VPIX_BTN_TRIGGER;   /* Boxing: the mouse buttons punch (desk_box_hands) */
        /* mouse = head / view (relative: the cursor is re-centred each frame; Tab frees it), arrow keys = gun aim, R = gun back to centre */
        if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) ExitProcess(0);   /* Esc = quit the game (desktop window) */
        { static bool cap = true, tabw = false; bool tb = ((GetAsyncKeyState(VK_TAB) | GetAsyncKeyState(VK_MBUTTON)) & 0x8000) != 0;   /* Tab or middle click toggles mouse look */
          if (tb && !tabw) cap = !cap; tabw = tb;
#ifdef _WIN32
          HWND fw = GetForegroundWindow(); RECT cr; POINT c = {0, 0};
          static const bool no_mouse = getenv("VPIX_NOMOUSE") != NULL;   /* dev: recording runs leave the mouse alone */
          if (cap && !no_mouse && !(GetAsyncKeyState(VK_MENU) & 0x8000) && GetClientRect(fw, &cr) && cr.right > 0) {   /* hold Alt = mouse free */
              c.x = cr.right / 2; c.y = cr.bottom / 2; ClientToScreen(fw, &c);
              POINT pt; GetCursorPos(&pt);
              desk_az -= (pt.x - c.x) * 0.0025f; desk_el = (std::max)(-1.2f, (std::min)(1.2f, desk_el - (pt.y - c.y) * 0.0025f));
              SetCursorPos(c.x, c.y); }
#else
          static const bool no_mouse = getenv("VPIX_NOMOUSE") != NULL;   /* dev: recording runs leave the mouse alone */
          { const bool grab = cap && !no_mouse && !(GetAsyncKeyState(VK_MENU) & 0x8000) && g_win && SDL_GetKeyboardFocus() == g_win;   /* hold Alt = mouse free */
            if (grab != g_rel) { SDL_SetRelativeMouseMode(grab ? SDL_TRUE : SDL_FALSE); g_rel = grab; if (grab) SDL_GetRelativeMouseState(NULL, NULL); }
            if (grab) { int dx = 0, dy = 0; SDL_GetRelativeMouseState(&dx, &dy);
                desk_az -= dx * 0.0025f; desk_el = (std::max)(-1.2f, (std::min)(1.2f, desk_el - dy * 0.0025f)); } }
#endif
          if (GetAsyncKeyState(VK_LEFT) & 0x8000) mouse_az += rs;
          if (GetAsyncKeyState(VK_RIGHT) & 0x8000) mouse_az -= rs;
          if (GetAsyncKeyState(VK_UP) & 0x8000) mouse_el += rs;
          if (GetAsyncKeyState(VK_DOWN) & 0x8000) mouse_el -= rs;
          if (GetAsyncKeyState('R') & 0x8000) mouse_az = mouse_el = 0;
          mouse_az = (std::max)(-0.8f, (std::min)(0.8f, mouse_az)); mouse_el = (std::max)(-0.7f, (std::min)(0.7f, mouse_el)); }
        if ((GetAsyncKeyState('W') | (desk_box() ? 0 : GetAsyncKeyState(VK_RBUTTON))) & 0x8000) btn |= VPIX_BTN_WALK;   /* W or right mouse = the pod hand's thumb button (walk) */
        /* S = step back, A/D = strafe (the right stick in VR) */
        stick_back = (GetAsyncKeyState('S') & 0x8000) ? -1.f : 0.f;
        stick_side = ((GetAsyncKeyState('D') & 0x8000) ? 1.f : 0.f) - ((GetAsyncKeyState('A') & 0x8000) ? 1.f : 0.f);
        if (GetAsyncKeyState('1') & 0x8000) start = true;
        crouch_set((GetAsyncKeyState('C') & 0x8000) != 0);     /* C = hold to crouch (VPIX_CROUCH games) */
        input.jump = (GetAsyncKeyState('E') & 0x8000) != 0;   /* E = cart hop (VPIX_JUMP, Ghost Train Hunted dev) */
        static bool c5 = false; bool k5 = (GetAsyncKeyState('5') & 0x8000) != 0;
        if (k5 && !c5) desk_coins++;
        c5 = k5;
    } else { stick_back = stick_side = 0; crouch_set(false); input.jump = false; }
    if (joy_axes()) {                             /* desktop joystick axes: W/S y, A/D x */
        /* VPIX_TOP_BUTTONS (Ghost Train): W stays the pod's top button (moves the car); the keyboard had none (Bobby 10-18) */
        static const bool top_btns = getenv("VPIX_TOP_BUTTONS") && atoi(getenv("VPIX_TOP_BUTTONS"));
        joy_in[0] = stick_side;
        if (top_btns) joy_in[1] = stick_back;
        else { joy_in[1] = (btn & VPIX_BTN_WALK) ? 1.f : stick_back; btn &= ~VPIX_BTN_WALK; }
        joy_r_in[0] = joy_in[0]; joy_r_in[1] = joy_in[1]; joy_l_in[0] = joy_l_in[1] = 0;
    } else
    if (lean_mm() > 0) {                          /* desktop lean: W/S forward/back, A/D sides */
        lean_in[0] = stick_side; lean_in[1] = (btn & VPIX_BTN_WALK) ? 1.f : stick_back; btn &= ~VPIX_BTN_WALK;
        lean_update(desk_head.valid ? desk_head : desk_hand);
    } else
    if (!walk_turn_set(stick_back, stick_side, btn)) {
        float st = 1400.f * (float)(std::min)(dt, 0.1), fx = -sinf(desk_az), fy = cosf(desk_az);
        loco[0] += (fx * stick_back + fy * stick_side) * st; loco[1] += (fy * stick_back - fx * stick_side) * st;
    }
    if (special) btn |= VPIX_BTN_TRIGGER | VPIX_BTN_WALK;   /* after the lean: it reads W (WALK) as lean forward and clears it */
    azel_pose(desk_head, desk_az, desk_el, 0, 0, 1700);
    float hx = -sinf(desk_az) * 400 + cosf(desk_az) * 250, hy = cosf(desk_az) * 400 + sinf(desk_az) * 250;
    /* the hand sits 500 mm under / 250 mm right of the eye; pointed parallel to the view, every shot landed that far
       low-right of the screen centre (Bobby 10-17: 'aim way above things'). VPIX_DESK_CONVERGE=<mm> (default 8000, 0 = old):
       turn the gun onto the view ray at that distance. The HLE feeds the hand's x/y offset times hand_reach, so aim from there. */
    static const float conv = getenv("VPIX_DESK_CONVERGE") ? (float)atof(getenv("VPIX_DESK_CONVERGE")) : 8000.f;
    float gaz = desk_az, gel = desk_el;
    if (conv > 0 && !bot) {
        float fw[3] = {-sinf(desk_az) * cosf(desk_el), cosf(desk_az) * cosf(desk_el), sinf(desk_el)};
        float v[3] = {fw[0] * conv - hx * hand_reach, fw[1] * conv - hy * hand_reach, 1700 + fw[2] * conv - 1200};
        gaz = atan2f(-v[0], v[1]); gel = atan2f(v[2], sqrtf(v[0] * v[0] + v[1] * v[1]));
    }
    azel_pose(desk_hand, gaz + mouse_az + test_hand_az, gel + mouse_el, hx + test_hand[0], hy + test_hand[1], 1200 + test_hand[2]);
    /* VPIX_DESK_HAND_AT_EYE=1 (run_su3k.sh: Total Recoil in a window): the gun = the eye, so it aims exactly at the screen centre
       whatever the game's tracker scale is (Bobby 10-18: 'make the gun aim center where we look') */
    static const bool hand_eye = getenv("VPIX_DESK_HAND_AT_EYE") && atoi(getenv("VPIX_DESK_HAND_AT_EYE"));
    if (hand_eye && !bot) azel_pose(desk_hand, desk_az + mouse_az, desk_el + mouse_el, 0, 0, 1700);
    stick_twist(desk_hand);
    if (desk_box() && !bot) desk_box_hands(dt, focused() && (GetAsyncKeyState(VK_LBUTTON) & 0x8000), focused() && (GetAsyncKeyState(VK_RBUTTON) & 0x8000));
    /* VPIX_SWORD in the window (Phantom Freight, Bobby 10-28: "for desktop mode make the sword in left hand swing able by looking around
       or by button"): the left hand holds the blade at your left, pointing where you look (look around = sweep it); Q or F slashes it
       across the front, left to right and down (0.25 s out, 0.2 s back) */
    static const bool desk_sword = getenv("VPIX_SWORD") && atof(getenv("VPIX_SWORD")) > 0 && !desk_box();
    if (desk_sword && !bot) {
        static float sw = 0.f; static bool out = false, was = false;
        const bool k = focused() && ((GetAsyncKeyState('Q') | GetAsyncKeyState('F')) & 0x8000) != 0;
        if (k && !was && sw < 0.3f) out = true; was = k;
        if (out) { sw += (float)dt / 0.25f; if (sw >= 1.f) { sw = 1.f; out = false; } } else sw = (std::max)(0.f, sw - (float)dt / 0.2f);
        const float e = sw * sw * (3.f - 2.f * sw);
        const float az = desk_az + mouse_az + 0.35f - 1.6f * e, el = desk_el + mouse_el - 0.15f + 0.5f * sinf(e * 3.14159f) - 0.5f * e;
        const float rx = cosf(desk_az), ry = sinf(desk_az), fx = -sinf(desk_az), fy = cosf(desk_az);
        azel_pose(desk_hand2, az, el, -rx * 260.f + fx * 250.f, -ry * 260.f + fy * 250.f, 1300.f + 150.f * e);
    }
    std::lock_guard<std::mutex> lk(in_mtx);
    input.head = desk_head; input.hand = desk_hand; input.hand2 = desk_hand2; input.buttons = btn; input.coins = desk_coins; input.start = start; input.vr = false; input.crouch_mm = crouch_now;
    input.voice_mute = focused() && (GetAsyncKeyState('M') & 0x8000) != 0;   /* window: M = voice chat mute on / off */
    input.gun_pitch = 0.f;   /* the -20 default is the Vive wand's barrel tilt; a mouse-aimed gun has none (it put shots 20 deg low) */
    input.loco[0] = loco[0] + lean_off[0]; input.loco[1] = loco[1] + lean_off[1]; input.hand_reach = hand_reach; input.hand_zr = hand_zr; input.walk_yaw = walk_yaw; input.joy[0] = joy_in[0]; input.joy[1] = joy_in[1]; input.joy_r[0] = joy_r_in[0]; input.joy_r[1] = joy_r_in[1]; input.joy_l[0] = joy_l_in[0]; input.joy_l[1] = joy_l_in[1];
}

/* ---- spectator camera (VPIX_SPECTATOR=1, for recording video) -------------------
   The window shows a steady widescreen view instead of the raw left-eye mirror: the eye pose
   low-passed (no head shake), rendered at VPIX_SPEC_SS x the window size, scaled down (anti-aliased). */
static void smooth_pose(VPIX_Pose &s, const VPIX_Pose &e, double dt, float tau) {
    if (!e.valid) return;
    if (!s.valid) { s = e; return; }
    float a = 1.f - expf(-(float)dt / tau);
    for (int i = 0; i < 3; i++) { s.p[i] += a * (e.p[i] - s.p[i]); for (int j = 0; j < 3; j++) s.R[i][j] += a * (e.R[i][j] - s.R[i][j]); }
    /* re-orthonormalise rows (Gram-Schmidt): 0 then 1, 2 = 0 x 1 */
    float *r0 = s.R[0], *r1 = s.R[1], *r2 = s.R[2];
    float n = sqrtf(r0[0]*r0[0] + r0[1]*r0[1] + r0[2]*r0[2]); for (int k = 0; k < 3; k++) r0[k] /= n;
    float d = r0[0]*r1[0] + r0[1]*r1[1] + r0[2]*r1[2]; for (int k = 0; k < 3; k++) r1[k] -= d * r0[k];
    n = sqrtf(r1[0]*r1[0] + r1[1]*r1[1] + r1[2]*r1[2]); for (int k = 0; k < 3; k++) r1[k] /= n;
    float c[3] = {r0[1]*r1[2] - r0[2]*r1[1], r0[2]*r1[0] - r0[0]*r1[2], r0[0]*r1[1] - r0[1]*r1[0]};
    if (c[0]*r2[0] + c[1]*r2[1] + c[2]*r2[2] < 0) for (int k = 0; k < 3; k++) c[k] = -c[k];
    for (int k = 0; k < 3; k++) r2[k] = c[k];
}

#include "vpix_menu.h"            /* in-game menu: A + B held 1 s -> the launcher's panel */
static void thread_main() {
#ifdef _WIN32
    HINSTANCE hi = GetModuleHandle(NULL);
    WNDCLASSA wc = {}; wc.lpfnWndProc = wndproc; wc.hInstance = hi; wc.lpszClassName = "VPIXRender";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW); RegisterClassA(&wc);
#endif
    const int sbs = sbs_mode();
    if (sbs) { win_w = 1920; win_h = 1080; }
    /* VPIX_WIN_W / _H: window size (video capture: 1920x1080) */
    if (getenv("VPIX_WIN_W") && atoi(getenv("VPIX_WIN_W")) > 0) win_w = atoi(getenv("VPIX_WIN_W"));
    if (getenv("VPIX_WIN_H") && atoi(getenv("VPIX_WIN_H")) > 0) win_h = atoi(getenv("VPIX_WIN_H"));
#ifdef _WIN32
    RECT r = {0, 0, win_w, win_h}; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
#endif
    /* VPIX_WIN_X: borderless window at (x, 0) - a full 1920x1080 capture area on one monitor */
    const char *wx = getenv("VPIX_WIN_X");
    int pos_x = wx ? atoi(wx) : 0, pos_y = 0;
    std::vector<VRect> mons; int mon_i = 0;      /* VPIX_SBS: the displays, and the one the window is on */
    if (sbs) {                                  /* VPIX_SBS_MONITOR=N: the Nth display Windows lists */
        /* real pixels on a scaled display (Windows 125 % etc.): an unaware 1920 x 1080 window came out 2400 x 1350 = cropped / blurry */
#ifdef _WIN32
        typedef void *(WINAPI *PDpiCtx)(void *);
        PDpiCtx dpi = (PDpiCtx)GetProcAddress(GetModuleHandleA("user32.dll"), "SetThreadDpiAwarenessContext");   /* Windows 10 1607+ */
        if (dpi) dpi((void *)(intptr_t)-4);     /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 */
        EnumDisplayMonitors(NULL, NULL, [](HMONITOR, HDC, LPRECT r, LPARAM l) -> BOOL { ((std::vector<RECT> *)l)->push_back(*r); return TRUE; }, (LPARAM)&mons);
#else
        for (int i = 0, n = SDL_GetNumVideoDisplays(); i < n; i++) { SDL_Rect b; if (SDL_GetDisplayBounds(i, &b) == 0) mons.push_back(VRect{b.x, b.y, b.x + b.w, b.y + b.h}); }
#endif
        for (size_t i = 0; i < mons.size(); i++)
            rl("SBS: display %u at (%ld, %ld) %ld x %ld", (unsigned)i + 1, mons[i].left, mons[i].top, mons[i].right - mons[i].left, mons[i].bottom - mons[i].top);
        const int mi = getenv("VPIX_SBS_MONITOR") ? atoi(getenv("VPIX_SBS_MONITOR")) : 0;
        for (size_t i = 0; i < mons.size(); i++) if (mons[i].left == 0 && mons[i].top == 0) mon_i = (int)i;   /* the main display */
        if (mi >= 1 && mi <= (int)mons.size()) mon_i = mi - 1;
        if (!wx && !mons.empty()) {
            pos_x = mons[mon_i].left; pos_y = mons[mon_i].top;
            if (!getenv("VPIX_WIN_W")) win_w = mons[mon_i].right - mons[mon_i].left;
            if (!getenv("VPIX_WIN_H")) win_h = mons[mon_i].bottom - mons[mon_i].top;
        }
        rl("SBS %s: %d x %d window at (%d, %d)", sbs == 2 ? "half (each eye squeezed to half width)" : "full (each eye 4:3 in its half)", win_w, win_h, pos_x, pos_y);
    }
    int sbs_h = win_h;                          /* VPIX_SBS: the picture's height (the borderless window is one row taller) */
#ifdef _WIN32
    HWND hw = (wx || sbs) ? CreateWindowExA(WS_EX_TOPMOST, "VPIXRender", "MallVR - Gainesphere Studios", WS_POPUP | WS_VISIBLE,
                                 pos_x, pos_y, win_w, win_h + 1, NULL, NULL, hi, NULL)   /* +1 row: an exact-fullscreen window goes to
                                    independent flip and screen capture reads black */
                 : CreateWindowA("VPIXRender", "MallVR - Gainesphere Studios", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                 40, 40, r.right - r.left, r.bottom - r.top, NULL, NULL, hi, NULL);
    if (sbs) { SetClassLongPtrA(hw, GCLP_HCURSOR, 0); SetCursor(NULL); SetForegroundWindow(hw); }   /* no pointer in the picture; keys + mouse go here */
    HDC dc = GetDC(hw);
    PIXELFORMATDESCRIPTOR pfd = {sizeof(pfd), 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32};
    pfd.cDepthBits = 24;
    SetPixelFormat(dc, ChoosePixelFormat(dc, &pfd), &pfd);
    HGLRC rc = wglCreateContext(dc); wglMakeCurrent(dc, rc);
    typedef BOOL (WINAPI *SwapIntervalFn)(int);
    SwapIntervalFn swi = (SwapIntervalFn)wglGetProcAddress("wglSwapIntervalEXT");
#else
    SDL_Window *hw = NULL; SDL_GLContext rc = NULL;
    {   /* the renderer's own window and (compatibility-profile) GL context; the picture is fixed-function GL */
        SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8); SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8); SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
        SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8); SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24); SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
        SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 0);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_COMPATIBILITY);
        Uint32 fl = SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN;
        int wxp = 40, wyp = 40, ww_ = win_w, wh_ = win_h;
        if (wx || sbs) { fl |= SDL_WINDOW_BORDERLESS | SDL_WINDOW_ALWAYS_ON_TOP; wxp = pos_x; wyp = pos_y; wh_ = win_h + 1; }   /* +1 row: see the Windows branch */
        else fl |= SDL_WINDOW_RESIZABLE;
        hw = SDL_CreateWindow("MallVR - Gainesphere Studios", wxp, wyp, ww_, wh_, fl);
        if (hw) rc = SDL_GL_CreateContext(hw);
        if (hw && !rc) {
            rl("SDL: compatibility GL context failed (%s); trying the default profile", SDL_GetError());
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, 0);
            rc = SDL_GL_CreateContext(hw);
        }
        if (!hw || !rc) {
            rl("SDL: no window / GL context: %s", SDL_GetError());
            if (hw) SDL_DestroyWindow(hw);
            running = false; return;
        }
        SDL_GL_MakeCurrent(hw, rc);
        g_win = hw;
        if (sbs) SDL_ShowCursor(SDL_DISABLE);                       /* no pointer in the picture */
        rl("GL: %s | %s | %s", (const char *)glGetString(GL_VENDOR), (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION));
    }
    typedef int (*SwapIntervalFn)(int);
    SwapIntervalFn swi = [](int i) -> int { return SDL_GL_SetSwapInterval(i) == 0; };
#endif
    depth_setup();                         /* VPIX_DEPTH_FIX: before any FBO is made */
    EyeFB desk_fb; int desk_w = 0, desk_h = 0;   /* depth fix: the desktop view renders into its own float-depth FBO */
    /* VPIX_AERIAL3K games (Pac-Man VR): the window shows the game's spectator camera (frame aer_*). On by default with a headset (the
       watchers' screen while you play), off in a window; V flips it. Drawn with the game's own camera as it is, no head */
    bool aer_on = false, aer_init = false, aer_vwas = false;
    auto draw_aerial = [&](const VPIX_Frame &vf) {
        VPIX_Frame a; a.frame = vf.frame; a.fov_deg = vf.fov_deg; memcpy(a.clear, vf.clear, 3);
        memcpy(a.cam_R, vf.aer_R, sizeof(a.cam_R)); memcpy(a.cam_T, vf.aer_T, sizeof(a.cam_T));
        a.n_lights = vf.n_lights; for (int i = 0; i < 4; i++) a.lights[i] = vf.lights[i];
        a.inst = vf.aer_inst; a.blits = vf.aer_blits;
        /* the ghosts are flat cut-out cards (BLINKY.ASC: one 1500 x 2100 quad) turned to face the player; from 470000 up they showed edge-on,
           a sliver beside their 3D eyes (Bobby 11-01: "like a flat paper from the side"). A flat model standing up is laid face-up to this
           camera: its normal onto the camera, its height along the screen's up */
        /* turned about the card's own middle, not the model origin: the ghost cards stand on their foot (the eyes, 3D, sat at the card's
           bottom edge, Bobby 11-01 "eyes too low") and the warp tunnel ("stargate") cards are built 13750 out from an origin in the maze
           centre (both swung into the middle). A card built off its origin lays its top towards that origin (Bobby: right one turned
           90 left, left one 90 right) */
        struct Flat { int ax; float ctr[3], big; };
        std::vector<VPIX_Instance *> solids;
        struct Card { float c[3], up[3], h; };   /* a ghost card laid face-up: its middle, screen up, half height */
        std::vector<Card> cards;
        { static std::map<uint32_t, Flat> flat_axis;   /* handle -> the local axis the card is flat along (-1 = a solid), its middle */
          std::lock_guard<std::mutex> lk(mtx);
          for (VPIX_Instance &in : a.inst) {
              auto fa = flat_axis.find(in.handle);
              if (fa == flat_axis.end()) {
                  auto m = meshes.find(in.handle); if (m == meshes.end() || m->second->v.size() < 9) continue;   /* not built yet: next frame */
                  float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f}; const std::vector<float> &v = m->second->v;
                  for (size_t i = 0; i + 2 < v.size(); i += 3) for (int c = 0; c < 3; c++) { lo[c] = (std::min)(lo[c], v[i + c]); hi[c] = (std::max)(hi[c], v[i + c]); }
                  int ax = -1; float big = (std::max)(hi[0] - lo[0], (std::max)(hi[1] - lo[1], hi[2] - lo[2]));
                  for (int c = 0; c < 3; c++) if (big > 0 && hi[c] - lo[c] < 0.02f * big) ax = c;
                  Flat fl; fl.ax = ax; fl.big = big; for (int c = 0; c < 3; c++) fl.ctr[c] = 0.5f * (lo[c] + hi[c]);
                  fa = flat_axis.emplace(in.handle, fl).first;
              }
              const int k = fa->second.ax; if (in.backdrop) continue;
              if (k < 0) { solids.push_back(&in); continue; }
              const float *ctr = fa->second.ctr;
              const float *nrm = in.R[k], *fw = a.cam_R[1];
              if (fabsf(nrm[0] * fw[0] + nrm[1] * fw[1] + nrm[2] * fw[2]) > 0.5f) continue;   /* lying flat already (floor tiles) */
              int up = -1; float best = 0;                  /* the card's height axis: the one nearest world up */
              for (int c = 0; c < 3; c++) if (c != k && fabsf(in.R[c][2]) > best) { best = fabsf(in.R[c][2]); up = c; }
              if (up < 0) continue;
              const int third = 3 - k - up; const float sg = in.R[up][2] < 0 ? -1.f : 1.f;
              float mid0[3]; for (int c = 0; c < 3; c++) mid0[c] = in.S[0] * ctr[0] * in.R[0][c] + in.S[1] * ctr[1] * in.R[1][c] + in.S[2] * ctr[2] * in.R[2][c];
              float sz = 0.f; { auto m = meshes.find(in.handle); const std::vector<float> &v = m->second->v;
                  for (size_t i = 0; i + 2 < v.size(); i += 3) sz = (std::max)(sz, fabsf(v[i + up] - ctr[up])); }
              float upd[3] = {sg * a.cam_R[2][0], sg * a.cam_R[2][1], sg * a.cam_R[2][2]};
              const float off = sqrtf(mid0[0] * mid0[0] + mid0[1] * mid0[1]);
              const bool gate = off > 4.f * sz * fabsf(in.S[up]);
              if (gate) {   /* built off its origin: top towards the origin, in the screen plane */
                  float t[3] = {-mid0[0], -mid0[1], -mid0[2]}; const float dn = t[0] * fw[0] + t[1] * fw[1] + t[2] * fw[2];
                  for (int c = 0; c < 3; c++) t[c] -= dn * fw[c];
                  const float L = sqrtf(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
                  if (L > 0.f) for (int c = 0; c < 3; c++) upd[c] = sg * t[c] / L;
              }
              float det = in.R[0][0] * (in.R[1][1] * in.R[2][2] - in.R[1][2] * in.R[2][1]) - in.R[0][1] * (in.R[1][0] * in.R[2][2] - in.R[1][2] * in.R[2][0]) + in.R[0][2] * (in.R[1][0] * in.R[2][1] - in.R[1][1] * in.R[2][0]);
              const float rt[3] = {upd[1] * fw[2] - upd[2] * fw[1], upd[2] * fw[0] - upd[0] * fw[2], upd[0] * fw[1] - upd[1] * fw[0]};   /* screen right of the new up */
              for (int c = 0; c < 3; c++) { in.R[k][c] = -fw[c]; in.R[up][c] = upd[c]; in.R[third][c] = rt[c]; }
              float d2 = in.R[0][0] * (in.R[1][1] * in.R[2][2] - in.R[1][2] * in.R[2][1]) - in.R[0][1] * (in.R[1][0] * in.R[2][2] - in.R[1][2] * in.R[2][0]) + in.R[0][2] * (in.R[1][0] * in.R[2][1] - in.R[1][1] * in.R[2][0]);
              if ((det < 0) != (d2 < 0)) for (int c = 0; c < 3; c++) in.R[third][c] = -in.R[third][c];   /* keep a mirrored card mirrored, not flipped */
              for (int c = 0; c < 3; c++) in.T[c] += mid0[c] - (in.S[0] * ctr[0] * in.R[0][c] + in.S[1] * ctr[1] * in.R[1][c] + in.S[2] * ctr[2] * in.R[2][c]);
              const float h = sz * fabsf(in.S[up]);
              if (gate) {   /* the stargate: out over the tunnel door (it becomes the frame), lifted above it (Bobby 11-01 screenshot) */
                  /* fitted to its door (Bobby 11-01 "can it be made to match its frame"): the card is the door's 2000 x 2250 opening (it fills the
                     arch in 3D); from above the door is a 1000 x 3500 block. Squeezed to the door's 1000 depth about its middle, left at the opening's
                     2000 width, in the middle of the block (the brown ends frame it), lifted over the door's 3000 top */
                  const float dep = 1000.f / (2.f * h);
                  for (int c = 0; c < 3; c++) in.T[c] += -(dep - 1.f) * in.S[up] * ctr[up] * in.R[up][c] - 4000.f * fw[c];
                  in.S[up] *= dep;
              } else { Card cd; for (int c = 0; c < 3; c++) { cd.c[c] = in.T[c] + mid0[c]; cd.up[c] = sg * upd[c]; } cd.h = h; cards.push_back(cd); }
          }
          /* the ghosts' 3D eyes sit at the front of the ghost (its facing side), which from above is the card's edge, low on the body
             (Bobby 11-01 "dropped eyes to ghost waist"): onto the card's upper face, a little towards where the ghost looks */
          for (VPIX_Instance *e : solids) {
              auto fe = flat_axis.find(e->handle); if (fe == flat_axis.end()) continue;
              const float *ct = fe->second.ctr; float em[3];
              const float esz = fe->second.big * (std::max)(fabsf(e->S[0]), (std::max)(fabsf(e->S[1]), fabsf(e->S[2])));
              for (int c = 0; c < 3; c++) em[c] = e->T[c] + e->S[0] * ct[0] * e->R[0][c] + e->S[1] * ct[1] * e->R[1][c] + e->S[2] * ct[2] * e->R[2][c];
              const Card *best = nullptr; float bd = 0.f;
              for (const Card &cd : cards) { const float dx = em[0] - cd.c[0], dy = em[1] - cd.c[1], d = dx * dx + dy * dy;
                  if (d < 1.2f * cd.h * 1.2f * cd.h && (!best || d < bd)) { best = &cd; bd = d; } }
              if (!best || esz > 0.6f * best->h) continue;   /* eyes only, not the maze blocks beside a ghost */
              float want[3]; for (int c = 0; c < 3; c++) want[c] = best->c[c] + 0.3f * (em[c] - best->c[c]) + 0.4f * best->h * best->up[c];
              for (int c = 0; c < 2; c++) e->T[c] += want[c] - em[c];
          } }
        float R[3][3], T[3], P[16]; VPIX_Pose none;
        eye_camera(a, none, none, R, T);
        const float asp = win_h ? (float)win_w / win_h : 1.f;
        /* zoom to the maze: the game's aerial window was a small picture with its own lens (the main view's left the maze a speck in
           the middle, Bobby 11-01 screenshot). Fit the models' centres (not the cloud cards round it) with a margin for their size */
        { std::vector<float> needs;
          for (const VPIX_Instance &in : a.inst) {
              if (in.backdrop) continue;
              float d[3] = {in.T[0] - a.cam_T[0], in.T[1] - a.cam_T[1], in.T[2] - a.cam_T[2]};
              float x = d[0] * a.cam_R[0][0] + d[1] * a.cam_R[0][1] + d[2] * a.cam_R[0][2], y = d[0] * a.cam_R[1][0] + d[1] * a.cam_R[1][1] + d[2] * a.cam_R[1][2],
                    z = d[0] * a.cam_R[2][0] + d[1] * a.cam_R[2][1] + d[2] * a.cam_R[2][2];
              if (y > 1.f) needs.push_back((std::max)(fabsf(x), fabsf(z) * asp) / y);
          }
          /* the cloud cards ringing Pac-Man's maze are ordinary models, ~3x as far out: fit what lies within 2.2x the median (the pellets
             fill the maze evenly, so the median sits about half-way out) */
          if (!needs.empty()) { std::sort(needs.begin(), needs.end()); const float lim = 2.2f * needs[needs.size() / 2]; float need = 0.f;
              for (float n : needs) if (n <= lim) need = n;
              /* and the corners of those models: the temple's wedges all have their origin in the middle, so their centres alone zoomed onto the pit (Bobby 11-01) */
              { std::lock_guard<std::mutex> lk(mtx);
                for (const VPIX_Instance &in : a.inst) {
                  if (in.backdrop) continue;
                  auto m = meshes.find(in.handle); if (m == meshes.end()) continue;
                  auto to_need = [&](const float *w) { const float d[3] = {w[0] - a.cam_T[0], w[1] - a.cam_T[1], w[2] - a.cam_T[2]};
                      const float x = d[0] * a.cam_R[0][0] + d[1] * a.cam_R[0][1] + d[2] * a.cam_R[0][2], y = d[0] * a.cam_R[1][0] + d[1] * a.cam_R[1][1] + d[2] * a.cam_R[1][2],
                                  z = d[0] * a.cam_R[2][0] + d[1] * a.cam_R[2][1] + d[2] * a.cam_R[2][2];
                      return y > 1.f ? (std::max)(fabsf(x), fabsf(z) * asp) / y : 0.f; };
                  if (to_need(in.T) > lim) continue;
                  const std::vector<float> &v = m->second->v;
                  for (size_t i = 0; i + 2 < v.size(); i += 3) {
                      float w[3]; for (int c = 0; c < 3; c++) w[c] = in.T[c] + in.S[0] * v[i] * in.R[0][c] + in.S[1] * v[i + 1] * in.R[1][c] + in.S[2] * v[i + 2] * in.R[2][c];
                      need = (std::max)(need, to_need(w)); }
                } }
              if (need > 0.f) a.fov_deg = 2.f * atanf(need * 1.12f) * 57.29578f; } }
        frustum(a.fov_deg, asp, P);
        bool fb = rev_z && win_w > 0 && win_h > 0;
        if (fb && (desk_w != win_w || desk_h != win_h)) {
            free_fb(desk_fb); desk_w = win_w; desk_h = win_h;
            if (!make_eye_fb(desk_fb, desk_w, desk_h)) { rl("desktop depth FBO failed"); free_fb(desk_fb); }
        }
        fb = fb && desk_fb.fbo;
        glBindFramebuffer_(GL_FRAMEBUFFER, fb ? desk_fb.fbo : 0);
        glViewport(0, 0, win_w, win_h);
        { std::lock_guard<std::mutex> lk(mtx); draw_scene(a, P, R, T, win_w, win_h); draw_sprites(a, R, T); }
        if (fb) {
            glBindFramebuffer_(GL_READ_FRAMEBUFFER, desk_fb.fbo); glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, 0);
            glBlitFramebuffer_(0, 0, desk_w, desk_h, 0, 0, win_w, win_h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        }
        glBindFramebuffer_(GL_FRAMEBUFFER, 0);
    };
    EyeFB sbs_fb[2]; int sbs_rw = 0, sbs_rh = 0; bool sbs_ok = sbs && load_fbo();   /* VPIX_SBS: one target per eye */
    if (sbs && !sbs_ok) rl("SBS: no FBO support, flat window instead");

    /* ---- SteamVR ---- */
#ifdef VPIX_OPENVR
    vr::IVRSystem *sys = NULL;
#else
    void *sys = NULL;                      /* no OpenVR on this platform */
#endif
    EyeFB eyes[2]; uint32_t ew = 0, eh = 0;
    const char *sw_ = getenv("VPIX_SCREEN_W"), *sh_ = getenv("VPIX_SCREEN_H");
    if (sw_ && atof(sw_) > 0) screen_w = (float)atof(sw_);
    if (sh_ && atof(sh_) > 0) screen_h = (float)atof(sh_);
    const char *sc_ = getenv("VPIX_SCREEN_CLIP");
    if (sc_ && atof(sc_) > 0) clip_h = (float)atof(sc_);
    const char *sa_ = getenv("VPIX_SCREEN_ASPECT");
    if (sa_ && atof(sa_) > 0) screen_aspect = (float)atof(sa_);
    const char *ws = getenv("VPIX_WORLD_SCALE");
    if (ws && atof(ws) > 0) world_scale = (float)atof(ws);
    const char *ve = getenv("VPIX_VR");
#ifdef VPIX_OPENVR
    if (!(ve && atoi(ve) == 0) && vr::VR_IsHmdPresent() && load_fbo()) {
        vr::EVRInitError err = vr::VRInitError_None;
        sys = vr::VR_Init(&err, vr::VRApplication_Scene); vrsys = sys; if (sys) acts_init();
        if (!sys || !vr::VRCompositor()) { rl("VR_Init failed: %s", vr::VR_GetVRInitErrorAsEnglishDescription(err)); sys = NULL; }
        else {
            sys->GetRecommendedRenderTargetSize(&ew, &eh);
            bool ok = make_eye_fb(eyes[0], ew, eh) && make_eye_fb(eyes[1], ew, eh);
            rl("SteamVR up: eye target %ux%u, FBOs %s", ew, eh, ok ? "ok" : "FAILED");
            if (!ok) { vr::VR_Shutdown(); sys = NULL; }
            else SetWindowTextA(hw, "MallVR - Gainesphere Studios - SteamVR (left eye mirror)");
        }
    } else rl("VR off (VPIX_VR=0, no headset, or no FBO support)");
#else
    (void)ve; rl("VR off (this build has no OpenVR)");
#endif
    if (swi) swi(sys ? 0 : 1);             /* the compositor paces VR; never block on the monitor too */

    bool spect = getenv("VPIX_SPECTATOR") && atoi(getenv("VPIX_SPECTATOR")) > 0;
    int spec_ss = getenv("VPIX_SPEC_SS") ? atoi(getenv("VPIX_SPEC_SS")) : 2; if (spec_ss < 1) spec_ss = 1;
    float spec_tau = getenv("VPIX_SPEC_SMOOTH") ? (float)atof(getenv("VPIX_SPEC_SMOOTH")) : 0.15f;
    float spec_fov = getenv("VPIX_SPEC_FOV") ? (float)atof(getenv("VPIX_SPEC_FOV")) : 0.f;   /* 0 = the game's */
    EyeFB spec_fb; int spec_w = 0, spec_h = 0; VPIX_Pose spec_pose;
    VPIX_Frame cur; bool have = false;
    const char *shot = getenv("VPIX_SHOT");             /* base path: dump a BMP every 5 s of frames */
    unsigned long long next_shot = 0; int shot_no = 0;
    LARGE_INTEGER qf, q0, q1; QueryPerformanceFrequency(&qf); QueryPerformanceCounter(&q0);
#ifdef VPIX_OPENVR
    vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount];
#endif
    bool pad_was = false, menu_was = false, vr_start = false, lpad_was = false, lgrip_was = false, lturn_was = false, rpad_was = false, right_stick = false, aim_was = false, reach_was = false; int vr_coins = 0;
    load_settings();
    SbsAdj sa = sbs_env_adj(); int sbs_cur = sbs; bool sbs_help = false; double sbs_show = sbs ? 8.0 : 0.0; GLuint sbs_font = 0;
    if (settings.count("sbs_ipd")) sa.ipd = settings["sbs_ipd"];
    if (settings.count("sbs_zoom")) sa.zoom = settings["sbs_zoom"];
    if (settings.count("sbs_sep")) sa.sep = settings["sbs_sep"];
    if (settings.count("sbs_vy")) sa.vy = settings["sbs_vy"];
    if (settings.count("sbs_detail")) sa.detail = settings["sbs_detail"];
    if (settings.count("sbs_swap")) sa.swap = settings["sbs_swap"] != 0;
    if (settings.count("sbs_hud")) hud_m_live = settings["sbs_hud"];
    if (sbs) rl("SBS adjust: eyes %.0f mm, size %.0f%%, spacing %+.0f px, height %+.0f px, detail %.0f%%, swap %d, 2D depth %.1f m",
                sa.ipd, sa.zoom * 100, sa.sep, sa.vy, sa.detail * 100, sa.swap ? 1 : 0, hud_stereo_m());
    unsigned long long vr_frames = 0;
    double since_start = 0;
    while (running) {
#ifdef _WIN32
        MSG msg;
        while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessage(&msg); }
#else
        { int dw_ = 0, dh_ = 0; SDL_GL_GetDrawableSize(hw, &dw_, &dh_); if (dw_ > 0 && dh_ > 0) { win_w = dw_; win_h = dh_; } }   /* the window's size (SDL events are pumped by DOSBox-X's main loop) */
#endif
        QueryPerformanceCounter(&q1); double dt = (double)(q1.QuadPart - q0.QuadPart) / qf.QuadPart; q0 = q1;
        since_start += dt;
        float splash_a = (float)(since_start < SPLASH_SECS - 1 ? 1.0 : SPLASH_SECS - since_start);

        VPIX_Pose eye_pose[2], head_now;
#ifdef VPIX_OPENVR
        if (sys) {
            vr::VREvent_t ev;
            while (sys->PollNextEvent(&ev, sizeof(ev))) if (ev.eventType == vr::VREvent_Quit) { rl("SteamVR quit"); sys->AcknowledgeQuit_Exiting(); }
            vr::VRCompositor()->WaitGetPoses(poses, vr::k_unMaxTrackedDeviceCount, NULL, 0);
            /* the gun hand: right-hand controller, else any controller */
            vr::TrackedDeviceIndex_t ci = sys->GetTrackedDeviceIndexForControllerRole(vr::TrackedControllerRole_RightHand);
            /* only with no right-hand controller at all does any controller stand in. A right controller that just lost tracking
               for a moment keeps it (its last pose is held below): falling back then took the LEFT controller as the right hand
               (Bobby 10-28: "at one point my right arm became my left tracking wise", and the left arm vanished with it) */
            if (ci == vr::k_unTrackedDeviceIndexInvalid)
                for (vr::TrackedDeviceIndex_t i = 1; i < vr::k_unMaxTrackedDeviceCount; i++)
                    if (sys->GetTrackedDeviceClass(i) == vr::TrackedDeviceClass_Controller && poses[i].bPoseIsValid) { ci = i; break; }
            uint32_t btn = 0;
            float sx = 0, sy = 0;                      /* strafe / back, applied below */
            if (acts.ok) {
                /* right stick: up walk, down back, left/right smooth turn. Left stick: up walk,
                   down back, left/right strafe. Index: left touchpad press up/down aim trim,
                   right touchpad press arm reach (wands: left pad both). Trigger fires, A/B coin + start;
                   grips turn only on wands (the bindings decide). */
                VPIX_Acts a; acts_read(a); vr_voice_mute = a.voice_mute;
                if (pmenu_frame(a, dt)) a = VPIX_Acts();   /* in-game menu open (vpix_menu.h): hands at rest, no buttons */
                /* controllers without touchpads (Meta Quest Touch: aim_press on Y, no pad bound): while Y is held the sticks ARE the
                   pads - left stick = the aim pad, right stick = the reach pad - and you don't move or turn (bug list 10-24). An Index
                   pad touch always reports a position, so this never fires there. */
                if (a.aim && a.aimpad[0] == 0.f && a.aimpad[1] == 0.f) {
                    a.aimpad[0] = a.lmove[0]; a.aimpad[1] = a.lmove[1]; a.reach = true; a.reachpad[0] = a.rmove[0]; a.reachpad[1] = a.rmove[1];
                    a.lmove[0] = a.lmove[1] = a.rmove[0] = a.rmove[1] = 0.f;
                }
                input.throttle = a.thr; input.brake = a.brk; input.top = a.top; input.b2 = a.crouch; input.fire2 = a.mode;
                haptics_play();
                if (a.fire) btn |= VPIX_BTN_TRIGGER;
                /* Boxing special move ('when your special move bar is full and flashing, get in range and press both buttons' - its
                   help): the pod joystick's trigger + top button together. In VR a real trigger pull on EITHER controller presses
                   both; punching itself never needs the trigger (the left glove's trigger comes from the left hand's reach, HLE). */
                if (is_box() && (a.fire || a.mode || a.crouch)) btn |= VPIX_BTN_TRIGGER | VPIX_BTN_WALK;   /* + the game button (Index A, Bobby 10-20: a button is easy to hit) */
                crouch_set(a.crouch);                      /* hold to crouch (VPIX_CROUCH games only) */
                /* VPIX_TOP_BUTTONS (games.ps1 TopButtons, Ghost Train: the pod's top button moves the car):
                   right grip / right stick click / left trigger */
                static const bool top_btns = getenv("VPIX_TOP_BUTTONS") && atoi(getenv("VPIX_TOP_BUTTONS"));
                static const bool thumb_b = getenv("VPIX_THUMB_ON_B") && atoi(getenv("VPIX_THUMB_ON_B"));
                /* VPIX_DUAL_GUN (Phantom Freight): the left trigger is the left gun, not a top button */
                static const bool dual_gun_in = getenv("VPIX_DUAL_GUN") && atof(getenv("VPIX_DUAL_GUN")) > 0;
                /* VPIX_JUMP (Ghost Train Hunted, dev): the left trigger hops the cart instead of moving it (the right grip / stick click still
                   move); with VPIX_DUAL_GUN the left trigger is the left gun, so the hop is on B (the crouch button) */
                static const bool jump_in = getenv("VPIX_JUMP") && atoi(getenv("VPIX_JUMP"));
                input.jump = jump_in && (dual_gun_in ? a.crouch : a.mode);
                /* VPIX_MOVE_STICK=1 (Phantom Freight, Bobby 10-27: "make sure the press button to move works, it was stuck on, we need to be
                   able to slow down"): the right grip registers while just holding an Index controller, so the top button (move) never let
                   go. Move = the right stick pushed up or down (Bobby: "right stick push up down or in ... unless there is conflict"), let
                   go = the cart brakes, so a rider can stop anywhere; the grips don't move it. Not the stick click: on Index it is the
                   'mode' action = the left gun's trigger. A stays the jump (with VPIX_DUAL_GUN) */
                static const bool move_stick = getenv("VPIX_MOVE_STICK") && atoi(getenv("VPIX_MOVE_STICK"));
                /* VPIX_LTRIG_MOVE=1 (Phantom Freight with the sword in the left hand, Bobby 10-29: "the left trigger is making the gun shoot so
                   lets just make left trigger be move foward"): the left trigger moves the cart too (the HLE stops it firing) */
                static const bool ltrig_move = getenv("VPIX_LTRIG_MOVE") && atoi(getenv("VPIX_LTRIG_MOVE"));
                if (ltrig_move && a.mode) btn |= VPIX_BTN_WALK;
                if (move_stick) { if (fabsf(a.rmove[1]) > 0.4f) btn |= VPIX_BTN_WALK; }
                else if (top_btns && (a.top || (a.mode && !dual_gun_in && !jump_in))) btn |= VPIX_BTN_WALK;
                /* VPIX_LTRIG_THUMB (Zero Hour: reload = the rifle's thumb button): left trigger only - the right grip registers while just holding
                   an Index controller, so TopButtons reloaded non-stop in VR (Bobby 10-18 'reload was auto in vr') */
                static const bool ltrig_thumb = getenv("VPIX_LTRIG_THUMB") && atoi(getenv("VPIX_LTRIG_THUMB"));
                if (ltrig_thumb && a.mode) btn |= VPIX_BTN_WALK;   /* left trigger now has its own action (mode) */
                if (aim_modes()) {   /* VPIX_AIM_MODES (Total Recoil): left trigger or right stick click flips free / assisted aim; 1 tick = free, long buzz = assisted */
                    static bool mode_was = false;
                    if (a.mode && !mode_was) {
                        aim_mode ^= 1; save_settings(); rl("aim mode %s: %s", game_code().c_str(), aim_mode ? "assisted (old way)" : "free");
                        VPIX_Haptic(2, aim_mode ? 0.30f : 0.05f, 1.f);   /* both hands: right-stick-click-only players feel it too */
                    }
                    mode_was = a.mode;
                }
                float rx = a.rmove[0], ry = a.rmove[1], lsx = a.lmove[0], lsy = a.lmove[1];
                if (joy_axes()) {                          /* the sticks are the pod joystick's axes; click = top button */
                    if (a.walk) btn |= VPIX_BTN_WALK;
                    joy_in[0] = fabsf(lsx) >= fabsf(rx) || stick_turn() ? lsx : rx; joy_in[1] = fabsf(lsy) >= fabsf(ry) ? lsy : ry;
                    joy_r_in[0] = rx; joy_r_in[1] = ry; joy_l_in[0] = lsx; joy_l_in[1] = lsy;
                    for (float &v : joy_in) v = fabsf(v) < 0.15f ? 0.f : v;
                    if (!stick_turn()) rx = 0; ry = 0;       /* no stick turning (VPIX_STICK_TURN: the right stick's left/right turns) */
                } else
                if (lean_mm() > 0) {                       /* lean games: both sticks lean; stick click = the top button */
                    if (a.walk) btn |= VPIX_BTN_WALK;
                    lean_in[0] = fabsf(lsx) >= fabsf(rx) ? lsx : rx; lean_in[1] = fabsf(lsy) >= fabsf(ry) ? lsy : ry;
                    for (float &v : lean_in) v = fabsf(v) < 0.2f ? 0.f : (v - (v > 0 ? 0.2f : -0.2f)) / 0.8f;
                } else
                /* VPIX_THUMB_ON_B (games.ps1 ThumbOnB, Total Recoil): the pod's thumb button (its difficulty menu 'next') on stick
                   DOWN instead of stick up - stick up kept flipping the menu (Bobby 10-18: 'change the menu button from B to down') */
                if (thumb_b && ((ry < -0.5f && -ry >= fabsf(rx)) || (lsy < -0.5f && -lsy >= fabsf(lsx)))) btn |= VPIX_BTN_WALK;   /* stick DOWN = thumb button */
                if (thumb_b && (a.menu || a.crouch)) btn |= VPIX_BTN_WALK;   /* ... and A / B on either controller, for anyone looking for a button (Bobby 10-18) */
                if (a.walk || (!thumb_b && ((ry > 0.5f && ry >= fabsf(rx)) || (lsy > 0.5f && lsy >= fabsf(lsx))))) btn |= VPIX_BTN_WALK;
                else if (!(lean_mm() > 0) && !joy_axes()) { sx = lsx; sy = (std::min)((std::min)(ry, lsy), 0.f); }
                /* VPIX_TRIG_WALK (games.ps1 TrigWalk, Pac-Man): right trigger = walk forward, left trigger = walk back, for players who
                   find holding a stick up all game a strain (bug list 10-24). The sticks still work. */
                static const bool trig_walk = getenv("VPIX_TRIG_WALK") && atoi(getenv("VPIX_TRIG_WALK"));
                if (trig_walk && a.fire) btn |= VPIX_BTN_WALK;
                else if (trig_walk && a.brk > 0.5f) sy = -1.f;   /* the left trigger's pull (brake), not 'mode': a hard-pushed Index stick clicks = mode */
                /* lean / joystick-axis games: the sticks only lean / steer. The thumb_b if-chain above ends before this line, so Boxing's
                   stick back also slid the position back for good (Bobby 10-20 VR: 'stuck on back up ... stuck in a corner') */
                /* smooth turn: up to 120 degrees/s at full deflection (the stick offset turns too) */
                if (fabsf(rx) > 0.25f && fabsf(rx) >= fabsf(ry) * 0.5f) {
                    float r = (rx - (rx > 0 ? 0.25f : -0.25f)) / 0.75f;
                    snap_turn(-r * 2.0944f * (float)(std::min)(dt, 0.1));
                }
                if (a.trim && !lpad_was) trim_press(a.pad[0], a.pad[1]);      /* wands: one pad for both */
                lpad_was = a.trim;
                /* Index: left touchpad press up/down = aim trim; right touchpad press = arm reach
                   (right or up further, left or down closer) */
                /* Index touchpads have no real click: a touch near an edge counts once; lift the thumb
                   or bring it back to the middle for the next step */
                if (!a.aim || (fabsf(a.aimpad[1]) < 0.3f && fabsf(a.aimpad[0]) < 0.3f)) aim_was = false;
                else if (!aim_was && gun_nudge() && fabsf(a.aimpad[0]) > 0.6f && fabsf(a.aimpad[0]) > fabsf(a.aimpad[1])) {   /* left pad left/right: gun back / forward */
                    gun_dy += a.aimpad[0] > 0 ? 10.f : -10.f; save_settings(); rl("gun nudge %s: forward %.0f mm", game_code().c_str(), gun_dy);
                    VPIX_Haptic(1, 0.03f, 0.5f); aim_was = true;
                }
                else if (!aim_was && fabsf(a.aimpad[1]) > 0.6f) { trim_press(0.f, a.aimpad[1]); aim_was = true; }
                {
                    float d = fabsf(a.reachpad[0]) >= fabsf(a.reachpad[1]) ? a.reachpad[0] : a.reachpad[1];
                    if (!a.reach || fabsf(d) < 0.3f) reach_was = false;
                    else if (!reach_was && fabsf(d) > 0.6f) {
                        if (gun_nudge()) {   /* VPIX_GUN_NUDGE (Total Recoil): right pad left/right/up/down moves the gun 10 mm */
                            if (fabsf(a.reachpad[0]) >= fabsf(a.reachpad[1])) gun_dx += a.reachpad[0] > 0 ? 10.f : -10.f;
                            else gun_dz += a.reachpad[1] > 0 ? 10.f : -10.f;
                            save_settings(); rl("gun nudge %s: right %.0f mm, up %.0f mm", game_code().c_str(), gun_dx, gun_dz);
                            VPIX_Haptic(0, 0.03f, 0.5f);
                        } else trim_press(d, 0.f);
                        reach_was = true;
                    }
                }
                if (a.turnl && !lgrip_was) snap_turn(SNAP);
                lgrip_was = a.turnl;
                if (a.turnr && !pad_was) snap_turn(-SNAP);
                pad_was = a.turnr;
                if (a.menu && !menu_was) { vr_coins++; VPIX_Haptic(2, 0.08f, 0.8f); }   /* coin up / start: a click in both hands (Bobby 10-18) */
                menu_was = a.menu; vr_start = a.menu;
                static float llx = 9, lly = 9, lrx = 9, lry = 9; static int nlog = 0;   /* controller diagnosis */
                if (nlog < 400 && (fabsf(rx - lrx) > 0.3f || fabsf(ry - lry) > 0.3f || fabsf(lsx - llx) > 0.3f || fabsf(lsy - lly) > 0.3f)) {
                    rl("sticks right=(%.2f %.2f) left=(%.2f %.2f) pad=(%.2f %.2f) trim=%d", rx, ry, lsx, lsy, a.pad[0], a.pad[1], a.trim ? 1 : 0);
                }
                {   /* touchpads (aim / reach) for diagnosis */
                    static bool la = false, lr = false; static int npl = 0;
                    if (npl < 200 && (a.aim != la || a.reach != lr)) {
                        rl("pads aim touch=%d (%.2f %.2f) reach touch=%d (%.2f %.2f)", a.aim, a.aimpad[0], a.aimpad[1], a.reach, a.reachpad[0], a.reachpad[1]);
                        la = a.aim; lr = a.reach; npl++;
                    }
                    lrx = rx; lry = ry; llx = lsx; lly = lsy; nlog++;
                }
            } else {
            if (ci != vr::k_unTrackedDeviceIndexInvalid) {
                vr::VRControllerState_t st;
                if (sys->GetControllerState(ci, &st, sizeof(st))) {
                    uint64_t pr = st.ulButtonPressed;
                    /* right stick (Index): up = the game's own walk (toward the gun), down = step back,
                       left/right = strafe; clicking the stick also walks. Grips = 30 degree snap turn
                       (right grip right, left grip left). */
                    /* Index controllers have a touchpad (axis 0) AND a thumbstick: use the axis the
                       driver reports as a joystick, else axis 0 (wands, other controllers) */
                    int ax = stick_axis(ci);
                    sx = st.rAxis[ax].x; sy = st.rAxis[ax].y;
                    bool pad = (pr & vr::ButtonMaskFromId(ax ? (vr::EVRButtonId)(vr::k_EButton_Axis0 + ax) : vr::k_EButton_SteamVR_Touchpad)) != 0;
                    right_stick = ax != 0;
                    if (right_stick) {                 /* Index: the right touchpad (axis 0) does the trims */
                        bool tp = (pr & vr::ButtonMaskFromId(vr::k_EButton_SteamVR_Touchpad)) != 0;
                        if (tp && !rpad_was) trim_press(st.rAxis[0].x, st.rAxis[0].y);
                        rpad_was = tp;
                    }
                    if ((pr & vr::ButtonMaskFromId(vr::k_EButton_SteamVR_Trigger)) || st.rAxis[1].x > 0.6f) btn |= VPIX_BTN_TRIGGER;
                    /* the stick's direction wins: Index sticks can report a "click" when pushed far
                       over, so a click only walks while the stick is centred */
                    bool centred = fabsf(sx) < 0.3f && fabsf(sy) < 0.3f;
                    if (lean_mm() > 0) {           /* lean games (Boxing): the stick leans, never slides the position */
                        lean_in[0] = sx; lean_in[1] = sy;
                        for (float &v : lean_in) v = fabsf(v) < 0.2f ? 0.f : (v - (v > 0 ? 0.2f : -0.2f)) / 0.8f;
                        if (pad && centred) btn |= VPIX_BTN_WALK;
                        sx = sy = 0;
                    } else
                    if ((sy > 0.5f && sy >= fabsf(sx)) || (pad && centred)) { btn |= VPIX_BTN_WALK; sx = sy = 0; }
                    {   /* log the right stick when it changes noticeably (controller diagnosis) */
                        static float lx = 9, ly = 9; static bool lp = false; static int nlog = 0;
                        if (nlog < 400 && (fabsf(sx - lx) > 0.3f || fabsf(sy - ly) > 0.3f || pad != lp)) {
                            rl("right stick (axis %d) x=%.2f y=%.2f click=%d | axes 0=(%.2f %.2f) 2=(%.2f %.2f) 3=(%.2f %.2f) 4=(%.2f %.2f) btns=%llX",
                               ax, sx, sy, pad ? 1 : 0, st.rAxis[0].x, st.rAxis[0].y, st.rAxis[2].x, st.rAxis[2].y,
                               st.rAxis[3].x, st.rAxis[3].y, st.rAxis[4].x, st.rAxis[4].y, (unsigned long long)pr);
                            lx = sx; ly = sy; lp = pad; nlog++;
                        }
                    }
                    bool grip = (pr & vr::ButtonMaskFromId(vr::k_EButton_Grip)) != 0;
                    if (grip && !pad_was) snap_turn(-SNAP);
                    pad_was = grip;
                    bool menu = (pr & vr::ButtonMaskFromId(vr::k_EButton_ApplicationMenu)) != 0;
                    if (menu && !menu_was) vr_coins++;
                    menu_was = menu;
                    vr_start = menu;
                }
            }
            /* left controller: grip / thumbstick flick = snap turn; touchpad trims only without a right stick (wands) */
            vr::TrackedDeviceIndex_t li = sys->GetTrackedDeviceIndexForControllerRole(vr::TrackedControllerRole_LeftHand);
            if (li != vr::k_unTrackedDeviceIndexInvalid && li != ci) {
                vr::VRControllerState_t st;
                if (sys->GetControllerState(li, &st, sizeof(st))) {
                    bool pad = (st.ulButtonPressed & vr::ButtonMaskFromId(vr::k_EButton_SteamVR_Touchpad)) != 0;
                    bool grip = (st.ulButtonPressed & vr::ButtonMaskFromId(vr::k_EButton_Grip)) != 0;
                    if (grip && !lgrip_was) snap_turn(SNAP);
                    lgrip_was = grip;
                    /* left thumbstick (Index; the touchpad on axis 0 keeps the aim trims): flick left/right
                       = 30 degree snap turn, one per flick */
                    int lax = stick_axis(li);
                    if (lax) {
                        float tx = st.rAxis[lax].x;
                        if (!lturn_was && fabsf(tx) > 0.7f) { snap_turn(tx > 0 ? -SNAP : SNAP); lturn_was = true; }
                        else if (fabsf(tx) < 0.3f) lturn_was = false;
                    }
                    float py = st.rAxis[0].y, lx = st.rAxis[0].x;
                    if (pad && !lpad_was && !right_stick) trim_press(lx, py);   /* wands: trims stay on the left pad */
                    lpad_was = pad;
                }
            }
            }   /* legacy input */
            const vr::TrackedDevicePose_t &hp = poses[vr::k_unTrackedDeviceIndex_Hmd];
            if (hp.bPoseIsValid) {
                head_now = vr_to_pose(hp.mDeviceToAbsoluteTracking);
                head_xy_now[0] = head_now.p[0]; head_xy_now[1] = head_now.p[1];
                for (int e = 0; e < 2; e++)
                    eye_pose[e] = vr_to_pose(mul34(hp.mDeviceToAbsoluteTracking, sys->GetEyeToHeadTransform((vr::EVREye)e)));
            }
            /* back / strafe: slide the tracked position along the head's heading, as if stepping;
               the games move the player with the head tracker (physical walking) */
            static const bool no_walk = getenv("VPIX_NOWALK") && atoi(getenv("VPIX_NOWALK"));   /* rail / ring games */
            if (head_now.valid && !no_walk) {
                const float DZ = 0.25f, SPEED = 1400.f;      /* mm/s at full deflection */
                auto dz = [&](float v) { return fabsf(v) < DZ ? 0.f : (v - (v > 0 ? DZ : -DZ)) / (1 - DZ); };
                float back = sy < 0 ? dz(sy) : 0.f, side = dz(sx);
                if (walk_turn_set(back, side, btn)) back = side = 0;
                float fx = head_now.R[1][0], fy = head_now.R[1][1], fl = sqrtf(fx * fx + fy * fy);
                if (fl > 0.1f && (back != 0 || side != 0)) {
                    fx /= fl; fy /= fl;                      /* right = forward turned -90 degrees */
                    float step = SPEED * (float)(std::min)(dt, 0.1);
                    loco[0] += (fx * back + fy * side) * step;
                    loco[1] += (fy * back - fx * side) * step;
                }
            }
            std::lock_guard<std::mutex> lk(in_mtx);
            if (head_now.valid) input.head = head_now;
            if (ci != vr::k_unTrackedDeviceIndexInvalid && poses[ci].bPoseIsValid) input.hand = vr_to_pose(poses[ci].mDeviceToAbsoluteTracking);
            stick_twist(input.hand);
            {   /* the left controller as a second hand (VPIX_TWO_HANDS, Boxing: either hand punches) */
                vr::TrackedDeviceIndex_t li = sys->GetTrackedDeviceIndexForControllerRole(vr::TrackedControllerRole_LeftHand);
                /* no left-hand role (ride 5 log: "left controller LOST (role index -1, right 3)" from the start and never back, Bobby
                   10-28: "the left arm ... keeps just going away"): SteamVR can leave a controller without a hand role; then the other
                   tracked controller that isn't the right hand is the left */
                if (li == vr::k_unTrackedDeviceIndexInvalid)
                    for (vr::TrackedDeviceIndex_t i = 1; i < vr::k_unMaxTrackedDeviceCount; i++)
                        if (i != ci && sys->GetTrackedDeviceClass(i) == vr::TrackedDeviceClass_Controller && poses[i].bPoseIsValid) { li = i; break; }
                /* a short tracking dropout (under 1 s) keeps the last pose instead of hiding the hand (the left arm "disappearing at
                   times", Bobby 10-28) */
                static VPIX_Pose last2; static double last2_t = -10.0; static double now_t = 0.0; now_t += dt;
                if (li != vr::k_unTrackedDeviceIndexInvalid && li != ci && poses[li].bPoseIsValid) { input.hand2 = vr_to_pose(poses[li].mDeviceToAbsoluteTracking); last2 = input.hand2; last2_t = now_t; }
                else input.hand2 = (li != vr::k_unTrackedDeviceIndexInvalid && li != ci && now_t - last2_t < 12.0) ? last2 : VPIX_Pose();   /* 12 s (10-29 log: the left controller itself drops its pose ~10 s at a time) */
                /* 3 s now (ride 3, Bobby 10-28: the sword arm "at times it disapears"; held low at the side the controller can drop
                   out of the base stations' view for longer than 1 s). Logged, to see next ride whether it is that. */
                {   /* dev: every SteamVR device every 10 s, 30 times (the left hand that keeps going away, Bobby 10-29) */
                    static double next_dev = 2.0; static int ndev = 0;
                    if (now_t > next_dev && ndev < 30) { next_dev = now_t + 10.0; ndev++; std::string ds;
                        for (vr::TrackedDeviceIndex_t i = 0; i < 16; i++) { const int cl = (int)sys->GetTrackedDeviceClass(i); if (!cl) continue;
                            char b[64]; snprintf(b, sizeof(b), " [%u cls %d role %d %s%s]", (unsigned)i, cl, (int)sys->GetControllerRoleForTrackedDeviceIndex(i),
                                                 poses[i].bPoseIsValid ? "pose" : "nopose", sys->IsTrackedDeviceConnected(i) ? "" : " off"); ds += b; }
                        rl("VR devices t=%.0f:%s (left role -> %d, right -> %d)", now_t, ds.c_str(), (int)li, (int)ci); } }
                static bool was2 = true; static int nlost = 0; const bool real2 = li != vr::k_unTrackedDeviceIndexInvalid && li != ci && poses[li].bPoseIsValid;
                if (real2 != was2) { was2 = real2; if (nlost < 40) { nlost++; rl("left controller %s (role index %d, right %d)", real2 ? "tracked" : "LOST", (int)li, (int)ci); } }
            }
            input.buttons = btn; input.coins = vr_coins; input.start = vr_start; input.vr = true; input.gun_pitch = gun_pitch; input.hand_reach = hand_reach; input.hand_zr = hand_zr; input.punch_gain = punch_gain; input.spread_mm = spread_mm; input.gun_dx = gun_dx; input.gun_dz = gun_dz; input.gun_dy = gun_dy; input.aim_mode = aim_mode;
            input.crouch_mm = crouch_now;
            input.voice_mute = vr_voice_mute;
            if (head_now.valid) lean_update(head_now);
            input.loco[0] = loco[0] + lean_off[0]; input.loco[1] = loco[1] + lean_off[1]; input.walk_yaw = walk_yaw; input.joy[0] = joy_in[0]; input.joy[1] = joy_in[1]; input.joy_r[0] = joy_r_in[0]; input.joy_r[1] = joy_r_in[1]; input.joy_l[0] = joy_l_in[0]; input.joy_l[1] = joy_l_in[1];
            arrow_trims();
        } else
#endif
        {
            desktop_input(dt, have ? &cur : NULL);
            head_now = desk_head; eye_pose[0] = desk_head;
        }

        rq_apply();
        {
            std::lock_guard<std::mutex> lk(pend_mtx);
            if (have_pending) { std::swap(cur, pending); have_pending = false; have = true;
                static unsigned long nfl = 0; if (getenv("VPIX_FRAMELOG") && nfl++ % 300 == 0)
                    rl("frame %lu inst %u blits %u in_head %d camT=(%.0f %.0f %.0f)", cur.frame, (unsigned)cur.inst.size(), (unsigned)cur.blits.size(), cur.in_head ? 1 : 0, cur.cam_T[0], cur.cam_T[1], cur.cam_T[2]); }
        }
        {   /* VPIX_RATELOG=1 (dev): draws and game frames per second, every 5 s (Pac-Man VR felt slow while the game held 60) */
            static const bool ratelog = getenv("VPIX_RATELOG") && atoi(getenv("VPIX_RATELOG"));
            static unsigned long draws = 0, f0 = 0; static ULONGLONG t0 = 0; draws++;
            if (ratelog) { ULONGLONG t = GetTickCount64(); if (!t0) { t0 = t; f0 = cur.frame; }
                if (t - t0 >= 5000) { rl("rate: %.1f draws/s, game %.1f frames/s", draws * 1000.0 / (t - t0), (cur.frame - f0) * 1000.0 / (t - t0)); t0 = t; draws = 0; f0 = cur.frame; } }
        }
        if (have) hold_update(cur, input.hand);           /* VPIX_HOLD_VIEW: frozen game camera (round over) */
        const VPIX_Frame &vf0 = have ? hold_apply(cur) : cur;   /* only this thread writes input */
        const VPIX_Frame &vf1 = (have && sys) ? glove_apply(vf0, head_now, input.hand, input.hand2) : vf0;   /* VPIX_BOX_GLOVE_TRACK */
        const VPIX_Frame &vf = have ? dual_guns_apply(vf1, head_now, input.hand, input.hand2, input.gun_pitch) : vf1;   /* VPIX_DUAL_GUN_MODEL */
        if (!aer_init) { aer_init = true; aer_on = sys != nullptr || (getenv("VPIX_AERIAL_WIN") && atoi(getenv("VPIX_AERIAL_WIN"))); }   /* VPIX_AERIAL_WIN=1 (dev): the window starts on it */
        { const bool k = focused() && (GetAsyncKeyState('V') & 0x8000) != 0;
          if (k && !aer_vwas && vf.aer) { aer_on = !aer_on; rl("window view: %s (V)", aer_on ? "spectator (game's aerial camera)" : "player"); } aer_vwas = k; }
#ifdef VPIX_OPENVR
        if (sys) {
            for (int e = 0; e < 2; e++) {
                glBindFramebuffer_(GL_FRAMEBUFFER, eyes[e].fbo);
                float P[16];
                vr::HmdMatrix44_t pm = sys->GetProjectionMatrix((vr::EVREye)e, z_near, 400000.f);
                for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) P[j * 4 + i] = pm.m[i][j];
                rev_proj(P);                                   /* VPIX_DEPTH_FIX: z row -> reversed infinite */
                if (have) {
                    float R[3][3], T[3];
                    eye_camera(vf, eye_pose[e], head_now, R, T); { static float vt0[3]; if (e == 0) memcpy(vt0, T, sizeof(vt0)); else stereo_note(vt0, T, -1.f); }
                    if (hud_stereo_m() > 0.f) {   /* VPIX_HUD_STEREO: head centre = between the two eye cameras; its offset in this eye's GL coords */
                        float R2[3][3], T2[3]; eye_camera(vf, eye_pose[1 - e], head_now, R2, T2);
                        static const float C[3][3] = {{1, 0, 0}, {0, 0, 1}, {0, -1, 0}};
                        float d[3], CR[3][3]; for (int i = 0; i < 3; i++) d[i] = 0.5f * (T2[i] - T[i]);
                        mat_mul3(C, R, CR); for (int i = 0; i < 3; i++) hud_off[i] = CR[i][0] * d[0] + CR[i][1] * d[1] + CR[i][2] * d[2];
                    }
                    std::lock_guard<std::mutex> lk(mtx);       /* meshes/textures may be added meanwhile */
                    draw_scene(vf, P, R, T, ew, eh);
                    draw_sprites(vf, R, T);
                    draw_static(vf, P);
                    draw_flic(vf, P);
                    draw_blits(vf, P);
                    draw_sprites(vf, R, T, 2); glDepthFunc(rev_z ? GL_GEQUAL : GL_LEQUAL);   /* MallVR titles on top */
                } else { glViewport(0, 0, ew, eh); glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT); }
                draw_splash(P, splash_a);
                if (e == 0 && shot && have && GetTickCount64() >= next_shot) {   /* VPIX_SHOT: the left eye too, as the headset shows it */
                    char p[512]; snprintf(p, sizeof(p), "%s%03d_eye.bmp", shot, shot_no); save_bmp(p, ew, eh); }
                glBindFramebuffer_(GL_FRAMEBUFFER, 0);
                vr::Texture_t tx = {(void *)(uintptr_t)eyes[e].tex, vr::TextureType_OpenGL, vr::ColorSpace_Gamma};
                vr::EVRCompositorError ce = vr::VRCompositor()->Submit((vr::EVREye)e, &tx);
                if (ce != vr::VRCompositorError_None && vr_frames < 5) rl("Submit eye %d error %d", e, (int)ce);
            }
            glFlush();
            /* mirror the left eye, letterboxed into the window (the spectator view replaces it) */
            if (!spect && aer_on && have && vf.aer) draw_aerial(vf); else
            if (!spect) {
            glBindFramebuffer_(GL_READ_FRAMEBUFFER, eyes[0].fbo); glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, 0);
            glViewport(0, 0, win_w, win_h); glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
            int dw = win_w, dh = (int)((double)win_w * eh / ew);
            if (dh > win_h) { dh = win_h; dw = (int)((double)win_h * ew / eh); }
            glBlitFramebuffer_(0, 0, ew, eh, (win_w - dw) / 2, (win_h - dh) / 2, (win_w + dw) / 2, (win_h + dh) / 2, GL_COLOR_BUFFER_BIT, GL_LINEAR);
            glBindFramebuffer_(GL_FRAMEBUFFER, 0);
            }
            vr_frames++;
        } else
#endif
        if (have && sbs_ok) {
            /* VPIX_SBS: each eye rendered at the game's 4:3 into its own target, then placed in its half of the window */
            if (focused()) {                            /* the adjust keys (one step per press), saved at once */
                static bool was[13] = {};
                static const int K[13] = {VK_F1, VK_F2, VK_F3, VK_F4, VK_F5, VK_F6, VK_F7, VK_F8, VK_F9, VK_F10, VK_F11, VK_F12, VK_NEXT};
                bool any = false;
                for (int i = 0; i < 13; i++) {
                    const bool d = (GetAsyncKeyState(K[i]) & 0x8000) != 0, hit = d && !was[i]; was[i] = d;
                    if (!hit) continue;
                    any = true;
                    switch (i) {
                    case 0: sbs_help = !sbs_help; break;
                    case 1: sa.ipd = (std::max)(0.f, sa.ipd - 4.f); break;
                    case 2: sa.ipd = (std::min)(200.f, sa.ipd + 4.f); break;
                    case 3: sa.zoom = (std::max)(0.4f, sa.zoom - 0.05f); break;
                    case 4: sa.zoom = (std::min)(1.f, sa.zoom + 0.05f); break;
                    case 5: sa.sep -= 4.f; break;
                    case 6: sa.sep += 4.f; break;
                    case 7: sa.vy -= 4.f; break;
                    case 8: sa.vy += 4.f; break;
                    case 9: sa.swap = !sa.swap; break;
                    case 10: sbs_cur = sbs_cur == 2 ? 1 : 2; break;
                    case 11: { static const float st[5] = {0.f, 1.f, 1.5f, 2.5f, 4.f}; int k = 0; while (k < 5 && st[k] <= hud_stereo_m() + 0.01f) k++; hud_m_live = st[k % 5]; break; }
                    case 12: if (mons.size() > 1) {     /* next display: the window takes its size */
                                 mon_i = (mon_i + 1) % (int)mons.size(); const VRect &m = mons[mon_i];
                                 sbs_h = m.bottom - m.top;
#ifdef _WIN32
                                 SetWindowPos(hw, HWND_TOPMOST, m.left, m.top, m.right - m.left, sbs_h + 1, SWP_SHOWWINDOW);
#else
                                 SDL_SetWindowPosition(hw, m.left, m.top); SDL_SetWindowSize(hw, m.right - m.left, sbs_h + 1);
#endif
                                 rl("SBS: moved to display %d (%ld, %ld) %ld x %d", mon_i + 1, m.left, m.top, m.right - m.left, sbs_h);
                             } break;
                    }
                }
                { static bool pu = false, hm = false; const bool u = (GetAsyncKeyState(VK_PRIOR) & 0x8000) != 0, h = (GetAsyncKeyState(VK_HOME) & 0x8000) != 0;
                  if (u && !pu) { sa.detail = sa.detail > 0.9f ? 0.75f : sa.detail > 0.6f ? 0.5f : 1.f; any = true; }   /* render detail: slow PCs */
                  if (h && !hm) { sa = sbs_env_adj(); hud_m_live = -1.f; sbs_cur = sbs; any = true; }                      /* everything back to the start values */
                  pu = u; hm = h; }
                if (any) {
                    sbs_show = 4.0;
                    settings["sbs_ipd"] = sa.ipd; settings["sbs_zoom"] = sa.zoom; settings["sbs_sep"] = sa.sep; settings["sbs_vy"] = sa.vy;
                    settings["sbs_detail"] = sa.detail; settings["sbs_swap"] = sa.swap ? 1.f : 0.f; settings["sbs_hud"] = hud_stereo_m();
                    save_settings();
                    rl("SBS adjust: %s, eyes %.0f mm, size %.0f%%, spacing %+.0f px, height %+.0f px, detail %.0f%%, swap %d, 2D depth %.1f m", sbs_cur == 2 ? "half" : "full",
                       sa.ipd, sa.zoom * 100, sa.sep, sa.vy, sa.detail * 100, sa.swap ? 1 : 0, hud_stereo_m());
                }
            }
            if (sbs_show > 0) sbs_show -= dt;
            const int half = win_w / 2, H = (std::min)(win_h, sbs_h), y0 = win_h - H;   /* the popup's spare row is the bottom one */
            const float A = screen_aspect;
            int dw, dh;                                 /* the eye's picture in the window */
            if (sbs_cur == 2) { dh = H; dw = (int)(H * A / 2 + 0.5f); if (dw > half) { dw = half; dh = (int)(2 * half / A + 0.5f); } }
            else { dw = half; dh = (int)(half / A + 0.5f); if (dh > H) { dh = H; dw = (int)(H * A + 0.5f); } }
            dw = (int)(dw * sa.zoom + 0.5f); dh = (int)(dh * sa.zoom + 0.5f);
            /* half: rendered at the shown 4:3, the blit squeezes it; detail < 1 renders fewer pixels and the blit scales them up */
            const int rw = (std::max)(64, (int)((sbs_cur == 2 ? 2 * dw : dw) * sa.detail + 0.5f)), rh = (std::max)(48, (int)(dh * sa.detail + 0.5f));
            if (rw != sbs_rw || rh != sbs_rh) {
                for (int e = 0; e < 2; e++) { free_fb(sbs_fb[e]); if (!make_eye_fb(sbs_fb[e], rw, rh)) rl("SBS eye target %d failed", e); }
                sbs_rw = rw; sbs_rh = rh; rl("SBS eyes %d x %d, shown %d x %d in each %d x %d half", rw, rh, dw, dh, half, H);
            }
            if (!sbs_font) {                            /* the readout's letters: the window's GDI font as GL display lists */
                sbs_font = glGenLists(96);
#ifdef _WIN32
                HFONT fnt = CreateFontA(-26, 0, 0, 0, FW_BOLD, 0, 0, 0, ANSI_CHARSET, 0, 0, NONANTIALIASED_QUALITY, 0, "Arial");
                HGDIOBJ old = SelectObject(dc, fnt); wglUseFontBitmapsA(dc, 32, 96, sbs_font); SelectObject(dc, old); DeleteObject(fnt);
#else
                for (int i = 0; i < 96; i++) { glNewList(sbs_font + i, GL_COMPILE); glEndList(); }   /* TODO: no GDI font here, the SBS readout text is not drawn yet */
#endif
            }
            const float ipd = sa.ipd;
            float P[16], R[2][3][3], T[2][3];
            frustum(vf.fov_deg, A, P);
            for (int e = 0; e < 2; e++) {               /* eye = the head moved half the eye distance along its own right axis */
                VPIX_Pose ep = eye_pose[0]; const float o = (e ? 0.5f : -0.5f) * ipd;
                for (int k = 0; k < 3; k++) ep.p[k] += o * ep.R[0][k];
                desk_view = true; eye_camera(vf, ep, head_now, R[e], T[e]); desk_view = false;
            }
            stereo_note(T[0], T[1], ipd);
            std::lock_guard<std::mutex> lk(mtx);
            for (int e = 0; e < 2; e++) {
                if (hud_stereo_m() > 0.f) {             /* VPIX_HUD_STEREO: as in the headset, the 2D layer sits at a depth from the head centre */
                    static const float C[3][3] = {{1, 0, 0}, {0, 0, 1}, {0, -1, 0}};
                    float d[3], CR[3][3]; for (int i = 0; i < 3; i++) d[i] = 0.5f * (T[1 - e][i] - T[e][i]);
                    mat_mul3(C, R[e], CR); for (int i = 0; i < 3; i++) hud_off[i] = CR[i][0] * d[0] + CR[i][1] * d[1] + CR[i][2] * d[2];
                }
                glBindFramebuffer_(GL_FRAMEBUFFER, sbs_fb[e].fbo);
                draw_scene(vf, P, R[e], T[e], rw, rh);
                draw_sprites(vf, R[e], T[e]);
                draw_static(vf, P);
                draw_flic(vf, P);
                draw_blits(vf, P);
                draw_sprites(vf, R[e], T[e], 2); glDepthFunc(rev_z ? GL_GEQUAL : GL_LEQUAL);   /* MallVR titles on top */
                draw_desk_dot(vf, P);
                draw_splash(P, splash_a);
            }
            hud_off[0] = hud_off[1] = hud_off[2] = 0.f;
            glBindFramebuffer_(GL_FRAMEBUFFER, 0);
            glViewport(0, 0, win_w, win_h); glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
            for (int e = 0; e < 2; e++) {               /* half e shows eye e (F10: the other); spacing moves the pictures apart / together */
                const int x0 = e * half + (half - dw) / 2 + (int)(e ? sa.sep : -sa.sep), y1 = y0 + (H - dh) / 2 + (int)sa.vy;
                glBindFramebuffer_(GL_READ_FRAMEBUFFER, sbs_fb[sa.swap ? 1 - e : e].fbo); glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, 0);
                glBlitFramebuffer_(0, 0, rw, rh, x0, y1, x0 + dw, y1 + dh, GL_COLOR_BUFFER_BIT, (sbs_cur == 2 || rw != dw) ? GL_LINEAR : GL_NEAREST);
            }
            glBindFramebuffer_(GL_FRAMEBUFFER, 0);
            if (sbs_help || sbs_show > 0) {             /* readout, window pixels: the same place in both halves (reads as far away) */
                char ln[12][96]; int n = 0;
                snprintf(ln[n++], 96, "MALLVR 3D: %s   (F11 SBS / HALF-SBS)", sbs_cur == 2 ? "HALF-SBS" : "SBS");
                snprintf(ln[n++], 96, "EYE DISTANCE %.0f MM   F2 - / F3 +", sa.ipd);
                snprintf(ln[n++], 96, "PICTURE SIZE %.0f%%   F4 - / F5 +", sa.zoom * 100);
                snprintf(ln[n++], 96, "LENS SPACING %+.0f   F6 CLOSER / F7 APART", sa.sep);
                snprintf(ln[n++], 96, "HEIGHT %+.0f   F8 DOWN / F9 UP", sa.vy);
                snprintf(ln[n++], 96, "EYES %s   F10 SWAP", sa.swap ? "SWAPPED" : "NORMAL");
                if (hud_stereo_m() > 0.f) snprintf(ln[n++], 96, "TEXT DEPTH %.1f M   F12", hud_stereo_m()); else snprintf(ln[n++], 96, "TEXT DEPTH FLAT   F12");
                snprintf(ln[n++], 96, "DETAIL %.0f%%   PAGE UP (LOWER = FASTER)", sa.detail * 100);
                snprintf(ln[n++], 96, "NEXT SCREEN   PAGE DOWN");
                snprintf(ln[n++], 96, "RESET   HOME     HIDE   F1     QUIT   ESC");
                glViewport(0, 0, win_w, win_h);
                glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, win_w, 0, win_h, -1, 1);
                glMatrixMode(GL_MODELVIEW); glLoadIdentity();
                glDisable(GL_DEPTH_TEST); glDisable(GL_TEXTURE_2D); glDisable(GL_FOG); glDisable(GL_LIGHTING); glDisable(GL_ALPHA_TEST); glDisable(GL_CULL_FACE);
                const float lh = 30.f, bw = (float)half - 60.f, top = y0 + H * 0.5f + n * lh * 0.5f;
                for (int e = 0; e < 2; e++) {
                    const float bx = e * half + (half - bw) * 0.5f;
                    glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                    glColor4f(0, 0, 0, 0.75f); glRectf(bx, top - n * lh - 10.f, bx + bw, top + 8.f);
                    glDisable(GL_BLEND);
                    for (int i = 0; i < n; i++) {
                        if (i == 0) glColor3f(1.f, 0.85f, 0.f); else glColor3f(1.f, 1.f, 1.f);
                        glRasterPos2f(bx + 14.f, top - (i + 1) * lh + 6.f); glListBase(sbs_font - 32); glCallLists((GLsizei)strlen(ln[i]), GL_UNSIGNED_BYTE, ln[i]);
                    }
                }
                glEnable(GL_DEPTH_TEST);
            }
            glBindFramebuffer_(GL_FRAMEBUFFER, 0);
        } else if (have && aer_on && vf.aer) {
            draw_aerial(vf);
        } else if (have) {
            float R[3][3], T[3], P[16];
            desk_view = true; eye_camera(vf, eye_pose[0], head_now, R, T); desk_view = false;
            frustum(vf.fov_deg, win_h ? (float)win_w / win_h : 1.f, P);
            bool fb = rev_z && win_w > 0 && win_h > 0;      /* the window's own depth buffer is 24-bit fixed */
            if (fb && (desk_w != win_w || desk_h != win_h)) {
                free_fb(desk_fb); desk_w = win_w; desk_h = win_h;
                if (!make_eye_fb(desk_fb, desk_w, desk_h)) { rl("desktop depth FBO failed"); free_fb(desk_fb); }
            }
            fb = fb && desk_fb.fbo;
            if (fb) glBindFramebuffer_(GL_FRAMEBUFFER, desk_fb.fbo);
            std::lock_guard<std::mutex> lk(mtx);
            static const char *zf = getenv("VPIX_ZFIGHT"); static unsigned long long next_zf = 0; static int zf_no = 0;
            if (zf && *zf && GetTickCount64() >= next_zf) {
                char zp[512]; snprintf(zp, sizeof(zp), "%s%03d_f%lu.bmp", zf, zf_no++, cur.frame);
                zfight_probe(vf, P, R, T, win_w, win_h, fb, zp); next_zf = GetTickCount64() + 5000;
            }
            draw_scene(vf, P, R, T, win_w, win_h);
            draw_sprites(vf, R, T);
            draw_static(vf, P);
            draw_flic(vf, P);
            draw_blits(vf, P);
            draw_sprites(vf, R, T, 2); glDepthFunc(rev_z ? GL_GEQUAL : GL_LEQUAL);   /* MallVR titles on top */
            draw_desk_dot(vf, P);
            draw_ref_view(win_w, win_h);
            draw_splash(P, splash_a);
            if (fb) {
                glBindFramebuffer_(GL_READ_FRAMEBUFFER, desk_fb.fbo); glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, 0);
                glBlitFramebuffer_(0, 0, desk_w, desk_h, 0, 0, win_w, win_h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
                glBindFramebuffer_(GL_FRAMEBUFFER, 0);
            }
        } else {
            glViewport(0, 0, win_w, win_h); glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
            float P[16]; frustum(60.f, win_h ? (float)win_w / win_h : 1.f, P);
            draw_splash(P, splash_a);
        }
        if (spect && have) {
            if (!spec_w) { spec_w = win_w * spec_ss; spec_h = win_h * spec_ss;
                           if (!make_eye_fb(spec_fb, spec_w, spec_h)) { rl("spectator FBO failed"); spect = false; }
                           else rl("spectator view %dx%d (x%d), smoothing %.2f s", win_w, win_h, spec_ss, spec_tau); }
        }
        if (spect && have) {
            smooth_pose(spec_pose, eye_pose[0], dt, spec_tau);
            float R[3][3], T[3], P[16];
            eye_camera(vf, spec_pose, head_now, R, T);
            frustum(spec_fov > 0 ? spec_fov : vf.fov_deg, (float)spec_w / spec_h, P);
            glBindFramebuffer_(GL_FRAMEBUFFER, spec_fb.fbo);
            {
                std::lock_guard<std::mutex> lk(mtx);
                draw_scene(vf, P, R, T, spec_w, spec_h);
                draw_sprites(vf, R, T);
                draw_static(vf, P);
                draw_flic(vf, P);
                draw_blits(vf, P);
            }
            draw_splash(P, splash_a);
            glBindFramebuffer_(GL_READ_FRAMEBUFFER, spec_fb.fbo); glBindFramebuffer_(GL_DRAW_FRAMEBUFFER, 0);
            glViewport(0, 0, win_w, win_h);
            glBlitFramebuffer_(0, 0, spec_w, spec_h, 0, 0, win_w, win_h, GL_COLOR_BUFFER_BIT, GL_LINEAR);
            glBindFramebuffer_(GL_FRAMEBUFFER, 0);
        }
        if (shot && have && (GetTickCount64() >= next_shot || bot_shot_now.exchange(false))) {
            char p[512]; snprintf(p, sizeof(p), "%s%03d_f%lu.bmp", shot, shot_no++, cur.frame);
            static const unsigned long long shot_ms = getenv("VPIX_SHOT_MS") ? strtoull(getenv("VPIX_SHOT_MS"), NULL, 10) : 5000;   /* dev: shot interval */
            save_bmp(p); next_shot = GetTickCount64() + shot_ms;
        }
#ifdef _WIN32
        SwapBuffers(dc);
#else
        SDL_GL_SwapWindow(hw);
#endif
        if (!swi && !sys) Sleep(10);
    }
#ifdef VPIX_OPENVR
    if (sys) vr::VR_Shutdown();
#endif
#ifdef _WIN32
    wglMakeCurrent(NULL, NULL); wglDeleteContext(rc); ReleaseDC(hw, dc); DestroyWindow(hw);
#else
    if (g_rel) { SDL_SetRelativeMouseMode(SDL_FALSE); g_rel = false; }
    SDL_GL_MakeCurrent(hw, NULL); SDL_GL_DeleteContext(rc); g_win = NULL; SDL_DestroyWindow(hw);
#endif
}

} // namespace

float VPIX_Render_ModelMinZ(uint32_t handle, const float R[3][3], const float S[3], const float T[3]) {
    auto it = meshes.find(handle);          /* read on the HLE thread, the only writer of meshes: no lock (the draw thread holds it for a whole frame) */
    if (it == meshes.end() || it->second->v.size() < 3) return 1e9f;
    const std::vector<float> &v = it->second->v;
    float lo = 1e9f;                                   /* world = transpose(R) * (S v) + T: z = sum_j R[j][2] * S_j * v_j + T_z */
    for (size_t i = 0; i + 2 < v.size(); i += 3) {
        float z = R[0][2] * S[0] * v[i] + R[1][2] * S[1] * v[i + 1] + R[2][2] * S[2] * v[i + 2] + T[2];
        if (z < lo) lo = z;
    }
    return lo;
}

bool VPIX_Render_AddModel(uint32_t handle, const uint8_t *data, size_t len) {
    Mesh *m = parse_bin(data, len);
    if (!m) return false;
    std::shared_ptr<Mesh> sp(m); rq_push([handle, sp] { meshes[handle] = sp; });
    return true;
}

static Mesh *make_mesh(const std::vector<float> &verts, const std::vector<VPIX_MeshPoly> &polys) {
    Mesh *m = new Mesh();
    m->v = verts;
    for (const VPIX_MeshPoly &q : polys) {
        if (q.n < 3 || q.n > 16) continue;
        Poly p = {};
        p.n = q.n; p.flags = q.flags; p.nx = q.nx; p.ny = q.ny; p.nz = q.nz; p.sel = 0; p.layer = 0; p.tex = q.tex;
        bool ok = true;
        for (int i = 0; i < q.n; i++) { p.idx[i] = q.idx[i]; p.vcol[i] = q.vcol[i]; p.uv[i][0] = q.uv[i][0]; p.uv[i][1] = q.uv[i][1]; if ((size_t)q.idx[i] * 3 + 2 >= verts.size()) ok = false; }
        if (ok) m->p.push_back(p);
    }
    if (m->p.empty()) { delete m; return nullptr; }
    if (decal_stack()) stack_decals(m, decal_gap());
    return m;
}
bool VPIX_Render_AddMesh(uint32_t handle, const std::vector<float> &verts, const std::vector<VPIX_MeshPoly> &polys) {
    Mesh *m = make_mesh(verts, polys); if (!m) return false;
    std::shared_ptr<Mesh> sp(m); rq_push([handle, sp] { meshes[handle] = sp; });
    return true;
}

/* a HIRES mesh (one texture, uv per corner): drawn from a GL display list, see the draw loop */
bool VPIX_Render_AddMeshHires(uint32_t handle, const std::vector<float> &verts, const std::vector<VPIX_MeshPoly> &polys) {
    Mesh *m = make_mesh(verts, polys); if (!m) return false;
    static const bool slow = getenv("VPIX_HIRES_SLOW") && atoi(getenv("VPIX_HIRES_SLOW"));   /* dev: the old per-polygon path, to compare */
    if (!slow) { m->hires = true; m->layers = 1; }
    std::shared_ptr<Mesh> sp(m); rq_push([handle, sp] { meshes[handle] = sp; });
    return true;
}
void VPIX_Render_ModelName(uint32_t handle, const char *file) {
    if (getenv("VPIX_BAKE") && file) { std::lock_guard<std::mutex> lk(mtx); bake_names[handle] = file; }
    (void)handle; (void)file;
}

bool VPIX_Render_AddTexture(uint32_t handle, const uint8_t *data, size_t len) {
    Tex *t = parse_tex(data, len);
    if (!t) return false;
    { size_t blue = 0; for (uint32_t v : t->rgba) if (v == 0xFFFF0000u) blue++;
      rl("texture %08X %dx%d blue=%u", handle, t->w, t->h, (unsigned)blue); }
    std::shared_ptr<Tex> sp(t); rq_push([handle, sp] { textures[handle] = sp; });
    return true;
}

bool VPIX_Render_AddTextureRGBA(uint32_t handle, int w, int h, const uint32_t *rgba) {
    if (w <= 0 || h <= 0 || !rgba) return false;
    Tex *t = new Tex(); t->w = w; t->h = h; t->rgba.assign(rgba, rgba + (size_t)w * h);
    size_t mid = 0; for (uint32_t c : t->rgba) { if (c >> 24 < 0x80) t->cut = true; if ((c >> 24) >= 0x10 && (c >> 24) < 0xF0) mid++; }
    t->soft = mid * 20 > t->rgba.size();   /* > 5% partial alpha = a real alpha channel (glow / fade), not a cut-out mask */
    std::shared_ptr<Tex> sp(t); rq_push([handle, sp] { textures[handle] = sp; });
    return true;
}

/* SU3000 video textures: replace the texels in place (same size) - uploaded with glTexSubImage2D at the next draw */
bool VPIX_Render_UpdateTextureRGBA(uint32_t handle, int w, int h, const uint32_t *rgba0) {
    std::shared_ptr<std::vector<uint32_t>> px = std::make_shared<std::vector<uint32_t>>(rgba0, rgba0 + (size_t)w * h);
    rq_push([handle, w, h, px] {
    const uint32_t *rgba = px->data();
    auto it = textures.find(handle);
    if (it == textures.end() || !it->second || it->second->w != w || it->second->h != h) {
        Tex *t = new Tex(); t->w = w; t->h = h; t->rgba.assign(rgba, rgba + (size_t)w * h);
        textures[handle].reset(t);
        return;
    }
    Tex *t = it->second.get(); memcpy(t->rgba.data(), rgba, (size_t)w * h * 4); t->cut = false; t->dirty = true;
    });
    return true;
}

/* hidden child process with its stdout on a pipe (ffmpeg for the SU3000 MPEG movies; _popen would flash a console window) */
#ifdef _WIN32
struct VPIX_Pipe { HANDLE proc = NULL, rd = NULL; };
void *VPIX_PipeOpen(const char *cmd) {
    SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, TRUE};
    HANDLE rd = NULL, wr = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 1 << 20)) return NULL;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si = {}; si.cb = sizeof(si); si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr; si.hStdError = GetStdHandle(STD_ERROR_HANDLE); si.hStdInput = NULL;
    PROCESS_INFORMATION pi = {};
    std::string c(cmd);
    BOOL ok = CreateProcessA(NULL, &c[0], NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    CloseHandle(wr);
    if (!ok) { CloseHandle(rd); return NULL; }
    CloseHandle(pi.hThread);
    VPIX_Pipe *p = new VPIX_Pipe(); p->proc = pi.hProcess; p->rd = rd;
    return p;
}
size_t VPIX_PipeRead(void *pp, void *buf, size_t n) {   /* reads exactly n bytes unless the stream ends */
    VPIX_Pipe *p = (VPIX_Pipe *)pp; size_t got = 0;
    while (got < n) { DWORD r = 0; if (!ReadFile(p->rd, (char *)buf + got, (DWORD)(n - got), &r, NULL) || !r) break; got += r; }
    return got;
}
void VPIX_PipeClose(void *pp) {
    VPIX_Pipe *p = (VPIX_Pipe *)pp; if (!p) return;
    TerminateProcess(p->proc, 0); CloseHandle(p->rd); CloseHandle(p->proc); delete p;
}
#else /* added by Devil Master */
struct VPIX_Pipe { FILE *f; };
void *VPIX_PipeOpen(const char *cmd) {
    FILE *f = popen(vpix_fix_cmd(cmd).c_str(), "r"); if (!f) return NULL;
    VPIX_Pipe *p = new VPIX_Pipe(); p->f = f; return p;
}
size_t VPIX_PipeRead(void *pp, void *buf, size_t n) {   /* reads exactly n bytes unless the stream ends */
    VPIX_Pipe *p = (VPIX_Pipe *)pp; return p ? fread(buf, 1, n, p->f) : 0;
}
void VPIX_PipeClose(void *pp) {
    VPIX_Pipe *p = (VPIX_Pipe *)pp; if (!p) return;
    pclose(p->f); delete p;
}
#endif

bool VPIX_Render_AddBitmapRGBA(uint32_t handle, int w, int h, const uint32_t *rgba) {
    if (w <= 0 || h <= 0 || !rgba) return false;
    Tex *t = new Tex(); t->w = w; t->h = h; t->rgba.assign(rgba, rgba + (size_t)w * h);   /* Targa rows bottom-up = draw_blits' order */
    std::shared_ptr<Tex> sp(t); rq_push([handle, sp] { bitmaps[handle] = sp; });
    return true;
}

bool VPIX_Render_AddBitmap(uint32_t handle, const uint8_t *data, size_t len) {
    Tex *t = parse_vst(data, len);
    if (!t) return false;
    std::shared_ptr<Tex> sp(t); rq_push([handle, sp] { bitmaps[handle] = sp; });
    return true;
}

void VPIX_Render_SetFlic(const uint32_t *rgba, int w, int h, int x, int y, bool on) {
    std::lock_guard<std::mutex> lk(mtx);
    flic_on = on;
    if (!on || !rgba) return;
    flic_px.assign(rgba, rgba + (size_t)w * h); flic_w = w; flic_h = h; flic_x = x; flic_y = y; flic_dirty = true;
}

void VPIX_Render_SetTexture(uint32_t n, uint32_t flags, uint32_t handle, const float o[3], float su, float sv, uint32_t tflags, uint32_t mask) {
    if (n >= 0x400) return;
    const float o0 = o[0], o1 = o[1], o2 = o[2];
    rq_push([=] { TexSlot &t = texslot[n];
    t.flags = flags; t.handle = handle; t.o[0] = o0; t.o[1] = o1; t.o[2] = o2; t.su = su; t.sv = sv; t.tflags = tflags; t.mask = mask; t.set = true; });
    rl("texslot %X type=%08X map=%08X flags=%08X mask=%08X", n, flags, handle, tflags, mask);
}

void VPIX_Render_SetMaterial(uint32_t n, int tex, float alpha) {
    if (n >= 32) return;
    rq_push([=] { if (mattex[n] != tex || matalpha[n] != alpha) rl("material %X tex=%X alpha=%.2f", n, tex, alpha);
    mattex[n] = tex; matalpha[n] = alpha; });
}

void VPIX_Render_SetMaterialColour(uint32_t n, uint32_t rgb) {
    if (n >= 32) return;
    rq_push([=] { if (matcol[n] != rgb || !mat28) rl("material %X colour %06X (type 0x28 polygons)", n, rgb);
    matcol[n] = rgb; mat28 = true; });
}

void VPIX_Render_Submit(const VPIX_Frame &f) {
    std::lock_guard<std::mutex> lk(pend_mtx);
    pending = f; have_pending = true;
    /* VPIX_CARD_ORDER: 2D bitmaps painted in ascending priority like the card (Olin Shotgun: score card 498, its digit 504 on top; in
       list order the card covered the digit - Bobby 10-25 "the text is behind") */
    static const bool card_order = getenv("VPIX_CARD_ORDER") && atoi(getenv("VPIX_CARD_ORDER"));
    static const bool sprite_card = getenv("VPIX_SPRITE_CARD") && atoi(getenv("VPIX_SPRITE_CARD"));   /* Olin: see draw_sprites */
    if (card_order || sprite_card) std::stable_sort(pending.blits.begin(), pending.blits.end(), [](const VPIX_Blit &a, const VPIX_Blit &b) { return a.prio < b.prio; });
}

void VPIX_Input_Get(VPIX_Input &out) {
    std::lock_guard<std::mutex> lk(in_mtx);
    out = input;
    if (!out.head.valid) {                 /* before the render thread's first pass: standing, facing +Y */
        out.head.valid = true; out.head.p[2] = 1700;
        out.hand.valid = true; out.hand.p[1] = 400; out.hand.p[2] = 1200;
    }
}

void VPIX_Haptic(int hand, float seconds, float amplitude) {
    haptic_queue(hand, seconds, amplitude);
}

void VPIX_Render_Start(void) {
    if (running) return;
    const char *lb = getenv("VPIX_LOG");
    if (lb && *lb && !rlog) rlog = fopen((std::string(lb) + ".render").c_str(), "w");
    running = true;
    th = std::thread(thread_main);
}

void VPIX_Render_Stop(void) {
    if (!running) return;
    running = false;
    if (th.joinable()) th.join();
    if (rlog) { fclose(rlog); rlog = NULL; }
}
