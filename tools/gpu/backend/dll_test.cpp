/* dll_test.cpp - host harness proving the igpu_recon CUDA backend works
 * THROUGH the C ABI by runtime-loading the DLL.
 *
 * It does NOT link igpu_recon_cuda.dll at build time. Instead it
 * LoadLibrary()s it and GetProcAddress()es every ABI symbol - this is the
 * exact integration mechanism MLVApp (Qt/MinGW) will use, so a green run here
 * proves the DLL is loadable and callable across the pure-C boundary.
 *
 * Flow:
 *   1. LoadLibrary("igpu_recon_cuda.dll") + resolve the 8 ABI functions.
 *   2. Load the oracle in.u16 + the 4 LUTs from the vectors dir.
 *      If scalars.txt is present, use its live app state instead of the
 *      original fixed oracle-vector defaults.
 *   3. create("cuda") / set_clip / set_luts / run(in.u16, CPU16).
 *   4. Compare run() output to oracle out.u16 -> expect max abs diff 0 LSB.
 *   5. Print last_timing (upload / kernel / download-or-interop / total).
 *   6. Optional --gl-texture mode reruns through IGPU_OUT_GL_TEXTURE into a
 *      hidden-WGL GL_R16 texture, then reads that texture back only for harness
 *      parity comparison. The backend call itself performs no D2H copy.
 *
 * Build (MSVC cl, on the host):
 *   cl /EHsc /O2 dll_test.cpp /Fe:dll_test.exe opengl32.lib user32.lib gdi32.lib
 *   (no CUDA link; only Win32 LoadLibrary plus optional WGL test context. See
 *   build-backend-dll.ps1.)
 *
 * Run:
 *   dll_test.exe [vectors_dir] [dll_path]
 *     vectors_dir default: G:\Temp\mlv-gpu-profile\oracle\vectors
 *     dll_path    default: .\igpu_recon_cuda.dll
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <string>
#include <vector>
#include <windows.h>
#include <GL/gl.h>

#include "igpu_recon.h"
#include "iso_pattern_alternate.h"

#define MLV_STR_HELPER(x) #x
#define MLV_STR(x) MLV_STR_HELPER(x)
#ifndef MLVAPP_BUILD_SHA
#  define MLVAPP_BUILD_SHA unknown
#endif
#ifndef MLVAPP_BUILD_DIRTY
#  define MLVAPP_BUILD_DIRTY 0
#endif
extern "C" __declspec(dllexport) const char kMlvAppBuildStamp[] =
    "MLVAPP_BUILDSTAMP_v1|sha=" MLV_STR(MLVAPP_BUILD_SHA) "|dirty=" MLV_STR(MLVAPP_BUILD_DIRTY);
#include "dll_test_alloc.h"

extern "C" {
__declspec(dllexport) unsigned long NvOptimusEnablement = 0x00000001;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}

#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#ifndef GL_RED
#define GL_RED 0x1903
#endif
#ifndef GL_R16
#define GL_R16 0x822A
#endif

/* fixed oracle geometry / LUT sizes (README.txt) */
#define W 1808
#define H 2268
#define RAW2EV_COUNT (1u << 20)
#define EV2RAW_COUNT (24u * 65536u)
#define RANDN05_COUNT 1024u

/* ABI function pointer typedefs */
typedef igpu_recon_backend* (*pfn_create)(const char*);
typedef void                (*pfn_destroy)(igpu_recon_backend*);
typedef int                 (*pfn_abi_version)(igpu_recon_backend*);
typedef const char*         (*pfn_describe)(igpu_recon_backend*);
typedef int                 (*pfn_set_clip)(igpu_recon_backend*, const igpu_recon_clip_t*);
typedef int                 (*pfn_set_luts)(igpu_recon_backend*, const igpu_recon_luts_t*);
typedef int                 (*pfn_run)(igpu_recon_backend*, const igpu_recon_frame_t*,
                                       const uint16_t*, igpu_recon_out_kind, uint16_t*, unsigned int);
typedef int                 (*pfn_last_timing)(igpu_recon_backend*, igpu_recon_timing_t*);
typedef int                 (*pfn_preupload_frame)(igpu_recon_backend*, uint64_t,
                                                   const uint16_t*, size_t, int);
typedef int                 (*pfn_run_preuploaded)(igpu_recon_backend*, uint64_t,
                                                   const igpu_recon_frame_t*,
                                                   const uint16_t*, igpu_recon_out_kind,
                                                   uint16_t*, unsigned int);
typedef int                 (*pfn_last_preupload_status)(
    igpu_recon_backend*, igpu_recon_preupload_status_t*);

static void* load_blob(const std::string& path, size_t expect_bytes)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", path.c_str()); exit(3); }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    if (expect_bytes && (size_t)sz != expect_bytes) {
        fprintf(stderr, "size mismatch %s: got %ld want %zu\n", path.c_str(), sz, expect_bytes);
        exit(3);
    }
    void* p = malloc(sz);
    if (!p) { fprintf(stderr, "[dll_test] allocation failed: %s (%ld bytes)\n", path.c_str(), sz); exit(3); }
    if (fread(p, 1, sz, f) != (size_t)sz) { fprintf(stderr, "short read %s\n", path.c_str()); exit(3); }
    fclose(f);
    return p;
}

static bool file_exists(const std::string& path)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fclose(f);
    return true;
}

struct VectorScalars
{
    int width = W;
    int height = H;
    int black_level = 131008;
    int white_level = 960000;
    int white_darkened = 174632;
    int black_delta = 0;
    double ev_correction = 3.0;
    double dark_noise = 512.0;
    int interp_method = 1;
    int use_alias_map = 1;
    int use_fullres = 1;
    int chroma_smooth_method = 0;
    int apply_dither = 0;
    int playback_preview_scale_factor = 0;
    int is_bright[4] = {1, 1, 0, 0};
};

