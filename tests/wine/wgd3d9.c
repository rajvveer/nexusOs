/* NexusOS games round: Direct3D 9 test program (see wgcommon.h for the scene, the command line and the output).
 *
 *   wgd3d9.exe [--hold S --quit-file P] [--size WxH] [--fullscreen] [--bench tri|fill --seconds N --vsync 0|1]
 *
 * d3d9.dll and d3dcompiler_47.dll are loaded at run time. Stages (each renders the scene, reads the back buffer with
 * GetRenderTargetData, checks it and presents):
 *   ff       fixed function: lighting, texturing, depth, alpha blending; DrawPrimitiveUP, a vertex buffer, an index buffer
 *   shader   vs_2_0 / ps_2_0 compiled from HLSL by D3DCompile, a vertex declaration
 *   rtt      the scene rendered into a texture, that texture drawn over the whole back buffer
 *   resized  the window grown to 800x600 and the device Reset (not with --fullscreen)
 * --fullscreen creates an exclusive fullscreen device in the mode given by --size; then also
 *   refocus  the host takes the focus away: the device is lost (D3DERR_DEVICELOST), Direct3D minimizes the window and
 *            puts the desktop's mode back; with the focus back the device wants a Reset (D3DERR_DEVICENOTRESET), after
 *            which the scene is drawn in the fullscreen mode again. A renderer that keeps the device without the
 *            focus (DXVK's default) is accepted too: the program goes on presenting - a call that may wait while the
 *            window is hidden - and draws the scene once it is in front again */
#define COBJMACROS
#include "wgcommon.h"
#include <d3d9.h>
#include <d3dcommon.h>

static HWND window; static IDirect3D9* d3d; static IDirect3DDevice9* device; static D3DPRESENT_PARAMETERS pp;
static int client_w, client_h;
static IDirect3DTexture9* scene_texture; static IDirect3DVertexBuffer9* scene_vb; static IDirect3DIndexBuffer9* scene_ib;
typedef HRESULT (WINAPI *compile_fn)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);

struct ff_vertex { float x, y, z; D3DCOLOR color; float u, v; };
#define FF_FVF (D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1)
struct lit_vertex { float x, y, z, nx, ny, nz; };
#define LIT_FVF (D3DFVF_XYZ | D3DFVF_NORMAL)
static D3DCOLOR color_of(const struct wg_quad* q) { return D3DCOLOR_COLORVALUE(q->r, q->g, q->b, q->a); }
static void quad_vertices(const struct wg_quad* q, struct ff_vertex v[4]) {   /* triangle strip */
    D3DCOLOR c = color_of(q);
    v[0] = (struct ff_vertex){q->x0, q->y0, q->z, c, 0, 0}; v[1] = (struct ff_vertex){q->x1, q->y0, q->z, c, 1, 0};
    v[2] = (struct ff_vertex){q->x0, q->y1, q->z, c, 0, 1}; v[3] = (struct ff_vertex){q->x1, q->y1, q->z, c, 1, 1};
}
/* window fractions (y down) and z 0..1 to clip space; row vectors */
static const D3DMATRIX scene_projection = {{{2, 0, 0, 0, 0, -2, 0, 0, 0, 0, 1, 0, -1, 1, 0, 1}}};
static const D3DMATRIX identity = {{{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}}};

static int hr_check(HRESULT hr, const char* what) { return wg_check(SUCCEEDED(hr), what, FAILED(hr) ? "hr=0x%08lx" : NULL, (unsigned long)hr); }

