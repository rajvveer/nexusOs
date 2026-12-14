/* NexusOS games round: DirectDraw 7 / Direct3D 7 test program (see wgcommon.h for the scene, the command line and the output).
 *
 *   wgddraw.exe [--hold S --quit-file P] [--size WxH] [--fullscreen]
 *
 * ddraw.dll is loaded at run time. Stages (each fills an off-screen surface, locks it, checks the pixels and blits it to
 * the primary surface through a clipper; with --fullscreen: exclusive mode, SetDisplayMode(--size, 32 bit), a flipping
 * chain and Flip):
 *   ddraw    2D only: colour fills (Blt DDBLT_COLORFILL), a 2x2 surface stretched with Blt, written pixels (Lock)
 *   d3d7     IDirect3DDevice7 (TnL HAL, else HAL) on that surface: fixed-function lighting, texturing, Z buffer, blending
 * The 2D stage draws the colours the 3D features would give (lit, blended), since DirectDraw has neither. */
#define COBJMACROS
#define INITGUID
#include "wgcommon.h"
#include <initguid.h>
#include <ddraw.h>
#include <d3d.h>

static HWND window; static int client_w, client_h;
static IDirectDraw7* dd; static IDirectDrawSurface7 *primary, *back, *zbuffer, *small; static IDirectDrawClipper* clipper; static IDirect3DDevice7* device;
static int flipping;   /* --fullscreen: back is the flipping chain's back buffer */

static int hr_check(HRESULT hr, const char* what) { return wg_check(SUCCEEDED(hr), what, FAILED(hr) ? "hr=0x%08lx" : NULL, (unsigned long)hr); }
static void pixel_format(DDPIXELFORMAT* f, int alpha) {
    memset(f, 0, sizeof(*f)); f->dwSize = sizeof(*f); f->dwFlags = DDPF_RGB | (alpha ? DDPF_ALPHAPIXELS : 0); f->dwRGBBitCount = 32;
    f->dwRBitMask = 0x00FF0000; f->dwGBitMask = 0x0000FF00; f->dwBBitMask = 0x000000FF; f->dwRGBAlphaBitMask = alpha ? 0xFF000000 : 0;
}
static DWORD rgb(int r, int g, int b) { return 0xFF000000u | ((DWORD)r << 16) | ((DWORD)g << 8) | (DWORD)b; }
static RECT quad_rect(const struct wg_quad* q) {
    RECT r = {(LONG)(q->x0 * client_w + 0.5f), (LONG)(q->y0 * client_h + 0.5f), (LONG)(q->x1 * client_w + 0.5f), (LONG)(q->y1 * client_h + 0.5f)}; return r;
}
static HRESULT fill(const RECT* r, DWORD colour) {
    DDBLTFX fx; memset(&fx, 0, sizeof(fx)); fx.dwSize = sizeof(fx); fx.dwFillColor = colour;
    return IDirectDrawSurface7_Blt(back, (RECT*)r, NULL, NULL, DDBLT_COLORFILL | DDBLT_WAIT, &fx);
}

/* ---- stage ddraw ---- */
static int ddraw_draw(void) {
    HRESULT hr = fill(NULL, rgb(WG_CLEAR_R, WG_CLEAR_G, WG_CLEAR_B)); int failed = FAILED(hr);
    for (int i = 0; i < WG_QUADS; i++) {
        const struct wg_quad* q = &wg_quads[i]; RECT r = quad_rect(q);
        if (i == 6) continue;   /* the far red quad of the depth test: there is no Z buffer in 2D */
        if (q->kind == WG_TEXTURED) { failed |= FAILED(IDirectDrawSurface7_Blt(back, &r, small, NULL, DDBLT_WAIT, NULL)); continue; }
        if (q->kind == WG_LIT) { failed |= FAILED(fill(&r, rgb(0, 128, 0))); continue; }
        if (q->kind == WG_BLEND) {   /* written pixel by pixel: mid grey */
            DDSURFACEDESC2 d; memset(&d, 0, sizeof(d)); d.dwSize = sizeof(d);
            if (FAILED(IDirectDrawSurface7_Lock(back, &r, &d, DDLOCK_WAIT | DDLOCK_WRITEONLY, NULL))) { failed = 1; continue; }
            for (LONG y = 0; y < r.bottom - r.top; y++) { DWORD* row = (DWORD*)((char*)d.lpSurface + y * d.lPitch); for (LONG x = 0; x < r.right - r.left; x++) row[x] = rgb(128, 128, 128); }
            IDirectDrawSurface7_Unlock(back, &r); continue;
        }
        failed |= FAILED(fill(&r, rgb((int)(q->r * 255), (int)(q->g * 255), (int)(q->b * 255))));
    }
    return !failed;
}