static bool parse_scalars_file(const std::string& path, VectorScalars* scalars)
{
    if (!scalars || !file_exists(path)) return false;
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return false;

    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char key[128] = {0};
        char value[256] = {0};
        if (sscanf(line, " %127[^=]=%255s", key, value) != 2) continue;
        if (strcmp(key, "width") == 0) scalars->width = atoi(value);
        else if (strcmp(key, "height") == 0) scalars->height = atoi(value);
        else if (strcmp(key, "black_level") == 0) scalars->black_level = atoi(value);
        else if (strcmp(key, "white_level") == 0) scalars->white_level = atoi(value);
        else if (strcmp(key, "black20") == 0) scalars->black_level = atoi(value);
        else if (strcmp(key, "white20") == 0) scalars->white_level = atoi(value);
        else if (strcmp(key, "white_darkened") == 0) scalars->white_darkened = atoi(value);
        else if (strcmp(key, "black_delta") == 0) scalars->black_delta = atoi(value);
        else if (strcmp(key, "black_delta20") == 0) scalars->black_delta = atoi(value);
        else if (strcmp(key, "ev_correction") == 0) scalars->ev_correction = atof(value);
        else if (strcmp(key, "dark_noise") == 0) scalars->dark_noise = atof(value);
        else if (strcmp(key, "dark_noise20") == 0) scalars->dark_noise = atof(value);
        else if (strcmp(key, "dark_noise_20bit") == 0) scalars->dark_noise = atof(value);
        else if (strcmp(key, "interp_method") == 0) scalars->interp_method = atoi(value);
        else if (strcmp(key, "use_alias_map") == 0) scalars->use_alias_map = atoi(value);
        else if (strcmp(key, "use_fullres") == 0) scalars->use_fullres = atoi(value);
        else if (strcmp(key, "chroma_smooth_method") == 0) scalars->chroma_smooth_method = atoi(value);
        else if (strcmp(key, "apply_dither") == 0) scalars->apply_dither = atoi(value);
        else if (strcmp(key, "playback_preview_scale_factor") == 0)
            scalars->playback_preview_scale_factor = atoi(value);
        else if (strcmp(key, "is_bright") == 0) {
            int b0 = 0, b1 = 0, b2 = 0, b3 = 0;
            if (sscanf(value, "%d,%d,%d,%d", &b0, &b1, &b2, &b3) == 4) {
                scalars->is_bright[0] = b0;
                scalars->is_bright[1] = b1;
                scalars->is_bright[2] = b2;
                scalars->is_bright[3] = b3;
            }
        }
        else if (strcmp(key, "is_bright0") == 0) scalars->is_bright[0] = atoi(value);
        else if (strcmp(key, "is_bright1") == 0) scalars->is_bright[1] = atoi(value);
        else if (strcmp(key, "is_bright2") == 0) scalars->is_bright[2] = atoi(value);
        else if (strcmp(key, "is_bright3") == 0) scalars->is_bright[3] = atoi(value);
    }
    fclose(f);
    return true;
}

struct HiddenGlContext
{
    HWND hwnd;
    HDC hdc;
    HGLRC hglrc;
};

static bool create_hidden_gl_context(HiddenGlContext* gl)
{
    if (!gl) return false;
    memset(gl, 0, sizeof(*gl));

    WNDCLASSA wc;
    memset(&wc, 0, sizeof(wc));
    wc.style = CS_OWNDC;
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "MLVAppReconDllTestHiddenGl";
    RegisterClassA(&wc);

    gl->hwnd = CreateWindowA(wc.lpszClassName,
                             "MLVApp recon dll GL texture test",
                             WS_OVERLAPPEDWINDOW,
                             0,
                             0,
                             64,
                             64,
                             NULL,
                             NULL,
                             wc.hInstance,
                             NULL);
    if (!gl->hwnd) {
        fprintf(stderr, "[dll_test] CreateWindowA for hidden GL context failed (err=%lu)\n",
                (unsigned long)GetLastError());
        return false;
    }

    gl->hdc = GetDC(gl->hwnd);
    if (!gl->hdc) {
        fprintf(stderr, "[dll_test] GetDC for hidden GL context failed\n");
        DestroyWindow(gl->hwnd);
        memset(gl, 0, sizeof(*gl));
        return false;
    }

    PIXELFORMATDESCRIPTOR pfd;
    memset(&pfd, 0, sizeof(pfd));
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    pfd.iLayerType = PFD_MAIN_PLANE;

    const int pixel_format = ChoosePixelFormat(gl->hdc, &pfd);
    if (pixel_format == 0 || !SetPixelFormat(gl->hdc, pixel_format, &pfd)) {
        fprintf(stderr, "[dll_test] ChoosePixelFormat/SetPixelFormat failed (err=%lu)\n",
                (unsigned long)GetLastError());
        ReleaseDC(gl->hwnd, gl->hdc);
        DestroyWindow(gl->hwnd);
        memset(gl, 0, sizeof(*gl));
        return false;
    }

    gl->hglrc = wglCreateContext(gl->hdc);
    if (!gl->hglrc || !wglMakeCurrent(gl->hdc, gl->hglrc)) {
        fprintf(stderr, "[dll_test] wglCreateContext/wglMakeCurrent failed (err=%lu)\n",
                (unsigned long)GetLastError());
        if (gl->hglrc) wglDeleteContext(gl->hglrc);
        ReleaseDC(gl->hwnd, gl->hdc);
        DestroyWindow(gl->hwnd);
        memset(gl, 0, sizeof(*gl));
        return false;
    }

    printf("[dll_test] hidden GL context OK renderer=\"%s\"\n",
           (const char*)glGetString(GL_RENDERER));
    return true;
}

static void destroy_hidden_gl_context(HiddenGlContext* gl)
{
    if (!gl) return;
    wglMakeCurrent(NULL, NULL);
    if (gl->hglrc) wglDeleteContext(gl->hglrc);
    if (gl->hwnd && gl->hdc) ReleaseDC(gl->hwnd, gl->hdc);
    if (gl->hwnd) DestroyWindow(gl->hwnd);
    memset(gl, 0, sizeof(*gl));
}

static long long compare_to_oracle(const char* label,
                                   const uint16_t* result,
                                   const uint16_t* h_out,
                                   size_t n,
                                   size_t width)
{
    long long maxabs = 0;
    double sumabs = 0;
    size_t le0 = 0, le1 = 0, le2 = 0;
    size_t fx = 0, fy = 0;
    long long fd = 0;
    int found = 0;
    for (size_t i = 0; i < n; i++) {
        long long d = (long long)result[i] - (long long)h_out[i];
        long long a = d < 0 ? -d : d;
        if (a > maxabs) maxabs = a;
        sumabs += (double)a;
        if (a <= 0) le0++;
        if (a <= 1) le1++;
        if (a <= 2) le2++;
        if (a > 0 && !found) { found = 1; fx = i % width; fy = i / width; fd = d; }
    }

    printf("\n[dll_test] PARITY THROUGH THE ABI vs oracle out.u16 (%s):\n", label);
    printf("  max abs diff   = %lld LSB\n", maxabs);
    printf("  mean abs diff  = %.6f LSB\n", sumabs / (double)n);
    printf("  within 0 LSB   = %.4f%% (%zu/%zu)\n", 100.0 * le0 / n, le0, n);
    printf("  within 1 LSB   = %.4f%% (%zu/%zu)\n", 100.0 * le1 / n, le1, n);
    printf("  within 2 LSB   = %.4f%% (%zu/%zu)\n", 100.0 * le2 / n, le2, n);
    if (found) printf("  first mismatch @(%zu,%zu) dll-oracle=%lld\n", fx, fy, fd);
    return maxabs;
}

#define RESOLVE(var, type, name) \
    var = (type)GetProcAddress(dll, name); \
    if (!var) { fprintf(stderr, "GetProcAddress failed for %s\n", name); return 4; }

/* DUALISO-GPU-AMAZE-RECON-CUDA-1 r5 (sol r4 B2, DC-09): --geometry-floor checks, through the ABI and
 * with no vectors, that the backend itself refuses a clip its kernels cannot index (igpu_recon.h
 * IGPU_RECON_MIN_WIDTH x IGPU_RECON_MIN_HEIGHT for set_clip; IGPU_RECON_AMAZE_MIN_DIM for
 * set_amaze_frame and an AMaZE run). Sol's repro: set_clip(33 x 1) and a 35-float plane frame were
 * accepted and k_border_toprows read raw32[66] of 33 cells. Refusals must leave the last good clip in
 * place and arm nothing; 5 x 6 (set_clip) and 33 x 33 (AMaZE, with one run) are the controls.
 * Exit 0 = every check held, 1 = a check failed, 4 = the DLL or a symbol could not be loaded. */