static int scene_resources(void) {
    HRESULT hr = IDirect3DDevice9_CreateTexture(device, 2, 2, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &scene_texture, NULL);
    if (!hr_check(hr, "CreateTexture 2x2 A8R8G8B8")) return 0;
    D3DLOCKED_RECT lock;
    if (!hr_check(IDirect3DTexture9_LockRect(scene_texture, 0, &lock, NULL, 0), "texture LockRect")) return 0;
    for (int y = 0; y < 2; y++) for (int x = 0; x < 2; x++) {
        const unsigned char* s = wg_texture_rgba + (y * 2 + x) * 4; unsigned char* d = (unsigned char*)lock.pBits + y * lock.Pitch + x * 4;
        d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = s[3];
    }
    IDirect3DTexture9_UnlockRect(scene_texture, 0);
    /* green through a vertex buffer, blue through vertex + index buffers */
    hr = IDirect3DDevice9_CreateVertexBuffer(device, 8 * sizeof(struct ff_vertex), D3DUSAGE_WRITEONLY, FF_FVF, D3DPOOL_MANAGED, &scene_vb, NULL);
    if (!hr_check(hr, "CreateVertexBuffer")) return 0;
    void* data;
    if (!hr_check(IDirect3DVertexBuffer9_Lock(scene_vb, 0, 0, &data, 0), "vertex buffer Lock")) return 0;
    quad_vertices(&wg_quads[1], data); quad_vertices(&wg_quads[2], (struct ff_vertex*)data + 4); IDirect3DVertexBuffer9_Unlock(scene_vb);
    hr = IDirect3DDevice9_CreateIndexBuffer(device, 6 * sizeof(WORD), D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &scene_ib, NULL);
    if (!hr_check(hr, "CreateIndexBuffer")) return 0;
    if (!hr_check(IDirect3DIndexBuffer9_Lock(scene_ib, 0, 0, &data, 0), "index buffer Lock")) return 0;
    static const WORD indices[6] = {4, 5, 6, 6, 5, 7}; memcpy(data, indices, sizeof(indices)); IDirect3DIndexBuffer9_Unlock(scene_ib);
    return 1;
}
static void common_states(void) {
    IDirect3DDevice9_SetRenderState(device, D3DRS_CULLMODE, D3DCULL_NONE); IDirect3DDevice9_SetRenderState(device, D3DRS_ZENABLE, D3DZB_TRUE);
    IDirect3DDevice9_SetRenderState(device, D3DRS_ZFUNC, D3DCMP_LESS); IDirect3DDevice9_SetRenderState(device, D3DRS_ZWRITEENABLE, TRUE);
    IDirect3DDevice9_SetRenderState(device, D3DRS_LIGHTING, FALSE); IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHABLENDENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(device, D3DRS_SRCBLEND, D3DBLEND_SRCALPHA); IDirect3DDevice9_SetRenderState(device, D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    IDirect3DDevice9_SetRenderState(device, D3DRS_SPECULARENABLE, FALSE); IDirect3DDevice9_SetRenderState(device, D3DRS_AMBIENT, 0);
    IDirect3DDevice9_SetRenderState(device, D3DRS_SCISSORTESTENABLE, FALSE); IDirect3DDevice9_SetRenderState(device, D3DRS_FOGENABLE, FALSE);
    IDirect3DDevice9_SetSamplerState(device, 0, D3DSAMP_MINFILTER, D3DTEXF_POINT); IDirect3DDevice9_SetSamplerState(device, 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    IDirect3DDevice9_SetSamplerState(device, 0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    IDirect3DDevice9_SetSamplerState(device, 0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); IDirect3DDevice9_SetSamplerState(device, 0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
}
static void clear_scene(void) {
    IDirect3DDevice9_Clear(device, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, D3DCOLOR_XRGB(WG_CLEAR_R, WG_CLEAR_G, WG_CLEAR_B), 1.0f, 0);
}

/* ---- stage ff ---- */
static void ff_draw(void) {
    clear_scene(); if (FAILED(IDirect3DDevice9_BeginScene(device))) return;
    common_states();
    IDirect3DDevice9_SetVertexShader(device, NULL); IDirect3DDevice9_SetPixelShader(device, NULL);
    IDirect3DDevice9_SetTransform(device, D3DTS_WORLD, &identity); IDirect3DDevice9_SetTransform(device, D3DTS_VIEW, &identity);
    IDirect3DDevice9_SetTransform(device, D3DTS_PROJECTION, &scene_projection);
    IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_COLORARG1, D3DTA_TEXTURE); IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE); IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    IDirect3DDevice9_SetTextureStageState(device, 1, D3DTSS_COLOROP, D3DTOP_DISABLE); IDirect3DDevice9_SetTextureStageState(device, 1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    for (int i = 0; i < WG_QUADS; i++) {
        const struct wg_quad* q = &wg_quads[i]; struct ff_vertex v[4]; quad_vertices(q, v);
        IDirect3DDevice9_SetTexture(device, 0, NULL); IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
        IDirect3DDevice9_SetFVF(device, FF_FVF);
        if (i == 1) { IDirect3DDevice9_SetStreamSource(device, 0, scene_vb, 0, sizeof(struct ff_vertex)); IDirect3DDevice9_DrawPrimitive(device, D3DPT_TRIANGLESTRIP, 0, 2); continue; }
        if (i == 2) {
            IDirect3DDevice9_SetStreamSource(device, 0, scene_vb, 0, sizeof(struct ff_vertex)); IDirect3DDevice9_SetIndices(device, scene_ib);
            IDirect3DDevice9_DrawIndexedPrimitive(device, D3DPT_TRIANGLELIST, 0, 4, 4, 0, 2); continue;
        }
        if (q->kind == WG_LIT) {
            struct lit_vertex n[4]; for (int k = 0; k < 4; k++) n[k] = (struct lit_vertex){v[k].x, v[k].y, v[k].z, 0, 0, -1};
            D3DLIGHT9 light = {.Type = D3DLIGHT_DIRECTIONAL, .Diffuse = {1, 1, 1, 1}, .Direction = {0, -WG_LIGHT_SIN, WG_LIGHT_COS}};
            D3DMATERIAL9 material = {.Diffuse = {q->r, q->g, q->b, 1}};
            IDirect3DDevice9_SetLight(device, 0, &light); IDirect3DDevice9_LightEnable(device, 0, TRUE); IDirect3DDevice9_SetMaterial(device, &material);
            IDirect3DDevice9_SetRenderState(device, D3DRS_LIGHTING, TRUE); IDirect3DDevice9_SetFVF(device, LIT_FVF);
            IDirect3DDevice9_DrawPrimitiveUP(device, D3DPT_TRIANGLESTRIP, 2, n, sizeof(n[0]));
            IDirect3DDevice9_SetRenderState(device, D3DRS_LIGHTING, FALSE); continue;
        }
        if (q->kind == WG_TEXTURED) { IDirect3DDevice9_SetTexture(device, 0, (IDirect3DBaseTexture9*)scene_texture); IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1); }
        if (q->kind == WG_BLEND) IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHABLENDENABLE, TRUE);
        IDirect3DDevice9_DrawPrimitiveUP(device, D3DPT_TRIANGLESTRIP, 2, v, sizeof(v[0]));
        IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHABLENDENABLE, FALSE);
    }
    IDirect3DDevice9_SetTexture(device, 0, NULL);
    IDirect3DDevice9_EndScene(device);
}