/* ---- stage d3d7 ---- */
struct ff_vertex { float x, y, z; D3DCOLOR color; float u, v; };
#define FF_FVF (D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1)
struct lit_vertex { float x, y, z, nx, ny, nz; };
#define LIT_FVF (D3DFVF_XYZ | D3DFVF_NORMAL)
static IDirectDrawSurface7* texture;
static int d3d7_draw(void) {
    static D3DMATRIX projection = {2, 0, 0, 0, 0, -2, 0, 0, 0, 0, 1, 0, -1, 1, 0, 1}, identity = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    D3DVIEWPORT7 viewport = {0, 0, (DWORD)client_w, (DWORD)client_h, 0, 1}; int failed = 0;
    failed |= FAILED(IDirect3DDevice7_SetViewport(device, &viewport));
    failed |= FAILED(IDirect3DDevice7_Clear(device, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, rgb(WG_CLEAR_R, WG_CLEAR_G, WG_CLEAR_B), 1.0f, 0));
    if (FAILED(IDirect3DDevice7_BeginScene(device))) return 0;
    IDirect3DDevice7_SetTransform(device, D3DTRANSFORMSTATE_WORLD, &identity); IDirect3DDevice7_SetTransform(device, D3DTRANSFORMSTATE_VIEW, &identity);
    IDirect3DDevice7_SetTransform(device, D3DTRANSFORMSTATE_PROJECTION, &projection);
    IDirect3DDevice7_SetRenderState(device, D3DRENDERSTATE_CULLMODE, D3DCULL_NONE); IDirect3DDevice7_SetRenderState(device, D3DRENDERSTATE_ZENABLE, D3DZB_TRUE);
    IDirect3DDevice7_SetRenderState(device, D3DRENDERSTATE_ZFUNC, D3DCMP_LESS); IDirect3DDevice7_SetRenderState(device, D3DRENDERSTATE_ZWRITEENABLE, TRUE);
    IDirect3DDevice7_SetRenderState(device, D3DRENDERSTATE_LIGHTING, FALSE); IDirect3DDevice7_SetRenderState(device, D3DRENDERSTATE_ALPHABLENDENABLE, FALSE);
    IDirect3DDevice7_SetRenderState(device, D3DRENDERSTATE_SRCBLEND, D3DBLEND_SRCALPHA); IDirect3DDevice7_SetRenderState(device, D3DRENDERSTATE_DESTBLEND, D3DBLEND_INVSRCALPHA);
    IDirect3DDevice7_SetRenderState(device, D3DRENDERSTATE_AMBIENT, 0); IDirect3DDevice7_SetRenderState(device, D3DRENDERSTATE_SPECULARENABLE, FALSE);
    IDirect3DDevice7_SetTextureStageState(device, 0, D3DTSS_MINFILTER, D3DTFN_POINT); IDirect3DDevice7_SetTextureStageState(device, 0, D3DTSS_MAGFILTER, D3DTFG_POINT);
    IDirect3DDevice7_SetTextureStageState(device, 0, D3DTSS_MIPFILTER, D3DTFP_NONE);
    IDirect3DDevice7_SetTextureStageState(device, 0, D3DTSS_ADDRESSU, D3DTADDRESS_CLAMP); IDirect3DDevice7_SetTextureStageState(device, 0, D3DTSS_ADDRESSV, D3DTADDRESS_CLAMP);
    IDirect3DDevice7_SetTextureStageState(device, 0, D3DTSS_COLORARG1, D3DTA_TEXTURE); IDirect3DDevice7_SetTextureStageState(device, 0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    IDirect3DDevice7_SetTextureStageState(device, 0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE); IDirect3DDevice7_SetTextureStageState(device, 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    IDirect3DDevice7_SetTextureStageState(device, 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    for (int i = 0; i < WG_QUADS; i++) {
        const struct wg_quad* q = &wg_quads[i]; D3DCOLOR c = D3DRGBA(q->r, q->g, q->b, q->a);
        struct ff_vertex v[4] = {{q->x0, q->y0, q->z, c, 0, 0}, {q->x1, q->y0, q->z, c, 1, 0}, {q->x0, q->y1, q->z, c, 0, 1}, {q->x1, q->y1, q->z, c, 1, 1}};
        IDirect3DDevice7_SetTexture(device, 0, NULL); IDirect3DDevice7_SetTextureStageState(device, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
        if (q->kind == WG_LIT) {
            struct lit_vertex n[4]; for (int k = 0; k < 4; k++) n[k] = (struct lit_vertex){v[k].x, v[k].y, v[k].z, 0, 0, -1};
            D3DLIGHT7 light; memset(&light, 0, sizeof(light)); light.dltType = D3DLIGHT_DIRECTIONAL; light.dcvDiffuse.r = light.dcvDiffuse.g = light.dcvDiffuse.b = 1;
            light.dvDirection.x = 0; light.dvDirection.y = -WG_LIGHT_SIN; light.dvDirection.z = WG_LIGHT_COS;
            D3DMATERIAL7 material; memset(&material, 0, sizeof(material)); material.diffuse.r = q->r; material.diffuse.g = q->g; material.diffuse.b = q->b; material.diffuse.a = 1;
            IDirect3DDevice7_SetLight(device, 0, &light); IDirect3DDevice7_LightEnable(device, 0, TRUE); IDirect3DDevice7_SetMaterial(device, &material);
            IDirect3DDevice7_SetRenderState(device, D3DRENDERSTATE_LIGHTING, TRUE);
            failed |= FAILED(IDirect3DDevice7_DrawPrimitive(device, D3DPT_TRIANGLESTRIP, LIT_FVF, n, 4, 0));
            IDirect3DDevice7_SetRenderState(device, D3DRENDERSTATE_LIGHTING, FALSE); continue;
        }
        if (q->kind == WG_TEXTURED) { IDirect3DDevice7_SetTexture(device, 0, texture); IDirect3DDevice7_SetTextureStageState(device, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1); }
        if (q->kind == WG_BLEND) IDirect3DDevice7_SetRenderState(device, D3DRENDERSTATE_ALPHABLENDENABLE, TRUE);
        failed |= FAILED(IDirect3DDevice7_DrawPrimitive(device, D3DPT_TRIANGLESTRIP, FF_FVF, v, 4, 0));
        IDirect3DDevice7_SetRenderState(device, D3DRENDERSTATE_ALPHABLENDENABLE, FALSE);
    }
    IDirect3DDevice7_SetTexture(device, 0, NULL);
    failed |= FAILED(IDirect3DDevice7_EndScene(device));
    return !failed;
}

/* ---- read back + present ---- */
static int read_and_verify(const char* stage) {
    DDSURFACEDESC2 d; memset(&d, 0, sizeof(d)); d.dwSize = sizeof(d); char what[120]; int ok = 0;
    HRESULT hr = IDirectDrawSurface7_Lock(back, NULL, &d, DDLOCK_WAIT | DDLOCK_READONLY, NULL);
    snprintf(what, sizeof(what), "%s: the surface is locked for reading (32 bits per pixel)", stage);
    if (wg_check(SUCCEEDED(hr) && d.ddpfPixelFormat.dwRGBBitCount == 32, what, "hr=0x%08lx bits=%lu", (unsigned long)hr, SUCCEEDED(hr) ? d.ddpfPixelFormat.dwRGBBitCount : 0)) {
        ok = wg_verify(stage, d.lpSurface, client_w, client_h, d.lPitch, 0, d.ddpfPixelFormat.dwRBitMask == 0x00FF0000);
    }
    if (SUCCEEDED(hr)) IDirectDrawSurface7_Unlock(back, NULL);
    return ok;
}
static HRESULT show(void) {
    if (flipping) return IDirectDrawSurface7_Flip(primary, NULL, DDFLIP_WAIT);
    POINT origin = {0, 0}; ClientToScreen(window, &origin); RECT target = {origin.x, origin.y, origin.x + client_w, origin.y + client_h};
    return IDirectDrawSurface7_Blt(primary, &target, back, NULL, DDBLT_WAIT, NULL);
}
static int present(const char* stage) {
    HRESULT hr = show(); char what[96]; snprintf(what, sizeof(what), flipping ? "%s: Flip" : "%s: Blt to the primary surface", stage); return hr_check(hr, what);
}
static int ddraw_frame(void* unused) { (void)unused; if (flipping) ddraw_draw(); return SUCCEEDED(show()); }
static int d3d7_frame(void* unused) { (void)unused; if (flipping) d3d7_draw(); return SUCCEEDED(show()); }

static HRESULT WINAPI count_modes(DDSURFACEDESC2* desc, void* context) { (void)desc; (*(int*)context)++; return DDENUMRET_OK; }

int main(int argc, char** argv) {
    wg_parse(argc, argv, "ddraw");
    HMODULE library = LoadLibraryA("ddraw.dll");
    HRESULT (WINAPI *create)(GUID*, void**, REFIID, IUnknown*) = library ? (void*)GetProcAddress(library, "DirectDrawCreateEx") : NULL;
    if (!wg_check(create != NULL, "ddraw.dll loads", "error=%lu", GetLastError())) return wg_summary();
    if (!hr_check(create(NULL, (void**)&dd, &IID_IDirectDraw7, NULL), "DirectDrawCreateEx (IDirectDraw7)")) return wg_summary();
    DDDEVICEIDENTIFIER2 id; memset(&id, 0, sizeof(id)); IDirectDraw7_GetDeviceIdentifier(dd, &id, 0);
    DDSURFACEDESC2 mode; memset(&mode, 0, sizeof(mode)); mode.dwSize = sizeof(mode); IDirectDraw7_GetDisplayMode(dd, &mode); int modes = 0;
    IDirectDraw7_EnumDisplayModes(dd, 0, NULL, &modes, count_modes);
    wg_say("INFO adapter=\"%s\" driver=\"%s\" display-mode=%lux%lux%lu modes=%d", id.szDescription, id.szDriver, mode.dwWidth, mode.dwHeight, mode.ddpfPixelFormat.dwRGBBitCount, modes);
    window = wg_window(wg_args.width, wg_args.height, wg_args.fullscreen); if (!window) return wg_summary();
    RECT client; GetClientRect(window, &client); client_w = wg_args.fullscreen ? wg_args.width : client.right; client_h = wg_args.fullscreen ? wg_args.height : client.bottom;
    DDSURFACEDESC2 desc; HRESULT hr;
    if (wg_args.fullscreen) {
        if (!hr_check(IDirectDraw7_SetCooperativeLevel(dd, window, DDSCL_EXCLUSIVE | DDSCL_FULLSCREEN), "SetCooperativeLevel (exclusive fullscreen)")) return wg_summary();
        char what[96]; snprintf(what, sizeof(what), "SetDisplayMode %dx%dx32", client_w, client_h);
        if (!hr_check(IDirectDraw7_SetDisplayMode(dd, (DWORD)client_w, (DWORD)client_h, 32, 0, 0), what)) return wg_summary();
        memset(&desc, 0, sizeof(desc)); desc.dwSize = sizeof(desc); desc.dwFlags = DDSD_CAPS | DDSD_BACKBUFFERCOUNT; desc.dwBackBufferCount = 1;
        desc.ddsCaps.dwCaps = DDSCAPS_PRIMARYSURFACE | DDSCAPS_FLIP | DDSCAPS_COMPLEX | DDSCAPS_3DDEVICE;
        if (!hr_check(IDirectDraw7_CreateSurface(dd, &desc, &primary, NULL), "CreateSurface (primary flipping chain)")) return wg_summary();
        DDSCAPS2 caps = {DDSCAPS_BACKBUFFER, 0, 0, {0}};
        if (!hr_check(IDirectDrawSurface7_GetAttachedSurface(primary, &caps, &back), "GetAttachedSurface (back buffer)")) return wg_summary();
        flipping = 1;
        memset(&mode, 0, sizeof(mode)); mode.dwSize = sizeof(mode); IDirectDraw7_GetDisplayMode(dd, &mode);
        wg_check((int)mode.dwWidth == client_w && (int)mode.dwHeight == client_h, "GetDisplayMode reports the mode that was set", "got=%lux%lu", mode.dwWidth, mode.dwHeight);
    } else {
        if (!hr_check(IDirectDraw7_SetCooperativeLevel(dd, window, DDSCL_NORMAL), "SetCooperativeLevel (normal)")) return wg_summary();
        memset(&desc, 0, sizeof(desc)); desc.dwSize = sizeof(desc); desc.dwFlags = DDSD_CAPS; desc.ddsCaps.dwCaps = DDSCAPS_PRIMARYSURFACE;
        if (!hr_check(IDirectDraw7_CreateSurface(dd, &desc, &primary, NULL), "CreateSurface (primary)")) return wg_summary();
        if (hr_check(IDirectDraw7_CreateClipper(dd, 0, &clipper, NULL), "CreateClipper")) { IDirectDrawClipper_SetHWnd(clipper, 0, window); IDirectDrawSurface7_SetClipper(primary, clipper); }
        memset(&desc, 0, sizeof(desc)); desc.dwSize = sizeof(desc); desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
        desc.dwWidth = (DWORD)client_w; desc.dwHeight = (DWORD)client_h; desc.ddsCaps.dwCaps = DDSCAPS_OFFSCREENPLAIN | DDSCAPS_3DDEVICE; pixel_format(&desc.ddpfPixelFormat, 0);
        if (!hr_check(IDirectDraw7_CreateSurface(dd, &desc, &back, NULL), "CreateSurface (off-screen render target)")) return wg_summary();
    }
    /* the 2x2 picture as a plain surface */
    memset(&desc, 0, sizeof(desc)); desc.dwSize = sizeof(desc); desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT; desc.dwWidth = desc.dwHeight = 2;
    desc.ddsCaps.dwCaps = DDSCAPS_OFFSCREENPLAIN | DDSCAPS_SYSTEMMEMORY; pixel_format(&desc.ddpfPixelFormat, 0);
    if (!hr_check(IDirectDraw7_CreateSurface(dd, &desc, &small, NULL), "CreateSurface (2x2)")) return wg_summary();
    for (int pass = 0; pass < 2; pass++) {   /* the plain surface, later the texture */
        IDirectDrawSurface7* target = pass ? texture : small; if (!target) continue;
        memset(&desc, 0, sizeof(desc)); desc.dwSize = sizeof(desc);
        if (!hr_check(IDirectDrawSurface7_Lock(target, NULL, &desc, DDLOCK_WAIT, NULL), pass ? "texture Lock" : "2x2 surface Lock")) return wg_summary();
        for (int y = 0; y < 2; y++) for (int x = 0; x < 2; x++) { const unsigned char* s = wg_texture_rgba + (y * 2 + x) * 4; ((DWORD*)((char*)desc.lpSurface + y * desc.lPitch))[x] = rgb(s[0], s[1], s[2]); }
        IDirectDrawSurface7_Unlock(target, NULL);
        if (pass) break;
        wg_check(ddraw_draw(), "ddraw: colour fills, a stretched Blt and written pixels succeed", NULL);
        read_and_verify("ddraw"); present("ddraw"); wg_hold(window, flipping ? "fullscreen" : "ddraw", ddraw_frame, NULL);
        /* Direct3D 7 on the same surface */
        IDirect3D7* d3d = NULL;
        hr = IDirectDraw7_QueryInterface(dd, &IID_IDirect3D7, (void**)&d3d);
        if (hr == E_NOINTERFACE && WG_BITS == 64) { wg_skip("d3d7", "no IDirect3D7 in a 64-bit process (as on Windows itself)"); break; }
        if (!hr_check(hr, "d3d7: IDirect3D7 from the DirectDraw object")) break;
        memset(&desc, 0, sizeof(desc)); desc.dwSize = sizeof(desc); desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
        desc.dwWidth = (DWORD)client_w; desc.dwHeight = (DWORD)client_h; desc.ddsCaps.dwCaps = DDSCAPS_ZBUFFER;
        desc.ddpfPixelFormat.dwSize = sizeof(desc.ddpfPixelFormat); desc.ddpfPixelFormat.dwFlags = DDPF_ZBUFFER; desc.ddpfPixelFormat.dwZBufferBitDepth = 16; desc.ddpfPixelFormat.dwZBitMask = 0xFFFF;
        if (!hr_check(IDirectDraw7_CreateSurface(dd, &desc, &zbuffer, NULL), "d3d7: CreateSurface (16-bit Z buffer)") ||
            !hr_check(IDirectDrawSurface7_AddAttachedSurface(back, zbuffer), "d3d7: Z buffer attached to the render target")) { IDirect3D7_Release(d3d); break; }
        hr = IDirect3D7_CreateDevice(d3d, &IID_IDirect3DTnLHalDevice, back, &device); const char* kind = "TnL HAL";
        if (FAILED(hr)) { hr = IDirect3D7_CreateDevice(d3d, &IID_IDirect3DHALDevice, back, &device); kind = "HAL"; }
        IDirect3D7_Release(d3d);
        if (!hr_check(hr, "d3d7: CreateDevice (hardware)")) break;
        wg_say("INFO d3d7-device=\"%s\"", kind);
        memset(&desc, 0, sizeof(desc)); desc.dwSize = sizeof(desc); desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT; desc.dwWidth = desc.dwHeight = 2;
        desc.ddsCaps.dwCaps = DDSCAPS_TEXTURE; desc.ddsCaps.dwCaps2 = DDSCAPS2_TEXTUREMANAGE; pixel_format(&desc.ddpfPixelFormat, 1);
        if (!hr_check(IDirectDraw7_CreateSurface(dd, &desc, &texture, NULL), "d3d7: CreateSurface (managed texture)")) break;
    }
    if (device && texture) {
        wg_check(d3d7_draw(), "d3d7: the scene is drawn (Clear, DrawPrimitive, EndScene)", NULL);
        read_and_verify("d3d7"); present("d3d7"); if (!flipping) wg_hold(window, "d3d7", d3d7_frame, NULL);
    }
    if (device) IDirect3DDevice7_Release(device);
    if (texture) IDirectDrawSurface7_Release(texture);
    if (zbuffer) { IDirectDrawSurface7_DeleteAttachedSurface(back, 0, zbuffer); IDirectDrawSurface7_Release(zbuffer); }
    IDirectDrawSurface7_Release(small); IDirectDrawSurface7_Release(back);
    if (clipper) IDirectDrawClipper_Release(clipper);
    IDirectDrawSurface7_Release(primary);
    if (wg_args.fullscreen) {
        hr_check(IDirectDraw7_RestoreDisplayMode(dd), "RestoreDisplayMode"); hr_check(IDirectDraw7_SetCooperativeLevel(dd, window, DDSCL_NORMAL), "SetCooperativeLevel (back to normal)");
    }
    ULONG left = IDirectDraw7_Release(dd); wg_check(left == 0, "the DirectDraw object is released (no leaked reference)", "references=%lu", left);
    DestroyWindow(window);
    return wg_summary();
}
