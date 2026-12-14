/* NexusOS games round: Direct3D 8 test program (see wgcommon.h for the scene, the command line and the output).
 *
 *   wgd3d8.exe [--hold S --quit-file P] [--size WxH]
 *
 * d3d8.dll is loaded at run time. One stage, "d3d8": a windowed HAL device, the fixed-function scene (lighting,
 * texturing, depth, alpha blending; DrawPrimitiveUP), the back buffer copied to an image surface (CopyRects), locked and
 * checked, Present. */
#define COBJMACROS
#include "wgcommon.h"
#include <d3d8.h>

static HWND window; static IDirect3D8* d3d; static IDirect3DDevice8* device; static IDirect3DTexture8* texture; static int client_w, client_h;
struct ff_vertex { float x, y, z; D3DCOLOR color; float u, v; };
#define FF_FVF (D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1)
struct lit_vertex { float x, y, z, nx, ny, nz; };
#define LIT_FVF (D3DFVF_XYZ | D3DFVF_NORMAL)
static int hr_check(HRESULT hr, const char* what) { return wg_check(SUCCEEDED(hr), what, FAILED(hr) ? "hr=0x%08lx" : NULL, (unsigned long)hr); }

static int draw(void) {
    static const D3DMATRIX projection = {{{2, 0, 0, 0, 0, -2, 0, 0, 0, 0, 1, 0, -1, 1, 0, 1}}}, identity = {{{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}}};
    int failed = FAILED(IDirect3DDevice8_Clear(device, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, D3DCOLOR_XRGB(WG_CLEAR_R, WG_CLEAR_G, WG_CLEAR_B), 1.0f, 0));
    if (FAILED(IDirect3DDevice8_BeginScene(device))) return 0;
    IDirect3DDevice8_SetTransform(device, D3DTS_WORLD, &identity); IDirect3DDevice8_SetTransform(device, D3DTS_VIEW, &identity); IDirect3DDevice8_SetTransform(device, D3DTS_PROJECTION, &projection);
    IDirect3DDevice8_SetRenderState(device, D3DRS_CULLMODE, D3DCULL_NONE); IDirect3DDevice8_SetRenderState(device, D3DRS_ZENABLE, D3DZB_TRUE);
    IDirect3DDevice8_SetRenderState(device, D3DRS_ZFUNC, D3DCMP_LESS); IDirect3DDevice8_SetRenderState(device, D3DRS_ZWRITEENABLE, TRUE);
    IDirect3DDevice8_SetRenderState(device, D3DRS_LIGHTING, FALSE); IDirect3DDevice8_SetRenderState(device, D3DRS_ALPHABLENDENABLE, FALSE);
    IDirect3DDevice8_SetRenderState(device, D3DRS_SRCBLEND, D3DBLEND_SRCALPHA); IDirect3DDevice8_SetRenderState(device, D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    IDirect3DDevice8_SetRenderState(device, D3DRS_AMBIENT, 0); IDirect3DDevice8_SetRenderState(device, D3DRS_SPECULARENABLE, FALSE);
    IDirect3DDevice8_SetTextureStageState(device, 0, D3DTSS_MINFILTER, D3DTEXF_POINT); IDirect3DDevice8_SetTextureStageState(device, 0, D3DTSS_MAGFILTER, D3DTEXF_POINT);
    IDirect3DDevice8_SetTextureStageState(device, 0, D3DTSS_MIPFILTER, D3DTEXF_NONE);
    IDirect3DDevice8_SetTextureStageState(device, 0, D3DTSS_ADDRESSU, D3DTADDRESS_CLAMP); IDirect3DDevice8_SetTextureStageState(device, 0, D3DTSS_ADDRESSV, D3DTADDRESS_CLAMP);
    IDirect3DDevice8_SetTextureStageState(device, 0, D3DTSS_COLORARG1, D3DTA_TEXTURE); IDirect3DDevice8_SetTextureStageState(device, 0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    IDirect3DDevice8_SetTextureStageState(device, 0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE); IDirect3DDevice8_SetTextureStageState(device, 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    IDirect3DDevice8_SetTextureStageState(device, 1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    for (int i = 0; i < WG_QUADS; i++) {
        const struct wg_quad* q = &wg_quads[i]; D3DCOLOR c = D3DCOLOR_COLORVALUE(q->r, q->g, q->b, q->a);
        struct ff_vertex v[4] = {{q->x0, q->y0, q->z, c, 0, 0}, {q->x1, q->y0, q->z, c, 1, 0}, {q->x0, q->y1, q->z, c, 0, 1}, {q->x1, q->y1, q->z, c, 1, 1}};
        IDirect3DDevice8_SetTexture(device, 0, NULL); IDirect3DDevice8_SetTextureStageState(device, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
        IDirect3DDevice8_SetVertexShader(device, FF_FVF);
        if (q->kind == WG_LIT) {
            struct lit_vertex n[4]; for (int k = 0; k < 4; k++) n[k] = (struct lit_vertex){v[k].x, v[k].y, v[k].z, 0, 0, -1};
            D3DLIGHT8 light = {.Type = D3DLIGHT_DIRECTIONAL, .Diffuse = {1, 1, 1, 1}, .Direction = {0, -WG_LIGHT_SIN, WG_LIGHT_COS}};
            D3DMATERIAL8 material = {.Diffuse = {q->r, q->g, q->b, 1}};
            IDirect3DDevice8_SetLight(device, 0, &light); IDirect3DDevice8_LightEnable(device, 0, TRUE); IDirect3DDevice8_SetMaterial(device, &material);
            IDirect3DDevice8_SetRenderState(device, D3DRS_LIGHTING, TRUE); IDirect3DDevice8_SetVertexShader(device, LIT_FVF);
            failed |= FAILED(IDirect3DDevice8_DrawPrimitiveUP(device, D3DPT_TRIANGLESTRIP, 2, n, sizeof(n[0])));
            IDirect3DDevice8_SetRenderState(device, D3DRS_LIGHTING, FALSE); continue;
        }
        if (q->kind == WG_TEXTURED) { IDirect3DDevice8_SetTexture(device, 0, (IDirect3DBaseTexture8*)texture); IDirect3DDevice8_SetTextureStageState(device, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1); }
        if (q->kind == WG_BLEND) IDirect3DDevice8_SetRenderState(device, D3DRS_ALPHABLENDENABLE, TRUE);
        failed |= FAILED(IDirect3DDevice8_DrawPrimitiveUP(device, D3DPT_TRIANGLESTRIP, 2, v, sizeof(v[0])));
        IDirect3DDevice8_SetRenderState(device, D3DRS_ALPHABLENDENABLE, FALSE);
    }
    IDirect3DDevice8_SetTexture(device, 0, NULL);
    failed |= FAILED(IDirect3DDevice8_EndScene(device));
    return !failed;
}
static int frame(void* unused) { (void)unused; draw(); return SUCCEEDED(IDirect3DDevice8_Present(device, NULL, NULL, NULL, NULL)); }

int main(int argc, char** argv) {
    wg_parse(argc, argv, "d3d8");
    HMODULE library = LoadLibraryA("d3d8.dll");
    IDirect3D8* (WINAPI *create)(UINT) = library ? (IDirect3D8* (WINAPI*)(UINT))(void*)GetProcAddress(library, "Direct3DCreate8") : NULL;
    if (!library && WG_BITS == 64 && GetLastError() == ERROR_MOD_NOT_FOUND) { wg_skip("d3d8", "no 64-bit d3d8.dll (Windows itself has none; Wine does)"); return wg_summary(); }
    if (!wg_check(create != NULL, "d3d8.dll loads", "error=%lu", GetLastError())) return wg_summary();
    d3d = create(D3D_SDK_VERSION);
    if (!wg_check(d3d != NULL, "Direct3DCreate8", NULL)) return wg_summary();
    D3DADAPTER_IDENTIFIER8 id; memset(&id, 0, sizeof(id)); D3DCAPS8 caps; memset(&caps, 0, sizeof(caps)); D3DDISPLAYMODE mode = {0};
    IDirect3D8_GetAdapterIdentifier(d3d, D3DADAPTER_DEFAULT, 0, &id); IDirect3D8_GetDeviceCaps(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, &caps);
    IDirect3D8_GetAdapterDisplayMode(d3d, D3DADAPTER_DEFAULT, &mode);
    wg_say("INFO adapter=\"%s\" driver=\"%s\" vs=%lu.%lu ps=%lu.%lu display-mode=%ux%u format=%d", id.Description, id.Driver, (caps.VertexShaderVersion >> 8) & 255,
           caps.VertexShaderVersion & 255, (caps.PixelShaderVersion >> 8) & 255, caps.PixelShaderVersion & 255, mode.Width, mode.Height, (int)mode.Format);
    window = wg_window(wg_args.width, wg_args.height, 0); if (!window) return wg_summary();
    RECT client; GetClientRect(window, &client); client_w = client.right; client_h = client.bottom;
    D3DPRESENT_PARAMETERS pp; memset(&pp, 0, sizeof(pp));
    pp.Windowed = TRUE; pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.hDeviceWindow = window; pp.BackBufferWidth = (UINT)client_w; pp.BackBufferHeight = (UINT)client_h;
    pp.BackBufferFormat = mode.Format; pp.BackBufferCount = 1; pp.EnableAutoDepthStencil = TRUE; pp.AutoDepthStencilFormat = D3DFMT_D24S8;
    HRESULT hr = IDirect3D8_CreateDevice(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &device);
    if (FAILED(hr)) { pp.AutoDepthStencilFormat = D3DFMT_D16; hr = IDirect3D8_CreateDevice(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &device); }
    if (!hr_check(hr, "CreateDevice (HAL, windowed)")) return wg_summary();
    if (!hr_check(IDirect3DDevice8_CreateTexture(device, 2, 2, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &texture), "CreateTexture 2x2 A8R8G8B8")) return wg_summary();
    D3DLOCKED_RECT lock;
    if (!hr_check(IDirect3DTexture8_LockRect(texture, 0, &lock, NULL, 0), "texture LockRect")) return wg_summary();
    for (int y = 0; y < 2; y++) for (int x = 0; x < 2; x++) {
        const unsigned char* s = wg_texture_rgba + (y * 2 + x) * 4; unsigned char* d = (unsigned char*)lock.pBits + y * lock.Pitch + x * 4; d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = s[3]; }
    IDirect3DTexture8_UnlockRect(texture, 0);

    wg_check(draw(), "d3d8: the scene is drawn (Clear, DrawPrimitiveUP, EndScene)", NULL);
    IDirect3DSurface8 *back = NULL, *copy = NULL;
    hr = IDirect3DDevice8_GetBackBuffer(device, 0, D3DBACKBUFFER_TYPE_MONO, &back);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice8_CreateImageSurface(device, (UINT)client_w, (UINT)client_h, pp.BackBufferFormat, &copy);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice8_CopyRects(device, back, NULL, 0, copy, NULL);
    if (SUCCEEDED(hr)) hr = IDirect3DSurface8_LockRect(copy, &lock, NULL, D3DLOCK_READONLY);
    if (hr_check(hr, "d3d8: back buffer copied to an image surface (CopyRects) and locked")) { wg_verify("d3d8", lock.pBits, client_w, client_h, lock.Pitch, 0, 1); IDirect3DSurface8_UnlockRect(copy); }
    if (copy) IDirect3DSurface8_Release(copy);
    if (back) IDirect3DSurface8_Release(back);
    hr_check(IDirect3DDevice8_Present(device, NULL, NULL, NULL, NULL), "d3d8: Present");
    wg_hold(window, "d3d8", frame, NULL);
    IDirect3DTexture8_Release(texture);
    ULONG left = IDirect3DDevice8_Release(device); wg_check(left == 0, "the device is released (no leaked reference)", "references=%lu", left);
    IDirect3D8_Release(d3d); DestroyWindow(window);
    return wg_summary();
}