/* ---- read back + present ---- */
static int read_and_verify(const char* stage) {
    IDirect3DSurface9 *back = NULL, *copy = NULL; int ok = 0; char what[120];
    HRESULT hr = IDirect3DDevice9_GetBackBuffer(device, 0, 0, D3DBACKBUFFER_TYPE_MONO, &back);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_CreateOffscreenPlainSurface(device, (UINT)client_w, (UINT)client_h, pp.BackBufferFormat, D3DPOOL_SYSTEMMEM, &copy, NULL);
    if (SUCCEEDED(hr)) hr = IDirect3DDevice9_GetRenderTargetData(device, back, copy);
    D3DLOCKED_RECT lock;
    if (SUCCEEDED(hr)) hr = IDirect3DSurface9_LockRect(copy, &lock, NULL, D3DLOCK_READONLY);
    snprintf(what, sizeof(what), "%s: back buffer read back (GetRenderTargetData)", stage);
    if (hr_check(hr, what)) { ok = wg_verify(stage, lock.pBits, client_w, client_h, lock.Pitch, 0, 1); IDirect3DSurface9_UnlockRect(copy); }
    if (copy) IDirect3DSurface9_Release(copy);
    if (back) IDirect3DSurface9_Release(back);
    return ok;
}
static int present(const char* stage) {
    HRESULT hr = IDirect3DDevice9_Present(device, NULL, NULL, NULL, NULL); char what[96]; snprintf(what, sizeof(what), "%s: Present", stage);
    return hr_check(hr, what);
}
static int ff_frame(void* unused) { (void)unused; ff_draw(); return SUCCEEDED(IDirect3DDevice9_Present(device, NULL, NULL, NULL, NULL)); }

/* ---- stage shader ---- */
static const char shader_source[] =
    "float3 light : register(c0);\n"
    "sampler2D tex : register(s0);\n"
    "struct VSIN { float3 pos : POSITION; float4 color : COLOR0; float3 uvk : TEXCOORD0; };\n"
    "struct VSOUT { float4 pos : POSITION; float4 color : COLOR0; float3 uvk : TEXCOORD0; };\n"
    "VSOUT vs(VSIN i) {\n"
    "  VSOUT o; o.pos = float4(i.pos.x * 2 - 1, 1 - i.pos.y * 2, i.pos.z, 1);\n"
    "  float d = max(dot(float3(0, 0, 1), light), 0);\n"
    "  o.color = (i.uvk.z > 1.5 && i.uvk.z < 2.5) ? float4(i.color.rgb * d, i.color.a) : i.color;\n"
    "  o.uvk = i.uvk; return o;\n"
    "}\n"
    "float4 ps(VSOUT i) : COLOR { return (i.uvk.z > 0.5 && i.uvk.z < 1.5) ? tex2D(tex, i.uvk.xy) : i.color; }\n";
struct shader_vertex { float x, y, z, r, g, b, a, u, v, kind; };
static IDirect3DVertexShader9* vertex_shader; static IDirect3DPixelShader9* pixel_shader; static IDirect3DVertexDeclaration9* declaration;
static struct shader_vertex shader_vertices[WG_QUADS * 4];
static ID3DBlob* compile(compile_fn fn, const char* entry, const char* target) {
    ID3DBlob *code = NULL, *errors = NULL; char what[96]; snprintf(what, sizeof(what), "shader: D3DCompile %s", target);
    HRESULT hr = fn(shader_source, sizeof(shader_source) - 1, "wgd3d9", NULL, NULL, entry, target, 0, 0, &code, &errors);
    wg_check(SUCCEEDED(hr) && code, what, "hr=0x%08lx %s", (unsigned long)hr, errors ? (const char*)ID3D10Blob_GetBufferPointer(errors) : "");
    if (errors) ID3D10Blob_Release(errors);
    return SUCCEEDED(hr) ? code : NULL;
}
static int shader_setup(void) {
    HMODULE compiler = LoadLibraryA("d3dcompiler_47.dll"); compile_fn fn = compiler ? (compile_fn)(void*)GetProcAddress(compiler, "D3DCompile") : NULL;
    if (!wg_check(fn != NULL, "shader: d3dcompiler_47.dll D3DCompile is available", "error=%lu", GetLastError())) return 0;
    ID3DBlob *vs = compile(fn, "vs", "vs_2_0"), *ps = compile(fn, "ps", "ps_2_0"); int ok = 0;
    if (vs && ps) {
        ok = hr_check(IDirect3DDevice9_CreateVertexShader(device, ID3D10Blob_GetBufferPointer(vs), &vertex_shader), "shader: CreateVertexShader") &&
             hr_check(IDirect3DDevice9_CreatePixelShader(device, ID3D10Blob_GetBufferPointer(ps), &pixel_shader), "shader: CreatePixelShader");
    }
    if (vs) ID3D10Blob_Release(vs);
    if (ps) ID3D10Blob_Release(ps);
    static const D3DVERTEXELEMENT9 elements[] = {
        {0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0}, {0, 12, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0},
        {0, 28, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0}, D3DDECL_END()};
    if (ok) ok = hr_check(IDirect3DDevice9_CreateVertexDeclaration(device, elements, &declaration), "shader: CreateVertexDeclaration");
    for (int i = 0; i < WG_QUADS; i++) for (int k = 0; k < 4; k++) {
        const struct wg_quad* q = &wg_quads[i]; float u = (float)(k & 1), v = (float)(k >> 1);
        shader_vertices[i * 4 + k] = (struct shader_vertex){u ? q->x1 : q->x0, v ? q->y1 : q->y0, q->z, q->r, q->g, q->b, q->a, u, v, (float)q->kind};
    }
    return ok;
}
static void shader_draw(void) {
    clear_scene(); if (FAILED(IDirect3DDevice9_BeginScene(device))) return;
    common_states();
    static const float light[4] = {0, WG_LIGHT_SIN, WG_LIGHT_COS, 0};
    IDirect3DDevice9_SetVertexDeclaration(device, declaration); IDirect3DDevice9_SetVertexShader(device, vertex_shader); IDirect3DDevice9_SetPixelShader(device, pixel_shader);
    IDirect3DDevice9_SetVertexShaderConstantF(device, 0, light, 1); IDirect3DDevice9_SetTexture(device, 0, (IDirect3DBaseTexture9*)scene_texture);
    for (int i = 0; i < WG_QUADS; i++) {
        if (wg_quads[i].kind == WG_BLEND) IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHABLENDENABLE, TRUE);
        IDirect3DDevice9_DrawPrimitiveUP(device, D3DPT_TRIANGLESTRIP, 2, &shader_vertices[i * 4], sizeof(struct shader_vertex));
        IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHABLENDENABLE, FALSE);
    }
    IDirect3DDevice9_SetVertexShader(device, NULL); IDirect3DDevice9_SetPixelShader(device, NULL); IDirect3DDevice9_SetTexture(device, 0, NULL);
    IDirect3DDevice9_EndScene(device);
}
static int shader_frame(void* unused) { (void)unused; shader_draw(); return SUCCEEDED(IDirect3DDevice9_Present(device, NULL, NULL, NULL, NULL)); }