static int run_geometry_floor(const std::string& dllpath)
{
    HMODULE dll = LoadLibraryA(dllpath.c_str());
    if (!dll) {
        fprintf(stderr, "[dll_test] --geometry-floor: LoadLibrary('%s') failed (err=%lu)\n",
                dllpath.c_str(), (unsigned long)GetLastError());
        return 4;
    }
    typedef int (*pfn_set_amaze_frame)(igpu_recon_backend*, const igpu_recon_amaze_frame_t*);
    pfn_create f_create;
    pfn_destroy f_destroy;
    pfn_set_clip f_set_clip;
    pfn_set_luts f_set_luts;
    pfn_run f_run;
    pfn_set_amaze_frame f_amaze;
    RESOLVE(f_create, pfn_create, "igpu_recon_create");
    RESOLVE(f_destroy, pfn_destroy, "igpu_recon_destroy");
    RESOLVE(f_set_clip, pfn_set_clip, "igpu_recon_set_clip");
    RESOLVE(f_set_luts, pfn_set_luts, "igpu_recon_set_luts");
    RESOLVE(f_run, pfn_run, "igpu_recon_run");
    RESOLVE(f_amaze, pfn_set_amaze_frame, "igpu_recon_set_amaze_frame");
    igpu_recon_backend* b = f_create("cuda");
    if (!b) { fprintf(stderr, "[dll_test] --geometry-floor: create('cuda') returned NULL\n"); return 4; }

    int failures = 0;
    auto check = [&](bool ok, const char* what, int rc) {
        printf("[dll_test] geometry-floor %-44s rc=%d %s\n", what, rc, ok ? "ok" : "FAIL");
        if (!ok) ++failures;
    };
    auto clip_of = [](int w, int h) {
        igpu_recon_clip_t c;
        memset(&c, 0, sizeof(c));
        c.width = w;
        c.height = h;
        c.black_level = 2047 * 64;
        c.white_level = 15000 * 64;
        c.is_bright[0] = 1; c.is_bright[1] = 1; c.is_bright[2] = 0; c.is_bright[3] = 0;
        return c;
    };
    /* Valid planes for a w x h clip: stride w + 2 (sol's 35 for 33), squeezed[y] = y, a zero mask. */
    std::vector<float> plane;
    std::vector<int> squeezed;
    std::vector<uint8_t> mask((size_t)RAW2EV_COUNT, 0);
    auto frame_of = [&](int w, int h) {
        plane.assign((size_t)(w + 2) * (size_t)(h > 0 ? h : 1), 0.0f);
        squeezed.resize((size_t)(h > 0 ? h : 1));
        for (int y = 0; y < h; ++y) squeezed[(size_t)y] = y;
        igpu_recon_amaze_frame_t af;
        memset(&af, 0, sizeof(af));
        af.red = plane.data();
        af.green = plane.data();
        af.blue = plane.data();
        af.squeezed = squeezed.data();
        af.plane_stride = w + 2;
        af.plane_rows = h;
        af.fullres_mask = mask.data();
        af.fullres_mask_generation = 0;
        return af;
    };
    std::vector<int> raw2ev((size_t)RAW2EV_COUNT, 0);
    std::vector<int> ev2raw((size_t)EV2RAW_COUNT, 0);
    std::vector<double> curve((size_t)RAW2EV_COUNT, 0.0);
    igpu_recon_luts_t luts;
    memset(&luts, 0, sizeof(luts));
    luts.raw2ev = raw2ev.data();
    luts.ev2raw = ev2raw.data();
    luts.mix_curve = curve.data();
    luts.fullres_curve = curve.data();
    igpu_recon_frame_t fr;
    memset(&fr, 0, sizeof(fr));
    fr.ev_correction = 2.0;
    fr.white_darkened = 15000 * 64 / 4;
    fr.dark_noise = 8.0;
    fr.interp_method = 0;
    fr.use_alias_map = 1;
    fr.use_fullres = 1;
    fr.chroma_smooth_method = 0;
    std::vector<uint16_t> in((size_t)33 * 33, 0), out((size_t)33 * 33, 0);
    char what[96];

    /* 1. On a fresh backend: clips under the floor are refused (sol's 33 x 1 and 33 x 2 first). */
    /* Not named "small": Windows headers define small as char, so MSVC rejects that name. */
    const int too_small[][2] = { {33, 1}, {33, 2}, {33, 5}, {4, 33}, {0, 33}, {33, 0} };
    for (const auto& s : too_small) {
        igpu_recon_clip_t c = clip_of(s[0], s[1]);
        const int rc = f_set_clip(b, &c);
        snprintf(what, sizeof(what), "set_clip %dx%d refused", s[0], s[1]);
        check(rc != 0, what, rc);
    }
    /* 2. The Mean23 floor itself is accepted; AMaZE on it is refused. */
    {
        igpu_recon_clip_t c = clip_of(5, 6);
        const int rc = f_set_clip(b, &c);
        check(rc == 0, "set_clip 5x6 accepted (control)", rc);
        const int rcl = f_set_luts(b, &luts);
        check(rcl == 0, "set_luts accepted", rcl);
        igpu_recon_amaze_frame_t af = frame_of(5, 6);
        const int rca = f_amaze(b, &af);
        check(rca != 0, "set_amaze_frame on 5x6 refused", rca);
        const int rcr = f_run(b, &fr, in.data(), IGPU_OUT_CPU16, out.data(), 0);
        check(rcr == 3, "AMaZE run on 5x6 refused (nothing armed)", rcr);
    }
    /* 3. One AMaZE dimension short each way. */
    const int short_amaze[][2] = { {32, 33}, {33, 32} };
    for (const auto& s : short_amaze) {
        igpu_recon_clip_t c = clip_of(s[0], s[1]);
        const int rc = f_set_clip(b, &c);
        snprintf(what, sizeof(what), "set_clip %dx%d accepted", s[0], s[1]);
        check(rc == 0, what, rc);
        igpu_recon_amaze_frame_t af = frame_of(s[0], s[1]);
        const int rca = f_amaze(b, &af);
        snprintf(what, sizeof(what), "set_amaze_frame on %dx%d refused", s[0], s[1]);
        check(rca != 0, what, rca);
    }
    /* 4. 33 x 33 control: accepted, and one AMaZE run executes. */
    {
        igpu_recon_clip_t c = clip_of(33, 33);
        const int rc = f_set_clip(b, &c);
        check(rc == 0, "set_clip 33x33 accepted (control)", rc);
        igpu_recon_amaze_frame_t af = frame_of(33, 33);
        const int rca = f_amaze(b, &af);
        check(rca == 0, "set_amaze_frame on 33x33 accepted (control)", rca);
        const int rcr = f_run(b, &fr, in.data(), IGPU_OUT_CPU16, out.data(), 0);
        check(rcr == 0, "AMaZE run on 33x33 executes (control)", rcr);
    }
    /* 5. After a good clip, sol's 33 x 1 / 33 x 2 are still refused and leave 33 x 33 in place. */
    const int after[][2] = { {33, 1}, {33, 2} };
    for (const auto& s : after) {
        igpu_recon_clip_t c = clip_of(s[0], s[1]);
        const int rc = f_set_clip(b, &c);
        snprintf(what, sizeof(what), "set_clip %dx%d after 33x33 refused", s[0], s[1]);
        check(rc != 0, what, rc);
        igpu_recon_amaze_frame_t bad = frame_of(s[0], s[1]);
        const int rcb = f_amaze(b, &bad);
        snprintf(what, sizeof(what), "set_amaze_frame %dx%d planes refused", s[0], s[1]);
        check(rcb != 0, what, rcb);
    }
    {
        igpu_recon_amaze_frame_t af = frame_of(33, 33);
        const int rca = f_amaze(b, &af);
        check(rca == 0, "33x33 clip kept: set_amaze_frame accepted", rca);
        const int rcr = f_run(b, &fr, in.data(), IGPU_OUT_CPU16, out.data(), 0);
        check(rcr == 0, "33x33 clip kept: AMaZE run executes", rcr);
    }
    f_destroy(b);
    FreeLibrary(dll);
    printf("\n[dll_test] RESULT: %s (geometry floor, %d failed check(s), through the ABI)\n",
           failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}

int main(int argc, char** argv)
{
    std::string vdir = "G:\\Temp\\mlv-gpu-profile\\oracle\\vectors";
    std::string dllpath = "igpu_recon_cuda.dll";
    bool run_gl_texture = false;
    /* PLAYBACK-CUDA-HONOUR-SCALE-1 r2 (c1): --reduced-iso-notch turns on the
     * optional igpu_recon_set_reduced_iso_notch extension before the runs (the
     * vectors' out.u16 is then the CPU recon plus the C reference notch);
     * --dump FILE writes the CPU16 result for byte comparison across DLLs. */
    bool reduced_iso_notch = false;
    /* DUALISO-GPU-AMAZE-RECON-CUDA-1: --amaze runs an AMaZE vector set (amaze, amaze_iso1600,
     * amaze_clip from tools/gpu/oracle/build-oracle.ps1) through igpu_recon_set_amaze_frame:
     * the oracle's clamped planes, squeezed map and the DOUBLE fullres curve's > 0.8 mask go in,
     * out.u16 must come back at 0 LSB, and a second run without a fresh frame must return 3. */
    bool amaze_mode = false;
    /* r5 (sol r4 B2): --geometry-floor [dll_path] runs run_geometry_floor and needs no vectors. */
    bool geometry_floor_mode = false;
    bool factory_mesh = false;
    std::string dump_path;
    int positional = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--gl-texture") == 0) {
            run_gl_texture = true;
        } else if (strcmp(argv[i], "--amaze") == 0) {
            amaze_mode = true;
        } else if (strcmp(argv[i], "--geometry-floor") == 0) {
            geometry_floor_mode = true;
        } else if (strcmp(argv[i], "--factory-mesh") == 0) {
            factory_mesh = true;
        } else if (strcmp(argv[i], "--reduced-iso-notch") == 0) {
            reduced_iso_notch = true;
        } else if (strcmp(argv[i], "--dump") == 0 && i + 1 < argc) {
            dump_path = argv[++i];
        } else if (positional == 0) {
            vdir = argv[i];
            positional++;
        } else if (positional == 1) {
            dllpath = argv[i];
            positional++;
        } else {
            fprintf(stderr,
                    "usage: dll_test.exe [--gl-texture] [--amaze] [--reduced-iso-notch] [--dump FILE] "
                    "[vectors_dir] [dll_path]\n"
                    "       dll_test.exe --geometry-floor [dll_path]\n");
            return 2;
        }
    }
    if (factory_mesh && (geometry_floor_mode || amaze_mode || reduced_iso_notch || run_gl_texture)) {
        fprintf(stderr, "[dll_test] --factory-mesh requires the normal CPU16 oracle path\n");
        return 2;
    }
    if (geometry_floor_mode) {
        if (run_gl_texture || amaze_mode || reduced_iso_notch || !dump_path.empty()) {
            fprintf(stderr, "[dll_test] --geometry-floor takes no other mode\n");
            return 2;
        }
        /* One positional is the DLL path (no vectors are read). */
        return run_geometry_floor(positional == 1 ? vdir : dllpath);
    }
    /* r2 adversary A5: --amaze runs its own CPU16 check and returns; it has no GL leg, so the pair
     * is refused rather than accepted and skipped. --dump is honoured (the AMaZE CPU16 result). */
    if (amaze_mode && run_gl_texture) {
        fprintf(stderr, "[dll_test] --amaze does not support --gl-texture\n");
        return 2;
    }
    auto P = [&](const char* n) { return vdir + "\\" + n; };
    VectorScalars scalars;
    const bool loaded_scalars = parse_scalars_file(P("scalars.txt"), &scalars);
    if (scalars.width <= 0 || scalars.height <= 0) {
        fprintf(stderr, "[dll_test] invalid vector dimensions %dx%d\n",
                scalars.width, scalars.height);
        return 3;
    }
    const size_t n = (size_t)scalars.width * (size_t)scalars.height;

    printf("[dll_test] vectors dir : %s\n", vdir.c_str());
    printf("[dll_test] dll path    : %s\n", dllpath.c_str());
    printf("[dll_test] gl texture  : %s\n", run_gl_texture ? "enabled" : "disabled");
    printf("[dll_test] scalars     : %s\n", loaded_scalars ? "scalars.txt" : "built-in defaults");

    /* ---- 1. runtime-load the DLL + resolve the ABI ---- */
    HMODULE dll = LoadLibraryA(dllpath.c_str());
    if (!dll) {
        fprintf(stderr, "[dll_test] LoadLibrary('%s') failed (err=%lu)\n",
                dllpath.c_str(), (unsigned long)GetLastError());
        return 4;
    }
    printf("[dll_test] LoadLibrary OK\n");

    pfn_create      f_create;
    pfn_destroy     f_destroy;
    pfn_abi_version f_abi;
    pfn_describe    f_describe;
    pfn_set_clip    f_set_clip;
    pfn_set_luts    f_set_luts;
    pfn_run         f_run;
    pfn_last_timing f_timing;
    pfn_preupload_frame f_preupload;
    pfn_run_preuploaded f_run_preuploaded;
    pfn_last_preupload_status f_preupload_status;
    RESOLVE(f_create,   pfn_create,      "igpu_recon_create");
    RESOLVE(f_destroy,  pfn_destroy,     "igpu_recon_destroy");
    RESOLVE(f_abi,      pfn_abi_version, "igpu_recon_abi_version");
    RESOLVE(f_describe, pfn_describe,    "igpu_recon_describe");
    RESOLVE(f_set_clip, pfn_set_clip,    "igpu_recon_set_clip");
    RESOLVE(f_set_luts, pfn_set_luts,    "igpu_recon_set_luts");
    RESOLVE(f_run,      pfn_run,         "igpu_recon_run");
    RESOLVE(f_timing,   pfn_last_timing, "igpu_recon_last_timing");
    RESOLVE(f_preupload, pfn_preupload_frame, "igpu_recon_preupload_frame");
    RESOLVE(f_run_preuploaded, pfn_run_preuploaded, "igpu_recon_run_preuploaded");
    RESOLVE(f_preupload_status, pfn_last_preupload_status,
            "igpu_recon_last_preupload_status");
    printf("[dll_test] resolved required ABI + async-H2D extension symbols via GetProcAddress\n");

    /* ---- 2. load oracle in.u16 + out.u16 + the 4 LUTs ---- */
    uint16_t* h_in  = (uint16_t*)load_blob(P("in.u16"),  n * sizeof(uint16_t));
    uint16_t* h_out = (uint16_t*)load_blob(P("out.u16"), n * sizeof(uint16_t));
    int*    h_raw2ev = (int*)   load_blob(P("raw2ev.i32"),     (size_t)RAW2EV_COUNT * sizeof(int));
    int*    h_ev2raw = (int*)   load_blob(P("ev2raw.i32"),     (size_t)EV2RAW_COUNT * sizeof(int));
    double* h_mix    = (double*)load_blob(P("mix_curve.f64"),  (size_t)RAW2EV_COUNT * sizeof(double));
    double* h_frc    = (double*)load_blob(P("fullres_curve.f64"), (size_t)RAW2EV_COUNT * sizeof(double));
    float*  h_randn  = NULL;
    if (scalars.apply_dither || file_exists(P("randn05.f32"))) {
        h_randn = (float*)load_blob(P("randn05.f32"), (size_t)RANDN05_COUNT * sizeof(float));
    }
    printf("[dll_test] loaded in.u16 + out.u16 + 4 LUTs%s\n",
           h_randn ? " + randn05" : "");

    /* ---- 3. create / configure / run THROUGH the ABI ---- */
    igpu_recon_backend* b = f_create("cuda");
    if (!b) { fprintf(stderr, "[dll_test] create('cuda') returned NULL\n"); return 4; }
    printf("[dll_test] create OK  abi=%d  describe=\"%s\"\n", f_abi(b), f_describe(b));

    igpu_recon_clip_t clip;
    memset(&clip, 0, sizeof(clip));
    clip.width  = scalars.width;
    clip.height = scalars.height;
    clip.black_level = scalars.black_level;
    clip.white_level = scalars.white_level;
    clip.is_bright[0] = scalars.is_bright[0];
    clip.is_bright[1] = scalars.is_bright[1];
    clip.is_bright[2] = scalars.is_bright[2];
    clip.is_bright[3] = scalars.is_bright[3];
    if (f_set_clip(b, &clip) != 0) { fprintf(stderr, "[dll_test] set_clip failed\n"); return 4; }
    printf("[dll_test] set_clip OK  (%dx%d  black=%d white=%d is_bright=%d%d%d%d)\n",
           clip.width, clip.height, clip.black_level, clip.white_level,
           clip.is_bright[0], clip.is_bright[1], clip.is_bright[2], clip.is_bright[3]);

    igpu_recon_luts_t luts;
    memset(&luts, 0, sizeof(luts));
    luts.raw2ev        = h_raw2ev;
    luts.ev2raw        = h_ev2raw;
    luts.mix_curve     = h_mix;
    luts.fullres_curve = h_frc;
    luts.randn05       = h_randn;
    if (f_set_luts(b, &luts) != 0) { fprintf(stderr, "[dll_test] set_luts failed\n"); return 4; }
    printf("[dll_test] set_luts OK  (uploaded 4 LUTs)\n");

    if (reduced_iso_notch) {
        typedef int (*pfn_set_reduced_iso_notch)(igpu_recon_backend*, int);
        pfn_set_reduced_iso_notch f_notch = (pfn_set_reduced_iso_notch)
            GetProcAddress(dll, "igpu_recon_set_reduced_iso_notch");
        if (!f_notch) {
            fprintf(stderr, "[dll_test] DLL lacks igpu_recon_set_reduced_iso_notch\n");
            return 4;
        }
        if (f_notch(b, 1) != 0) { fprintf(stderr, "[dll_test] set_reduced_iso_notch failed\n"); return 4; }
        printf("[dll_test] reduced ISO notch ON\n");
    }

    igpu_recon_frame_t frame;
    memset(&frame, 0, sizeof(frame));
    frame.ev_correction       = scalars.ev_correction;
    frame.black_delta         = scalars.black_delta;
    frame.white_darkened      = scalars.white_darkened;
    frame.dark_noise          = scalars.dark_noise;
    frame.interp_method       = scalars.interp_method;
    frame.use_alias_map       = scalars.use_alias_map;
    frame.use_fullres         = scalars.use_fullres;
    frame.chroma_smooth_method= scalars.chroma_smooth_method;
    frame.apply_dither        = scalars.apply_dither;
    frame.playback_preview_scale_factor = scalars.playback_preview_scale_factor;
    printf("[dll_test] frame state ev=%.6f black_delta=%d white_darkened=%d "
           "dark_noise=%.6f interp=%d alias=%d fullres=%d chroma=%d dither=%d\n",
           frame.ev_correction,
           frame.black_delta,
           frame.white_darkened,
           frame.dark_noise,
           frame.interp_method,
           frame.use_alias_map,
           frame.use_fullres,
           frame.chroma_smooth_method,
           frame.apply_dither);

    // The caller's oracle can legally skip the green mesh. Always exercise it
    // with an independent textured image when this factory check is requested.
    if (factory_mesh) {
        igpu_recon_clip_t test_clip = clip;
        igpu_recon_frame_t test_frame = frame;
        test_clip.width = 1920;
        test_clip.height = 512;
        test_frame.interp_method = 1;
        test_frame.use_fullres = 1;
        test_frame.use_alias_map = 0;
        test_frame.chroma_smooth_method = 1;
        test_frame.apply_dither = 0;
        const int count = test_clip.width * test_clip.height;
        std::vector<uint16_t> pixels(count), first(count), again(count);
        for (int y = 0; y < test_clip.height; ++y) {
            for (int x = 0; x < test_clip.width; ++x) {
                const int v = 1 + (x * 37u + y * 1237u + x * y * 737u) % 3600;
                const int signal = (clip.black_level >> 6) + v * (clip.is_bright[y % 4] ? 4 : 1);
                pixels[y * test_clip.width + x] = (uint16_t)(signal > 16383 ? 16383 : signal);
            }
        }
        if (f_set_clip(b, &test_clip) || f_set_luts(b, &luts)) return 4;
        unsigned long long hashes[3] = {};
        for (int hint = 0; hint <= 2; ++hint) {
            test_frame.playback_preview_scale_factor = hint;
            if (f_run(b, &test_frame, pixels.data(), IGPU_OUT_CPU16, first.data(), 0)) return 4;
            for (int i = 1; i <= 20; ++i) {
                if (f_run(b, &test_frame, pixels.data(), IGPU_OUT_CPU16, again.data(), 0) ||
                    again != first) {
                    fprintf(stderr, "[dll_test] factory mesh hint=%d repeat=%d failed\n", hint, i);
                    return 4;
                }
            }
            unsigned long long hash = 14695981039346656037ULL;
            for (auto pixel : first) hash = (hash ^ pixel) * 1099511628211ULL;
            hashes[hint] = hash;
            printf("repeat 1920 x 512 hint=%d differs=0/20 peak=0 firstVsLast neq=0 hash=%016llx\n",
                   hint, hash);
        }
        if (hashes[0] != hashes[2] || hashes[0] == hashes[1]) {
            fprintf(stderr, "[dll_test] mesh control did not isolate hint 1\n");
            return 4;
        }
        if (f_set_clip(b, &clip) || f_set_luts(b, &luts)) return 4;
        printf("[dll_test] factory mesh 20 byte-identical repeats PASS\n");
    }

    uint16_t* result = dll_test_alloc_u16_zeroed(n, "result", malloc);
    if (!result) return 4;

    if (amaze_mode) {
        typedef int (*pfn_set_amaze_frame)(igpu_recon_backend*, const igpu_recon_amaze_frame_t*);
        pfn_set_amaze_frame f_amaze = (pfn_set_amaze_frame)
            GetProcAddress(dll, "igpu_recon_set_amaze_frame");
        if (!f_amaze) {
            fprintf(stderr, "[dll_test] --amaze: DLL lacks igpu_recon_set_amaze_frame\n");
            return 4;
        }
        if (scalars.interp_method != 0) {
            fprintf(stderr, "[dll_test] --amaze: vectors are interp_method=%d, not AMaZE (0)\n",
                    scalars.interp_method);
            return 3;
        }
        const int aw = scalars.width, ah = scalars.height;
        const int stride = aw + 16;   /* amaze_row_width in scalars.txt */
        const size_t cells = (size_t)stride * (size_t)ah;
        float*  h_red   = (float*) load_blob(P("amaze_red.f32"),   cells * sizeof(float));
        float*  h_green = (float*) load_blob(P("amaze_green.f32"), cells * sizeof(float));
        float*  h_blue  = (float*) load_blob(P("amaze_blue.f32"),  cells * sizeof(float));
        int*    h_sq    = (int*)   load_blob(P("amaze_squeezed.i32"), (size_t)ah * sizeof(int));
        double* h_frcd  = (double*)load_blob(P("fullres_curve_double.f64"), (size_t)RAW2EV_COUNT * sizeof(double));
        uint8_t* h_mask = (uint8_t*)malloc((size_t)RAW2EV_COUNT);
        if (!h_mask) return 4;
        size_t mask_ones = 0;
        for (size_t i = 0; i < (size_t)RAW2EV_COUNT; ++i) {
            h_mask[i] = h_frcd[i] > 0.8 ? 1 : 0;   /* fullres_thr, dualiso.c */
            mask_ones += h_mask[i];
        }
        /* The oracle dumps squeezed BEFORE its "< 0 -> 0" pass on some builds: normalise as
         * amaze_interpolate does, so the ABI sees what the CPU edge stages read. */
        for (int y = 0; y < ah; ++y) if (h_sq[y] < 0) h_sq[y] = 0;
        igpu_recon_amaze_frame_t af;
        memset(&af, 0, sizeof(af));
        af.red = h_red;
        af.green = h_green;
        af.blue = h_blue;
        af.squeezed = h_sq;
        af.plane_stride = stride;
        af.plane_rows = ah;
        af.fullres_mask = h_mask;
        af.fullres_mask_generation = 1;
        printf("[dll_test] --amaze: planes %dx%d stride=%d mask_ones=%llu\n",
               aw, ah, stride, (unsigned long long)mask_ones);

        /* A run without a frame is refused (one-shot contract, before any frame). */
        const int rc_none = f_run(b, &frame, h_in, IGPU_OUT_CPU16, result, 0);
        if (f_amaze(b, &af) != 0) { fprintf(stderr, "[dll_test] set_amaze_frame failed\n"); return 4; }
        const int rc_amaze = f_run(b, &frame, h_in, IGPU_OUT_CPU16, result, 0);
        if (rc_amaze != 0) { fprintf(stderr, "[dll_test] AMaZE run() returned %d\n", rc_amaze); return 4; }
        const long long amaze_maxabs = compare_to_oracle("CPU16 AMaZE", result, h_out, n, (size_t)aw);
        if (!dump_path.empty()) {
            FILE* df = fopen(dump_path.c_str(), "wb");
            if (!df || fwrite(result, sizeof(uint16_t), n, df) != n) {
                fprintf(stderr, "[dll_test] cannot write --dump %s\n", dump_path.c_str());
                if (df) fclose(df);
                return 4;
            }
            fclose(df);
            printf("[dll_test] wrote AMaZE CPU16 result to %s\n", dump_path.c_str());
        }
        /* The frame was consumed by that run: the next interp-0 run is refused again. */
        const int rc_again = f_run(b, &frame, h_in, IGPU_OUT_CPU16, result, 0);
        /* A bad frame (plane_rows != H) is refused and arms nothing. */
        igpu_recon_amaze_frame_t bad = af;
        bad.plane_rows = ah - 1;
        const int rc_bad_set = f_amaze(b, &bad);
        const int rc_after_bad = f_run(b, &frame, h_in, IGPU_OUT_CPU16, result, 0);
        igpu_recon_timing_t at;
        if (f_timing(b, &at) == 0) {
            printf("[dll_test] --amaze last_timing (ms): upload=%.3f kernel=%.3f download=%.3f total=%.3f\n",
                   at.upload_ms, at.kernel_ms, at.download_ms, at.total_ms);
        }
        printf("[dll_test] --amaze one-shot: rc_none=%d rc_again=%d rc_bad_set=%d rc_after_bad=%d\n",
               rc_none, rc_again, rc_bad_set, rc_after_bad);
        f_destroy(b);
        FreeLibrary(dll);
        const bool pass = amaze_maxabs == 0 && rc_none == 3 && rc_again == 3
                       && rc_bad_set != 0 && rc_after_bad == 3;
        printf("\n[dll_test] RESULT: %s (AMaZE 0 LSB target + one-shot contract, through the ABI)\n",
               pass ? "PASS" : "FAIL");
        return pass ? 0 : 1;
    }

    int rc = f_run(b, &frame, h_in, IGPU_OUT_CPU16, result, 0);
    if (rc != 0) { fprintf(stderr, "[dll_test] run() returned %d\n", rc); return 4; }
    printf("[dll_test] run OK\n");

    // Cells on opposite sides of a CUDA block boundary must see the same
    // unmodified green neighbors. Use a textured x1 vector (e.g. 1920x512).
    if (frame.playback_preview_scale_factor == 1 && frame.use_fullres &&
        !frame.use_alias_map && frame.chroma_smooth_method == 1) {
        uint16_t* repeat = dll_test_alloc_u16_zeroed(n, "mesh repeat", malloc);
        if (!repeat) return 4;
        for (int i = 1; i <= 20; ++i) {
            const int repeat_rc = f_run(b, &frame, h_in, IGPU_OUT_CPU16, repeat, 0);
            if (repeat_rc || memcmp(result, repeat, n * sizeof(uint16_t)) != 0) {
                fprintf(stderr, "[dll_test] x1 mesh repeat %d failed (rc=%d)\n", i, repeat_rc);
                free(repeat);
                return repeat_rc ? 4 : 1;
            }
        }
        free(repeat);
        printf("[dll_test] x1 mesh 20 byte-identical repeats PASS\n");
    }

    /* ---- 4. compare to oracle out.u16 ---- */
    long long maxabs = compare_to_oracle("CPU16", result, h_out, n, (size_t)clip.width);
    if (!dump_path.empty()) {
        FILE* df = fopen(dump_path.c_str(), "wb");
        if (!df || fwrite(result, sizeof(uint16_t), n, df) != n) {
            fprintf(stderr, "[dll_test] cannot write --dump %s\n", dump_path.c_str());
            if (df) fclose(df);
            return 4;
        }
        fclose(df);
        printf("[dll_test] wrote CPU16 result to %s\n", dump_path.c_str());
    }

    /* ---- 4b. DUALISO-CONFIGURE-CACHE-1: the optional pattern-only configure ----
     * igpu_recon_set_iso_pattern stores the ISO pattern without a set_clip. An alternate
     * pattern through it must reproduce, byte for byte, the set_clip result for that pattern,
     * and restoring the true pattern through the same call must reproduce the set_clip result
     * of the truth (the pattern-sensitive vectors thereby also prove the run consumes it). A value outside
     * {0,1} is refused and leaves the pattern as it was. A DLL without the export skips this. */
    {
        typedef int (*pfn_set_iso_pattern)(igpu_recon_backend*, const int*);
        pfn_set_iso_pattern f_pattern = (pfn_set_iso_pattern)
            GetProcAddress(dll, "igpu_recon_set_iso_pattern");
        if (!f_pattern) {
            printf("[dll_test] set_iso_pattern: export absent (older DLL), skipped\n");
        } else {
            const int truth[4] = { clip.is_bright[0], clip.is_bright[1], clip.is_bright[2], clip.is_bright[3] };
            /* The opposite phase (a half swap) when that differs from the truth; for a truth that is its own
             * half swap (1,0,1,0 / 0,1,0,1 / 0,0,0,0 / 1,1,1,1) the complement instead. iso_pattern_alternate.h. */
            int other[4] = { 0, 0, 0, 0 };
            const int alt_is_half_swap = dll_test_alternate_is_half_swap(truth);
            (void)dll_test_pick_alternate_iso_pattern(truth, other);
            const int bad[4]   = { 1, 2, 0, 0 };
            /* sol r16 #2: all three planes are checked before any is used (8192x4320 is 70,778,880 bytes each). */
            uint16_t* alt = dll_test_alloc_u16_zeroed(n, "alt", malloc);
            uint16_t* alt_ref = dll_test_alloc_u16_zeroed(n, "alt_ref", malloc);
            uint16_t* back = dll_test_alloc_u16_zeroed(n, "back", malloc);
            if (!alt || !alt_ref || !back) { free(alt); free(alt_ref); free(back); return 4; }
            if (f_pattern(b, bad) == 0) {
                fprintf(stderr, "[dll_test] set_iso_pattern accepted a value outside {0,1}\n");
                return 4;
            }
            if (f_pattern(b, other) != 0 || f_run(b, &frame, h_in, IGPU_OUT_CPU16, alt, 0) != 0) {
                fprintf(stderr, "[dll_test] set_iso_pattern(other)/run failed\n");
                return 4;
            }
            /* The reference for the alternate pattern is the full set_clip path with that pattern. */
            igpu_recon_clip_t clip_alt = clip;
            for (int k = 0; k < 4; ++k) clip_alt.is_bright[k] = other[k];
            if (f_set_clip(b, &clip_alt) != 0 || f_run(b, &frame, h_in, IGPU_OUT_CPU16, alt_ref, 0) != 0) {
                fprintf(stderr, "[dll_test] set_clip(alternate)/run failed\n");
                return 4;
            }
            if (f_pattern(b, truth) != 0 || f_run(b, &frame, h_in, IGPU_OUT_CPU16, back, 0) != 0) {
                fprintf(stderr, "[dll_test] set_iso_pattern(truth)/run failed\n");
                return 4;
            }
            const int differs = memcmp(alt, result, n * sizeof(uint16_t)) != 0;
            const int alt_matches_set_clip = memcmp(alt, alt_ref, n * sizeof(uint16_t)) == 0;
            const int identical = memcmp(back, result, n * sizeof(uint16_t)) == 0;
            printf("[dll_test] set_iso_pattern: alternate %d,%d,%d,%d (%s) changes output=%d  alternate byte-identical to the set_clip result for it=%d  restored pattern byte-identical to set_clip result=%d\n",
                   other[0], other[1], other[2], other[3], alt_is_half_swap ? "half swap" : "complement", differs,
                   alt_matches_set_clip, identical);
            /* The parity checks that always count: the pattern-only configure must reproduce, byte for byte, what
             * the full set_clip path gives for the alternate pattern AND for the restored true pattern. A setter
             * that ignored the pattern fails the first whenever the vector is sensitive to the pattern. Whether
             * the alternate's output differs from the truth's depends on the vector (an all-zero input gives the
             * same pixels for any pattern), so a missing difference is reported, not failed. */
            if (!alt_matches_set_clip || !identical) {
                fprintf(stderr, "[dll_test] set_iso_pattern equivalence FAILED\n");
                return 4;
            }
            if (!differs) {
                printf("[dll_test] set_iso_pattern: NOTE the alternate pattern left the pixels unchanged, reason=the-test-vector-is-insensitive-to-the-ISO-pattern (parity with set_clip held)\n");
            }
            free(alt);
            free(alt_ref);
            free(back);
        }
    }

    /* ---- 5. timing ---- */
    igpu_recon_timing_t t;
    if (f_timing(b, &t) == 0) {
        printf("\n[dll_test] last_timing (ms):\n");
        printf("  upload   = %.3f\n", t.upload_ms);
        printf("  kernel   = %.3f\n", t.kernel_ms);
        printf("  download = %.3f\n", t.download_ms);
        printf("  total    = %.3f\n", t.total_ms);
    }

    /* ---- 6. async-H2D exact-match use + mismatch fail-closed fallback ---- */
    uint16_t* preuploaded_result = dll_test_alloc_u16_zeroed(n, "preuploaded_result", malloc);
    if (!preuploaded_result) return 4;
    if (f_preupload(b, 41, h_in, n * sizeof(uint16_t), 1) != 0) {
        fprintf(stderr, "[dll_test] exact preupload rejected\n");
        return 4;
    }
    rc = f_run_preuploaded(b, 41, &frame, h_in,
                           IGPU_OUT_CPU16, preuploaded_result, 0);
    if (rc != 0) {
        fprintf(stderr, "[dll_test] run_preuploaded(exact) returned %d\n", rc);
        return 4;
    }
    igpu_recon_preupload_status_t preupload_status;
    memset(&preupload_status, 0, sizeof(preupload_status));
    if (f_preupload_status(b, &preupload_status) != 0 ||
        !preupload_status.accepted ||
        !preupload_status.used ||
        !preupload_status.exact_match) {
        fprintf(stderr,
                "[dll_test] exact preupload status invalid accepted=%d used=%d exact=%d\n",
                preupload_status.accepted,
                preupload_status.used,
                preupload_status.exact_match);
        return 4;
    }
    const long long preupload_maxabs =
        compare_to_oracle("ASYNC_H2D exact", preuploaded_result,
                          h_out, n, (size_t)clip.width);

    /* ---- 6a. cross-frame token mismatch: preupload 41, run 42, SAME bytes.
     * The staged upload must not be consumed for a different frame even when
     * the bytes are byte-identical to what was staged -- the frame token is
     * the sole admission gate, not a content hash. Fallback output must
     * match the plain synchronous run on the same bytes exactly.
     *
     * The frame-41 slot staged for step 6 above was already consumed by that
     * step's own run_preuploaded(41) call -- take_exact_preupload() sets
     * state=0 on acceptance (igpu_recon_cuda.cu), so without restaging here
     * this call would find no live slot at all and could pass on that
     * technicality alone, never exercising the frame-id compare against a
     * slot that IS live. Restage frame 41 immediately before the frame-42
     * call so a live, wrong-token slot is actually on the table to reject. */
    if (f_preupload(b, 41, h_in, n * sizeof(uint16_t), 0) != 0) {
        fprintf(stderr, "[dll_test] cross-frame restage of frame 41 rejected\n");
        return 4;
    }
    uint16_t* cross_frame_result = dll_test_alloc_u16_zeroed(n, "cross_frame_result", malloc);
    if (!cross_frame_result) return 4;
    rc = f_run_preuploaded(b, 42, &frame, h_in,
                          IGPU_OUT_CPU16, cross_frame_result, 0);
    if (rc != 0) {
        fprintf(stderr, "[dll_test] run_preuploaded(cross-frame) returned %d\n", rc);
        return 4;
    }
    igpu_recon_preupload_status_t cross_frame_status;
    memset(&cross_frame_status, 0, sizeof(cross_frame_status));
    if (f_preupload_status(b, &cross_frame_status) != 0 ||
        cross_frame_status.accepted ||
        cross_frame_status.used ||
        cross_frame_status.exact_match ||
        memcmp(result, cross_frame_result, n * sizeof(uint16_t)) != 0) {
        fprintf(stderr,
                "[dll_test] cross-frame preupload was not rejected accepted=%d used=%d exact=%d\n",
                cross_frame_status.accepted,
                cross_frame_status.used,
                cross_frame_status.exact_match);
        return 4;
    }
    printf("[dll_test] async-H2D cross-frame (41 staged, 42 run) rejected + fell back correctly PASS\n");

    uint16_t* mutated = dll_test_alloc_u16_zeroed(n, "mutated", malloc);
    uint16_t* sync_mutated = dll_test_alloc_u16_zeroed(n, "sync_mutated", malloc);
    uint16_t* fallback_mutated = dll_test_alloc_u16_zeroed(n, "fallback_mutated", malloc);
    if (!mutated || !sync_mutated || !fallback_mutated) {
        free(mutated); free(sync_mutated); free(fallback_mutated);
        return 4;
    }
    memcpy(mutated, h_in, n * sizeof(uint16_t));
    mutated[n / 2] ^= 1u;
    rc = f_run(b, &frame, mutated, IGPU_OUT_CPU16, sync_mutated, 0);
    if (rc != 0) {
        fprintf(stderr, "[dll_test] synchronous mutated oracle returned %d\n", rc);
        return 4;
    }
    if (f_preupload(b, 42, h_in, n * sizeof(uint16_t), 0) != 0) {
        fprintf(stderr, "[dll_test] mismatch preupload rejected\n");
        return 4;
    }
    rc = f_run_preuploaded(b, 42, &frame, mutated,
                           IGPU_OUT_CPU16, fallback_mutated, 0);
    if (rc != 0) {
        fprintf(stderr, "[dll_test] run_preuploaded(mismatch) returned %d\n", rc);
        return 4;
    }
    memset(&preupload_status, 0, sizeof(preupload_status));
    if (f_preupload_status(b, &preupload_status) != 0 ||
        !preupload_status.accepted ||
        preupload_status.used ||
        preupload_status.exact_match ||
        memcmp(sync_mutated, fallback_mutated, n * sizeof(uint16_t)) != 0) {
        fprintf(stderr,
                "[dll_test] mismatch did not fail closed accepted=%d used=%d exact=%d\n",
                preupload_status.accepted,
                preupload_status.used,
                preupload_status.exact_match);
        return 4;
    }
    printf("[dll_test] async-H2D exact path + byte-exact mismatch fallback PASS\n");

    long long gl_maxabs = 0;
    if (run_gl_texture) {
        HiddenGlContext gl;
        if (!create_hidden_gl_context(&gl)) {
            fprintf(stderr, "[dll_test] GL texture mode cannot create a hardware context\n");
            return 5;
        }

        GLuint tex = 0;
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D,
                     0,
                     GL_R16,
                     clip.width,
                     clip.height,
                     0,
                     GL_RED,
                     GL_UNSIGNED_SHORT,
                     NULL);
        GLenum gerr = glGetError();
        if (gerr != GL_NO_ERROR) {
            fprintf(stderr, "[dll_test] glTexImage2D(GL_R16) failed GL error 0x%04x\n", gerr);
            destroy_hidden_gl_context(&gl);
            return 5;
        }

        int gl_rc = f_run(b, &frame, h_in, IGPU_OUT_GL_TEXTURE, NULL, (unsigned int)tex);
        if (gl_rc != 0) {
            fprintf(stderr, "[dll_test] run(GL_TEXTURE) returned %d\n", gl_rc);
            glDeleteTextures(1, &tex);
            destroy_hidden_gl_context(&gl);
            return 5;
        }
        printf("[dll_test] run(GL_TEXTURE) OK\n");

        if (f_timing(b, &t) == 0) {
            printf("\n[dll_test] last_timing GL_TEXTURE (ms):\n");
            printf("  upload   = %.3f\n", t.upload_ms);
            printf("  kernel   = %.3f\n", t.kernel_ms);
            printf("  interop  = %.3f\n", t.download_ms);
            printf("  total    = %.3f\n", t.total_ms);
        }

        uint16_t* gl_result = dll_test_alloc_u16_zeroed(n, "gl_result", malloc);
        if (!gl_result) {
            glDeleteTextures(1, &tex);
            destroy_hidden_gl_context(&gl);
            return 5;
        }
        glBindTexture(GL_TEXTURE_2D, tex);
        glFinish();
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RED, GL_UNSIGNED_SHORT, gl_result);
        gerr = glGetError();
        if (gerr != GL_NO_ERROR) {
            fprintf(stderr, "[dll_test] glGetTexImage(GL_R16) failed GL error 0x%04x\n", gerr);
            free(gl_result);
            glDeleteTextures(1, &tex);
            destroy_hidden_gl_context(&gl);
            return 5;
        }

        gl_maxabs = compare_to_oracle(
            "GL_TEXTURE/R16 readback for test",
            gl_result,
            h_out,
            n,
            (size_t)clip.width);
        free(gl_result);
        glDeleteTextures(1, &tex);
        destroy_hidden_gl_context(&gl);
    }

    f_destroy(b);
    FreeLibrary(dll);

    const bool pass = (maxabs == 0) &&
                      (preupload_maxabs == 0) &&
                      (!run_gl_texture || gl_maxabs == 0);
    printf("\n[dll_test] RESULT: %s (0 LSB target, through the ABI%s)\n",
           pass ? "PASS" : "FAIL",
           run_gl_texture ? " + GL_TEXTURE" : "");
    return pass ? 0 : 1;
}