/* ---- stage rtt: the scene into a texture, the texture over the back buffer ---- */
static IDirect3DTexture9* target_texture; static IDirect3DSurface9* target_depth;
static int rtt_setup(void) {
    return hr_check(IDirect3DDevice9_CreateTexture(device, (UINT)client_w, (UINT)client_h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, &target_texture, NULL),
                    "rtt: CreateTexture (render target)") &&
           hr_check(IDirect3DDevice9_CreateDepthStencilSurface(device, (UINT)client_w, (UINT)client_h, pp.AutoDepthStencilFormat, D3DMULTISAMPLE_NONE, 0, TRUE, &target_depth, NULL),
                    "rtt: CreateDepthStencilSurface");
}
static void rtt_draw(void) {
    IDirect3DSurface9 *back = NULL, *depth = NULL, *target = NULL;
    IDirect3DDevice9_GetRenderTarget(device, 0, &back); IDirect3DDevice9_GetDepthStencilSurface(device, &depth);
    IDirect3DTexture9_GetSurfaceLevel(target_texture, 0, &target);
    IDirect3DDevice9_SetRenderTarget(device, 0, target); IDirect3DDevice9_SetDepthStencilSurface(device, target_depth);
    ff_draw();
    IDirect3DDevice9_SetRenderTarget(device, 0, back); IDirect3DDevice9_SetDepthStencilSurface(device, depth);
    IDirect3DDevice9_Clear(device, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, D3DCOLOR_XRGB(255, 0, 255), 1.0f, 0);   /* magenta: a draw that did nothing shows */
    if (SUCCEEDED(IDirect3DDevice9_BeginScene(device))) {
        common_states();
        /* pre-transformed vertices: texel centres on pixel centres (the -0.5 of Direct3D 9) */
        struct { float x, y, z, rhw, u, v; } v[4] = {{-0.5f, -0.5f, 0.5f, 1, 0, 0}, {client_w - 0.5f, -0.5f, 0.5f, 1, 1, 0},
                                                      {-0.5f, client_h - 0.5f, 0.5f, 1, 0, 1}, {client_w - 0.5f, client_h - 0.5f, 0.5f, 1, 1, 1}};
        IDirect3DDevice9_SetFVF(device, D3DFVF_XYZRHW | D3DFVF_TEX1); IDirect3DDevice9_SetTexture(device, 0, (IDirect3DBaseTexture9*)target_texture);
        IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1); IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        IDirect3DDevice9_DrawPrimitiveUP(device, D3DPT_TRIANGLESTRIP, 2, v, sizeof(v[0]));
        IDirect3DDevice9_SetTexture(device, 0, NULL); IDirect3DDevice9_EndScene(device);
    }
    if (target) IDirect3DSurface9_Release(target);
    if (back) IDirect3DSurface9_Release(back);
    if (depth) IDirect3DSurface9_Release(depth);
}
static int rtt_frame(void* unused) { (void)unused; rtt_draw(); return SUCCEEDED(IDirect3DDevice9_Present(device, NULL, NULL, NULL, NULL)); }

/* ---- benchmarks (fixed function) ---- */
static void counter_draw(unsigned frame) {
    for (int i = -1; i <= WG_COUNTER_BITS; i++) {
        int on = i < 0 ? 1 : i == WG_COUNTER_BITS ? 0 : (frame >> i) & 1;
        D3DRECT r = {(i + 1) * WG_COUNTER_CELL, 0, (i + 2) * WG_COUNTER_CELL, WG_COUNTER_CELL};
        IDirect3DDevice9_Clear(device, 1, &r, D3DCLEAR_TARGET, on ? 0xFFFFFFFF : 0xFF000000, 1.0f, 0);
    }
}
static int bench(const char* scene) {
    static struct wg_vertex cube[24]; static unsigned short index[36]; wg_cube(cube, index);
    static const struct wg_vertex full[4] = {{-1, -1, 0.5f, 0, 0, -1, 0, 0}, {1, -1, 0.5f, 0, 0, -1, 4, 0}, {1, 1, 0.5f, 0, 0, -1, 4, 3}, {-1, 1, 0.5f, 0, 0, -1, 0, 3}};
    static const unsigned short full_index[6] = {0, 1, 2, 0, 2, 3};
    int tri = !strcmp(scene, "tri"); IDirect3DTexture9* texture = NULL; IDirect3DVertexBuffer9* vb = NULL; IDirect3DIndexBuffer9* ib = NULL; void* data;
    static unsigned char level[WG_BENCH_TEXTURE * WG_BENCH_TEXTURE * 4], next[WG_BENCH_TEXTURE * WG_BENCH_TEXTURE];
    if (!hr_check(IDirect3DDevice9_CreateTexture(device, WG_BENCH_TEXTURE, WG_BENCH_TEXTURE, 0, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &texture, NULL), "bench: CreateTexture")) return 0;
    wg_bench_texture(level); int size = WG_BENCH_TEXTURE;
    for (UINT l = 0; size >= 1; l++) {
        D3DLOCKED_RECT lock; if (FAILED(IDirect3DTexture9_LockRect(texture, l, &lock, NULL, 0))) break;
        for (int y = 0; y < size; y++) for (int x = 0; x < size; x++) {
            const unsigned char* s = level + (y * size + x) * 4; unsigned char* d = (unsigned char*)lock.pBits + y * lock.Pitch + x * 4; d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = s[3]; }
        IDirect3DTexture9_UnlockRect(texture, l);
        if (size == 1) break;
        size = wg_mip_next(level, size, next); memcpy(level, next, (size_t)size * size * 4);
    }
    UINT vertex_bytes = tri ? sizeof(cube) : sizeof(full), index_bytes = tri ? sizeof(index) : sizeof(full_index);
    if (!hr_check(IDirect3DDevice9_CreateVertexBuffer(device, vertex_bytes, D3DUSAGE_WRITEONLY, D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_TEX1, D3DPOOL_MANAGED, &vb, NULL), "bench: CreateVertexBuffer")) return 0;
    IDirect3DVertexBuffer9_Lock(vb, 0, 0, &data, 0); memcpy(data, tri ? (const void*)cube : (const void*)full, vertex_bytes); IDirect3DVertexBuffer9_Unlock(vb);
    if (!hr_check(IDirect3DDevice9_CreateIndexBuffer(device, index_bytes, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &ib, NULL), "bench: CreateIndexBuffer")) return 0;
    IDirect3DIndexBuffer9_Lock(ib, 0, 0, &data, 0); memcpy(data, tri ? (const void*)index : (const void*)full_index, index_bytes); IDirect3DIndexBuffer9_Unlock(ib);
    D3DLIGHT9 light = {.Type = D3DLIGHT_DIRECTIONAL, .Diffuse = {0.75f, 0.75f, 0.75f, 1}, .Ambient = {0.25f, 0.25f, 0.25f, 1},
                       .Direction = {-WG_BENCH_LIGHT_X, -WG_BENCH_LIGHT_Y, -WG_BENCH_LIGHT_Z}};
    wg_ready(window, "bench");
    double start = wg_now(), measure_from = start + 1.0, end = measure_from + wg_args.seconds, now; int frames = 0, failed = 0; unsigned shown = 0;
    while ((now = wg_now()) < end && !wg_quit_requested("bench")) {
        double t = now - start;
        IDirect3DDevice9_Clear(device, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, D3DCOLOR_COLORVALUE(0.05f, 0.07f, 0.12f, 1), 1.0f, 0);
        if (FAILED(IDirect3DDevice9_BeginScene(device))) { failed++; break; }
        common_states();
        IDirect3DDevice9_SetTransform(device, D3DTS_VIEW, &identity); IDirect3DDevice9_SetTransform(device, D3DTS_PROJECTION, &identity);
        IDirect3DDevice9_SetFVF(device, D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_TEX1); IDirect3DDevice9_SetStreamSource(device, 0, vb, 0, sizeof(struct wg_vertex)); IDirect3DDevice9_SetIndices(device, ib);
        IDirect3DDevice9_SetTexture(device, 0, (IDirect3DBaseTexture9*)texture);
        IDirect3DDevice9_SetSamplerState(device, 0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR); IDirect3DDevice9_SetSamplerState(device, 0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
        IDirect3DDevice9_SetSamplerState(device, 0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
        IDirect3DDevice9_SetSamplerState(device, 0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP); IDirect3DDevice9_SetSamplerState(device, 0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
        IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_COLOROP, D3DTOP_MODULATE); IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
        if (tri) {
            IDirect3DDevice9_SetRenderState(device, D3DRS_LIGHTING, TRUE); IDirect3DDevice9_SetRenderState(device, D3DRS_NORMALIZENORMALS, TRUE);
            IDirect3DDevice9_SetLight(device, 0, &light); IDirect3DDevice9_LightEnable(device, 0, TRUE);
            IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_COLORARG2, D3DTA_DIFFUSE); IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
            for (int i = 0; i < WG_BENCH_OBJECTS; i++) {
                D3DMATRIX world; float alpha; wg_bench_world(i, t, (float*)&world, &alpha);
                D3DMATERIAL9 material = {.Diffuse = {1, 1, 1, alpha}, .Ambient = {1, 1, 1, 1}};
                IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHABLENDENABLE, alpha < 1); IDirect3DDevice9_SetMaterial(device, &material);
                IDirect3DDevice9_SetTransform(device, D3DTS_WORLD, &world);
                if (FAILED(IDirect3DDevice9_DrawIndexedPrimitive(device, D3DPT_TRIANGLELIST, 0, 0, 24, 0, 12))) failed++;
            }
        } else {
            IDirect3DDevice9_SetRenderState(device, D3DRS_ZENABLE, D3DZB_FALSE); IDirect3DDevice9_SetRenderState(device, D3DRS_ALPHABLENDENABLE, TRUE);
            IDirect3DDevice9_SetTransform(device, D3DTS_WORLD, &identity);
            IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_COLORARG2, D3DTA_TFACTOR); IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_ALPHAARG2, D3DTA_TFACTOR);
            IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_COUNT2);
            for (int k = 0; k < WG_BENCH_FILL_LAYERS; k++) {
                float r, g, b, shift; wg_bench_layer(k, t, &r, &g, &b, &shift);
                D3DMATRIX texture_matrix = identity; texture_matrix.m[2][0] = shift; texture_matrix.m[2][1] = shift * 0.5f;
                IDirect3DDevice9_SetTransform(device, D3DTS_TEXTURE0, &texture_matrix);
                IDirect3DDevice9_SetRenderState(device, D3DRS_TEXTUREFACTOR, D3DCOLOR_COLORVALUE(r, g, b, 0.3f));
                if (FAILED(IDirect3DDevice9_DrawIndexedPrimitive(device, D3DPT_TRIANGLELIST, 0, 0, 4, 0, 2))) failed++;
            }
            IDirect3DDevice9_SetTextureStageState(device, 0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
        }
        IDirect3DDevice9_EndScene(device);
        counter_draw(shown++);
        if (FAILED(IDirect3DDevice9_Present(device, NULL, NULL, NULL, NULL))) { failed++; break; }
        wg_pump();
        if (now >= measure_from) frames++;
    }
    double seconds = wg_now() - measure_from; D3DADAPTER_IDENTIFIER9 id; memset(&id, 0, sizeof(id)); IDirect3D9_GetAdapterIdentifier(d3d, D3DADAPTER_DEFAULT, 0, &id);
    char extra[300]; snprintf(extra, sizeof(extra), "api=d3d9 mode=ff renderer=\"%s\" failed=%d", id.Description, failed);
    wg_bench_report(scene, client_w, client_h, wg_args.vsync, (struct wg_bench_result){frames, seconds}, extra);
    wg_check(!failed && frames > 0, "benchmark ran without a failed call", "frames=%d failed=%d", frames, failed);
    IDirect3DTexture9_Release(texture); IDirect3DVertexBuffer9_Release(vb); IDirect3DIndexBuffer9_Release(ib);
    return 1;
}

static int create_device(void) {
    memset(&pp, 0, sizeof(pp));
    pp.Windowed = !wg_args.fullscreen; pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.hDeviceWindow = window;
    pp.BackBufferWidth = (UINT)client_w; pp.BackBufferHeight = (UINT)client_h; pp.BackBufferFormat = D3DFMT_X8R8G8B8; pp.BackBufferCount = 1;
    pp.EnableAutoDepthStencil = TRUE; pp.AutoDepthStencilFormat = D3DFMT_D24S8;
    pp.PresentationInterval = wg_args.bench && !wg_args.vsync ? D3DPRESENT_INTERVAL_IMMEDIATE : D3DPRESENT_INTERVAL_ONE;
    static const struct { DWORD behaviour; const char* name; } tries[] = {{D3DCREATE_HARDWARE_VERTEXPROCESSING, "hardware"}, {D3DCREATE_SOFTWARE_VERTEXPROCESSING, "software"}};
    HRESULT hr = E_FAIL;
    for (int i = 0; i < 2 && FAILED(hr); i++) {
        hr = IDirect3D9_CreateDevice(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, tries[i].behaviour, &pp, &device);
        if (FAILED(hr) && pp.AutoDepthStencilFormat == D3DFMT_D24S8) { pp.AutoDepthStencilFormat = D3DFMT_D16; hr = IDirect3D9_CreateDevice(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, tries[i].behaviour, &pp, &device); }
        if (SUCCEEDED(hr)) wg_say("INFO vertex-processing=%s depth-format=%d back-buffer=%ux%u windowed=%d", tries[i].name, (int)pp.AutoDepthStencilFormat, pp.BackBufferWidth, pp.BackBufferHeight, pp.Windowed);
    }
    return wg_check(SUCCEEDED(hr), wg_args.fullscreen ? "CreateDevice (HAL, exclusive fullscreen)" : "CreateDevice (HAL, windowed)", "hr=0x%08lx", (unsigned long)hr);
}

/* Exclusive fullscreen and the focus, as every Direct3D 9 game handles Alt+Tab. */
static void focus_cycle(int desktop_w, int desktop_h) {
    HRESULT state = D3D_OK; double end = wg_now() + 30; DEVMODEW dm;
    LONG lost = wg_deactivations, back = wg_activations;
    wg_say("WAITFOCUS lose");
    for (;;) {   /* the messages first: a Present that waited while the window was hidden is followed by the news about the focus */
        wg_pump();
        if ((state = IDirect3DDevice9_TestCooperativeLevel(device)) != D3D_OK || wg_deactivations != lost || wg_now() >= end) break;
        IDirect3DDevice9_Present(device, NULL, NULL, NULL, NULL); Sleep(20);
    }
    for (int i = 0; i < 50 && state == D3D_OK && wg_deactivations != lost; i++) { wg_pump(); Sleep(20); state = IDirect3DDevice9_TestCooperativeLevel(device); }   /* told about the focus: a second for the device to follow */
    if (state == D3D_OK && wg_deactivations != lost) {
        /* The renderer keeps the device without the focus (DXVK's default; Windows and Wine's Direct3D lose it). A game
         * then goes on drawing: Present may wait for as long as the window is hidden, and returns once it is shown. */
        wg_say("INFO refocus: the device stays operational without the focus (a renderer like DXVK)");
        wg_say("WAITFOCUS gain"); end = wg_now() + 120;
        while (wg_now() < end && wg_activations == back) { wg_pump(); IDirect3DDevice9_Present(device, NULL, NULL, NULL, NULL); Sleep(20); }
        if (!wg_check(wg_activations != back, "refocus: the program goes on once it is in front again (Present returned, WM_ACTIVATEAPP 1)", NULL)) return;
        for (int i = 0; i < 25; i++) { wg_pump(); Sleep(20); }
        wg_check(IDirect3DDevice9_TestCooperativeLevel(device) == D3D_OK, "refocus: the device is still operational in front again", NULL);
        memset(&dm, 0, sizeof(dm)); dm.dmSize = sizeof(dm); EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm);
        wg_check((int)dm.dmPelsWidth == client_w && (int)dm.dmPelsHeight == client_h && !IsIconic(window), "refocus: the fullscreen mode is set and the window is back",
                 "mode=%lux%lu wanted=%dx%d minimized=%d", dm.dmPelsWidth, dm.dmPelsHeight, client_w, client_h, IsIconic(window) != 0);
        ff_draw(); read_and_verify("refocus"); present("refocus"); wg_hold(window, "refocus", ff_frame, NULL);
        return;
    }
    if (!wg_check(state == D3DERR_DEVICELOST, "refocus: the device is lost while another application has the focus (D3DERR_DEVICELOST)", "state=0x%08lx", (unsigned long)state)) return;
    for (int i = 0; i < 25; i++) { wg_pump(); Sleep(20); }
    memset(&dm, 0, sizeof(dm)); dm.dmSize = sizeof(dm); EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm);
    wg_check((int)dm.dmPelsWidth == desktop_w && (int)dm.dmPelsHeight == desktop_h, "refocus: the desktop's display mode is back while the program is in the background",
             "mode=%lux%lu desktop=%dx%d minimized=%d", dm.dmPelsWidth, dm.dmPelsHeight, desktop_w, desktop_h, IsIconic(window) != 0);
    wg_check(IsIconic(window), "refocus: Direct3D minimized the fullscreen window", NULL);
    wg_say("WAITFOCUS gain"); end = wg_now() + 60;
    while (wg_now() < end && (state = IDirect3DDevice9_TestCooperativeLevel(device)) != D3DERR_DEVICENOTRESET) { wg_pump(); Sleep(20); }
    if (!wg_check(state == D3DERR_DEVICENOTRESET, "refocus: in front again the device asks for a Reset (D3DERR_DEVICENOTRESET)", "state=0x%08lx", (unsigned long)state)) return;
    if (target_texture) { IDirect3DTexture9_Release(target_texture); target_texture = NULL; }   /* the default pool goes before a Reset */
    if (target_depth) { IDirect3DSurface9_Release(target_depth); target_depth = NULL; }
    if (!hr_check(IDirect3DDevice9_Reset(device, &pp), "refocus: Reset")) return;
    for (int i = 0; i < 10; i++) { wg_pump(); Sleep(20); }
    memset(&dm, 0, sizeof(dm)); dm.dmSize = sizeof(dm); EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm);
    wg_check((int)dm.dmPelsWidth == client_w && (int)dm.dmPelsHeight == client_h && !IsIconic(window), "refocus: the fullscreen mode is set again and the window is back",
             "mode=%lux%lu wanted=%dx%d minimized=%d", dm.dmPelsWidth, dm.dmPelsHeight, client_w, client_h, IsIconic(window) != 0);
    ff_draw(); read_and_verify("refocus"); present("refocus"); wg_hold(window, "refocus", ff_frame, NULL);
}

int main(int argc, char** argv) {
    wg_parse(argc, argv, "d3d9");
    HMODULE library = LoadLibraryA("d3d9.dll");
    IDirect3D9* (WINAPI *create)(UINT) = library ? (IDirect3D9* (WINAPI*)(UINT))(void*)GetProcAddress(library, "Direct3DCreate9") : NULL;
    if (!wg_check(create != NULL, "d3d9.dll loads", "error=%lu", GetLastError())) return wg_summary();
    d3d = create(D3D_SDK_VERSION);
    if (!wg_check(d3d != NULL, "Direct3DCreate9", NULL)) return wg_summary();
    D3DADAPTER_IDENTIFIER9 id; memset(&id, 0, sizeof(id)); D3DCAPS9 caps; memset(&caps, 0, sizeof(caps)); D3DDISPLAYMODE mode = {0};
    IDirect3D9_GetAdapterIdentifier(d3d, D3DADAPTER_DEFAULT, 0, &id); IDirect3D9_GetDeviceCaps(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, &caps);
    IDirect3D9_GetAdapterDisplayMode(d3d, D3DADAPTER_DEFAULT, &mode);
    wg_say("INFO adapter=\"%s\" driver=\"%s\" vendor=0x%04lx device=0x%04lx", id.Description, id.Driver, id.VendorId, id.DeviceId);
    wg_say("INFO vs=%lu.%lu ps=%lu.%lu max-texture=%lux%lu display-mode=%ux%u@%u format=%d modes-x8r8g8b8=%u", (caps.VertexShaderVersion >> 8) & 255, caps.VertexShaderVersion & 255,
           (caps.PixelShaderVersion >> 8) & 255, caps.PixelShaderVersion & 255, caps.MaxTextureWidth, caps.MaxTextureHeight, mode.Width, mode.Height, mode.RefreshRate, (int)mode.Format,
           IDirect3D9_GetAdapterModeCount(d3d, D3DADAPTER_DEFAULT, D3DFMT_X8R8G8B8));
    window = wg_window(wg_args.width, wg_args.height, wg_args.fullscreen); if (!window) return wg_summary();
    RECT client; GetClientRect(window, &client); client_w = wg_args.fullscreen ? wg_args.width : client.right; client_h = wg_args.fullscreen ? wg_args.height : client.bottom;
    if (!create_device()) return wg_summary();
    if (wg_args.bench) { bench(wg_args.bench); IDirect3DDevice9_Release(device); IDirect3D9_Release(d3d); return wg_summary(); }
    if (!scene_resources()) return wg_summary();
    wg_check((caps.VertexShaderVersion & 0xFFFF) >= 0x0200 && (caps.PixelShaderVersion & 0xFFFF) >= 0x0200, "the device offers shader model 2 or higher", NULL);

    ff_draw(); read_and_verify("ff"); present("ff"); wg_hold(window, wg_args.fullscreen ? "fullscreen" : "ff", ff_frame, NULL);
    if (shader_setup()) { shader_draw(); read_and_verify("shader"); present("shader"); wg_hold(window, "shader", shader_frame, NULL); }
    if (rtt_setup()) { rtt_draw(); read_and_verify("rtt"); present("rtt"); wg_hold(window, "rtt", rtt_frame, NULL); }
    wg_check(IDirect3DDevice9_TestCooperativeLevel(device) == D3D_OK, "TestCooperativeLevel: the device is operational", NULL);

    if (wg_args.fullscreen && wg_args.hold_ms > 0) focus_cycle((int)mode.Width, (int)mode.Height);
    if (!wg_args.fullscreen) {   /* resized: release the default-pool resources, Reset with the new back buffer size */
        RECT r = {0, 0, 800, 600}; AdjustWindowRect(&r, (DWORD)GetWindowLongW(window, GWL_STYLE), FALSE);
        SetWindowPos(window, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
        for (int i = 0; i < 10; i++) { wg_pump(); Sleep(20); }
        GetClientRect(window, &client); client_w = client.right; client_h = client.bottom;
        wg_check(client_w == 800 && client_h == 600, "resized: the client area is 800x600", "got=%dx%d", client_w, client_h);
        if (target_texture) { IDirect3DTexture9_Release(target_texture); target_texture = NULL; }
        if (target_depth) { IDirect3DSurface9_Release(target_depth); target_depth = NULL; }
        pp.BackBufferWidth = (UINT)client_w; pp.BackBufferHeight = (UINT)client_h;
        if (hr_check(IDirect3DDevice9_Reset(device, &pp), "resized: Reset with an 800x600 back buffer")) {
            ff_draw(); read_and_verify("resized"); present("resized"); wg_hold(window, "resized", ff_frame, NULL);
        }
    }
    if (declaration) IDirect3DVertexDeclaration9_Release(declaration);
    if (vertex_shader) IDirect3DVertexShader9_Release(vertex_shader);
    if (pixel_shader) IDirect3DPixelShader9_Release(pixel_shader);
    if (target_texture) IDirect3DTexture9_Release(target_texture);
    if (target_depth) IDirect3DSurface9_Release(target_depth);
    IDirect3DTexture9_Release(scene_texture); IDirect3DVertexBuffer9_Release(scene_vb); IDirect3DIndexBuffer9_Release(scene_ib);
    ULONG left = IDirect3DDevice9_Release(device); wg_check(left == 0, "the device is released (no leaked reference)", "references=%lu", left);
    IDirect3D9_Release(d3d); DestroyWindow(window);
    return wg_summary();
}
