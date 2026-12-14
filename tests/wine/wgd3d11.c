/* NexusOS games round: Direct3D 11 (and 10) test program (see wgcommon.h for the scene, the command line and the output).
 *
 *   wgd3d11.exe [--hold S --quit-file P] [--size WxH] [--mode d3d10] [--fullscreen] [--bench tri|fill --seconds N --vsync 0|1]
 *
 * d3d11.dll / d3d10.dll and d3dcompiler_47.dll are loaded at run time. Stages:
 *   d3d11    D3D11CreateDeviceAndSwapChain (hardware driver), vs_4_0 / ps_4_0 from HLSL (D3DCompile), a vertex buffer, a
 *            constant buffer, a texture + sampler, depth and blend states; the back buffer is copied to a staging
 *            texture, mapped and checked; Present
 *   resized  the window grown to 800x600, IDXGISwapChain::ResizeBuffers
 * --mode d3d10: D3D10CreateDeviceAndSwapChain, one cleared frame read back through a staging texture (stage d3d10).
 * --fullscreen: what a Direct3D 10/11 game does to go fullscreen in the mode --size: ResizeTarget, SetFullscreenState(TRUE),
 *   ResizeBuffers (stage fullscreen); then Alt+Enter, which DXGI handles itself: a window in the desktop's mode (stage
 *   toggled), and Alt+Enter again (stage again). A DXGI that leaves Alt+Enter to the program (DXVK's) is accepted
 *   too: the program then toggles with SetFullscreenState when it gets the key, as games do.
 *   Changes the display mode: not for the Windows host of the tests. */
#define COBJMACROS
#define INITGUID
#include "wgcommon.h"
#include <initguid.h>
#include <d3d11.h>
#include <d3d10.h>
#include <d3dcommon.h>

typedef HRESULT (WINAPI *compile_fn)(const void*, SIZE_T, const char*, const void*, void*, const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
static HWND window; static int client_w, client_h;
static ID3D11Device* device; static ID3D11DeviceContext* context; static IDXGISwapChain* swapchain;
static ID3D11RenderTargetView* target_view; static ID3D11DepthStencilView* depth_view; static ID3D11Texture2D *back_buffer, *depth_buffer;
static compile_fn d3d_compile;

static int hr_check(HRESULT hr, const char* what) { return wg_check(SUCCEEDED(hr), what, FAILED(hr) ? "hr=0x%08lx" : NULL, (unsigned long)hr); }
static ID3DBlob* compile(const char* source, const char* entry, const char* target) {
    ID3DBlob *code = NULL, *errors = NULL; char what[96]; snprintf(what, sizeof(what), "D3DCompile %s", target);
    HRESULT hr = d3d_compile(source, strlen(source), "wgd3d11", NULL, NULL, entry, target, 0, 0, &code, &errors);
    wg_check(SUCCEEDED(hr) && code, what, "hr=0x%08lx %s", (unsigned long)hr, errors ? (const char*)ID3D10Blob_GetBufferPointer(errors) : "");
    if (errors) ID3D10Blob_Release(errors);
    return SUCCEEDED(hr) ? code : NULL;
}
static int views_create(void) {
    HRESULT hr = IDXGISwapChain_GetBuffer(swapchain, 0, &IID_ID3D11Texture2D, (void**)&back_buffer);
    if (!hr_check(hr, "swap chain GetBuffer")) return 0;
    if (!hr_check(ID3D11Device_CreateRenderTargetView(device, (ID3D11Resource*)back_buffer, NULL, &target_view), "CreateRenderTargetView")) return 0;
    D3D11_TEXTURE2D_DESC desc = {.Width = (UINT)client_w, .Height = (UINT)client_h, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_D24_UNORM_S8_UINT,
                                 .SampleDesc = {1, 0}, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_DEPTH_STENCIL};
    if (!hr_check(ID3D11Device_CreateTexture2D(device, &desc, NULL, &depth_buffer), "CreateTexture2D (depth)")) return 0;
    return hr_check(ID3D11Device_CreateDepthStencilView(device, (ID3D11Resource*)depth_buffer, NULL, &depth_view), "CreateDepthStencilView");
}
static void views_release(void) {
    ID3D11DeviceContext_OMSetRenderTargets(context, 0, NULL, NULL);
    if (target_view) { ID3D11RenderTargetView_Release(target_view); target_view = NULL; }
    if (depth_view) { ID3D11DepthStencilView_Release(depth_view); depth_view = NULL; }
    if (back_buffer) { ID3D11Texture2D_Release(back_buffer); back_buffer = NULL; }
    if (depth_buffer) { ID3D11Texture2D_Release(depth_buffer); depth_buffer = NULL; }
}
static void bind_targets(void) {
    D3D11_VIEWPORT viewport = {0, 0, (float)client_w, (float)client_h, 0, 1};
    ID3D11DeviceContext_OMSetRenderTargets(context, 1, &target_view, depth_view); ID3D11DeviceContext_RSSetViewports(context, 1, &viewport);
}

/* ---- the scene ---- */
static const char scene_source[] =
    "cbuffer scene : register(b0) { float4 light; };\n"
    "Texture2D tex : register(t0); SamplerState samp : register(s0);\n"
    "struct VSIN { float3 pos : POSITION; float4 color : COLOR0; float3 uvk : TEXCOORD0; };\n"
    "struct VSOUT { float4 pos : SV_POSITION; float4 color : COLOR0; float3 uvk : TEXCOORD0; };\n"
    "VSOUT vs(VSIN i) {\n"
    "  VSOUT o; o.pos = float4(i.pos.x * 2 - 1, 1 - i.pos.y * 2, i.pos.z, 1);\n"
    "  float d = max(dot(float3(0, 0, 1), light.xyz), 0);\n"
    "  o.color = (i.uvk.z > 1.5 && i.uvk.z < 2.5) ? float4(i.color.rgb * d, i.color.a) : i.color;\n"
    "  o.uvk = i.uvk; return o;\n"
    "}\n"
    "float4 ps(VSOUT i) : SV_TARGET { return (i.uvk.z > 0.5 && i.uvk.z < 1.5) ? tex.Sample(samp, i.uvk.xy) : i.color; }\n";
struct scene_vertex { float x, y, z, r, g, b, a, u, v, kind; };
static ID3D11VertexShader* scene_vs; static ID3D11PixelShader* scene_ps; static ID3D11InputLayout* scene_layout; static ID3D11Buffer *scene_vb, *scene_cb;
static ID3D11ShaderResourceView* scene_srv; static ID3D11SamplerState* point_sampler; static ID3D11BlendState *blend_on, *blend_off;
static ID3D11DepthStencilState* depth_less; static ID3D11RasterizerState* no_cull;
static int states_create(void) {
    D3D11_BLEND_DESC blend = {0}; blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    blend.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA; blend.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA; blend.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE; blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA; blend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    if (!hr_check(ID3D11Device_CreateBlendState(device, &blend, &blend_off), "CreateBlendState (off)")) return 0;
    blend.RenderTarget[0].BlendEnable = TRUE;
    if (!hr_check(ID3D11Device_CreateBlendState(device, &blend, &blend_on), "CreateBlendState (alpha)")) return 0;
    D3D11_DEPTH_STENCIL_DESC depth = {.DepthEnable = TRUE, .DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL, .DepthFunc = D3D11_COMPARISON_LESS};
    if (!hr_check(ID3D11Device_CreateDepthStencilState(device, &depth, &depth_less), "CreateDepthStencilState")) return 0;
    D3D11_RASTERIZER_DESC raster = {.FillMode = D3D11_FILL_SOLID, .CullMode = D3D11_CULL_NONE, .DepthClipEnable = TRUE};
    if (!hr_check(ID3D11Device_CreateRasterizerState(device, &raster, &no_cull), "CreateRasterizerState")) return 0;
    D3D11_SAMPLER_DESC sampler = {.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT, .AddressU = D3D11_TEXTURE_ADDRESS_CLAMP, .AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
                                  .AddressW = D3D11_TEXTURE_ADDRESS_CLAMP, .ComparisonFunc = D3D11_COMPARISON_NEVER, .MaxLOD = D3D11_FLOAT32_MAX};
    return hr_check(ID3D11Device_CreateSamplerState(device, &sampler, &point_sampler), "CreateSamplerState");
}
static int scene_setup(void) {
    ID3DBlob *vs = compile(scene_source, "vs", "vs_4_0"), *ps = compile(scene_source, "ps", "ps_4_0"); int ok = 0;
    static const D3D11_INPUT_ELEMENT_DESC elements[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 28, D3D11_INPUT_PER_VERTEX_DATA, 0}};
    if (vs && ps) {
        ok = hr_check(ID3D11Device_CreateVertexShader(device, ID3D10Blob_GetBufferPointer(vs), ID3D10Blob_GetBufferSize(vs), NULL, &scene_vs), "CreateVertexShader") &&
             hr_check(ID3D11Device_CreatePixelShader(device, ID3D10Blob_GetBufferPointer(ps), ID3D10Blob_GetBufferSize(ps), NULL, &scene_ps), "CreatePixelShader") &&
             hr_check(ID3D11Device_CreateInputLayout(device, elements, 3, ID3D10Blob_GetBufferPointer(vs), ID3D10Blob_GetBufferSize(vs), &scene_layout), "CreateInputLayout");
    }
    if (vs) ID3D10Blob_Release(vs);
    if (ps) ID3D10Blob_Release(ps);
    if (!ok) return 0;
    static struct scene_vertex vertices[WG_QUADS * 4];
    for (int i = 0; i < WG_QUADS; i++) for (int k = 0; k < 4; k++) {
        const struct wg_quad* q = &wg_quads[i]; float u = (float)(k & 1), v = (float)(k >> 1);
        vertices[i * 4 + k] = (struct scene_vertex){u ? q->x1 : q->x0, v ? q->y1 : q->y0, q->z, q->r, q->g, q->b, q->a, u, v, (float)q->kind};
    }
    D3D11_BUFFER_DESC vb = {.ByteWidth = sizeof(vertices), .Usage = D3D11_USAGE_IMMUTABLE, .BindFlags = D3D11_BIND_VERTEX_BUFFER}; D3D11_SUBRESOURCE_DATA vdata = {vertices, 0, 0};
    if (!hr_check(ID3D11Device_CreateBuffer(device, &vb, &vdata, &scene_vb), "CreateBuffer (vertices)")) return 0;
    static const float light[4] = {0, WG_LIGHT_SIN, WG_LIGHT_COS, 0};
    D3D11_BUFFER_DESC cb = {.ByteWidth = sizeof(light), .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_CONSTANT_BUFFER}; D3D11_SUBRESOURCE_DATA cdata = {light, 0, 0};
    if (!hr_check(ID3D11Device_CreateBuffer(device, &cb, &cdata, &scene_cb), "CreateBuffer (constants)")) return 0;
    D3D11_TEXTURE2D_DESC texture = {.Width = 2, .Height = 2, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0},
                                    .Usage = D3D11_USAGE_IMMUTABLE, .BindFlags = D3D11_BIND_SHADER_RESOURCE};
    D3D11_SUBRESOURCE_DATA tdata = {wg_texture_rgba, 8, 0}; ID3D11Texture2D* t = NULL;
    if (!hr_check(ID3D11Device_CreateTexture2D(device, &texture, &tdata, &t), "CreateTexture2D 2x2")) return 0;
    ok = hr_check(ID3D11Device_CreateShaderResourceView(device, (ID3D11Resource*)t, NULL, &scene_srv), "CreateShaderResourceView"); ID3D11Texture2D_Release(t);
    return ok;
}
static void scene_draw(void) {
    static const float clear[4] = {WG_CLEAR_R / 255.0f, WG_CLEAR_G / 255.0f, WG_CLEAR_B / 255.0f, 1}; UINT stride = sizeof(struct scene_vertex), offset = 0;
    bind_targets();
    ID3D11DeviceContext_ClearRenderTargetView(context, target_view, clear); ID3D11DeviceContext_ClearDepthStencilView(context, depth_view, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
    ID3D11DeviceContext_IASetInputLayout(context, scene_layout); ID3D11DeviceContext_IASetPrimitiveTopology(context, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D11DeviceContext_IASetVertexBuffers(context, 0, 1, &scene_vb, &stride, &offset);
    ID3D11DeviceContext_VSSetShader(context, scene_vs, NULL, 0); ID3D11DeviceContext_PSSetShader(context, scene_ps, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(context, 0, 1, &scene_cb); ID3D11DeviceContext_PSSetShaderResources(context, 0, 1, &scene_srv);
    ID3D11DeviceContext_PSSetSamplers(context, 0, 1, &point_sampler);
    ID3D11DeviceContext_OMSetDepthStencilState(context, depth_less, 0); ID3D11DeviceContext_RSSetState(context, no_cull);
    for (int i = 0; i < WG_QUADS; i++) {
        ID3D11DeviceContext_OMSetBlendState(context, wg_quads[i].kind == WG_BLEND ? blend_on : blend_off, NULL, 0xFFFFFFFF);
        ID3D11DeviceContext_Draw(context, 4, (UINT)i * 4);
    }
}
static int read_and_verify(const char* stage) {
    D3D11_TEXTURE2D_DESC desc; ID3D11Texture2D_GetDesc(back_buffer, &desc);
    desc.Usage = D3D11_USAGE_STAGING; desc.BindFlags = 0; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ; desc.MiscFlags = 0;
    ID3D11Texture2D* staging = NULL; char what[120]; int ok = 0; D3D11_MAPPED_SUBRESOURCE map;
    HRESULT hr = ID3D11Device_CreateTexture2D(device, &desc, NULL, &staging);
    if (SUCCEEDED(hr)) { ID3D11DeviceContext_CopyResource(context, (ID3D11Resource*)staging, (ID3D11Resource*)back_buffer); hr = ID3D11DeviceContext_Map(context, (ID3D11Resource*)staging, 0, D3D11_MAP_READ, 0, &map); }
    snprintf(what, sizeof(what), "%s: back buffer copied to a staging texture and mapped", stage);
    if (hr_check(hr, what)) { ok = wg_verify(stage, map.pData, (int)desc.Width, (int)desc.Height, (int)map.RowPitch, 0, 0); ID3D11DeviceContext_Unmap(context, (ID3D11Resource*)staging, 0); }
    if (staging) ID3D11Texture2D_Release(staging);
    return ok;
}
static int present(const char* stage) {
    HRESULT hr = IDXGISwapChain_Present(swapchain, 1, 0); char what[96]; snprintf(what, sizeof(what), "%s: Present", stage); return hr_check(hr, what);
}
static int scene_frame(void* unused) { (void)unused; scene_draw(); return SUCCEEDED(IDXGISwapChain_Present(swapchain, 1, 0)); }

/* ---- --fullscreen: DXGI ---- */
static int resize_to(int width, int height, const char* what) {
    views_release(); client_w = width; client_h = height;
    return hr_check(IDXGISwapChain_ResizeBuffers(swapchain, 0, (UINT)width, (UINT)height, DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH), what) && views_create();
}
static int fullscreen_state(void) { BOOL on = FALSE; IDXGISwapChain_GetFullscreenState(swapchain, &on, NULL); return on != FALSE; }
static int wait_state(int wanted, int ms) {
    double end = wg_now() + ms / 1000.0; while (fullscreen_state() != wanted && wg_now() < end) { wg_pump(); Sleep(10); } return fullscreen_state() == wanted;
}
/* Alt+Enter is expected. Windows' DXGI and Wine's toggle the state themselves; with a DXGI that does not (DXVK's) the
 * key reaches the window and nothing changes: half a second later the program toggles, like a game that handles the
 * key itself. */
static int wait_toggle(int wanted, int ms, const char* stage) {
    LONG keys = wg_alt_enters; double end = wg_now() + ms / 1000.0, seen = 0;
    while (fullscreen_state() != wanted && wg_now() < end) {
        wg_pump(); Sleep(10);
        if (!seen && wg_alt_enters != keys) seen = wg_now();
        if (seen && wg_now() - seen > 0.5 && fullscreen_state() != wanted) {
            wg_say("INFO %s: DXGI left Alt+Enter to the program (a DXGI like DXVK's); the program toggles", stage);
            hr_check(IDXGISwapChain_SetFullscreenState(swapchain, wanted ? TRUE : FALSE, NULL), wanted ? "again: SetFullscreenState(TRUE) by the program" : "toggled: SetFullscreenState(FALSE) by the program");
            break;
        }
    }
    return wait_state(wanted, 2000);
}
static void settle(void) { for (int i = 0; i < 15; i++) { wg_pump(); Sleep(20); } }
static void display_mode(int* width, int* height) {
    DEVMODEW mode; memset(&mode, 0, sizeof(mode)); mode.dmSize = sizeof(mode); EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &mode);
    *width = (int)mode.dmPelsWidth; *height = (int)mode.dmPelsHeight;
}
static void dxgi_fullscreen(void) {
    int width = wg_args.width, height = wg_args.height, native_w, native_h, w, h; display_mode(&native_w, &native_h);
    DXGI_MODE_DESC mode = {.Width = (UINT)width, .Height = (UINT)height, .Format = DXGI_FORMAT_R8G8B8A8_UNORM};
    hr_check(IDXGISwapChain_ResizeTarget(swapchain, &mode), "fullscreen: ResizeTarget");
    if (!hr_check(IDXGISwapChain_SetFullscreenState(swapchain, TRUE, NULL), "fullscreen: SetFullscreenState(TRUE)")) return;
    settle();
    wg_check(fullscreen_state(), "fullscreen: GetFullscreenState reports fullscreen", NULL);
    display_mode(&w, &h); wg_check(w == width && h == height, "fullscreen: the display mode is the swap chain's", "mode=%dx%d wanted=%dx%d", w, h, width, height);
    if (resize_to(width, height, "fullscreen: ResizeBuffers")) { scene_draw(); read_and_verify("fullscreen"); present("fullscreen"); wg_hold(window, "fullscreen", scene_frame, NULL); }
    if (wg_args.hold_ms > 0 && target_view) {
        wg_say("WAITKEY alt-enter n=1");
        if (wg_check(wait_toggle(0, 20000, "toggled"), "toggled: Alt+Enter leaves fullscreen (DXGI handles the key itself, or the program does)", NULL)) {
            settle(); RECT client; GetClientRect(window, &client);
            display_mode(&w, &h); wg_check(w == native_w && h == native_h, "toggled: the desktop's display mode is back", "mode=%dx%d desktop=%dx%d", w, h, native_w, native_h);
            if (resize_to(client.right, client.bottom, "toggled: ResizeBuffers")) { scene_draw(); read_and_verify("toggled"); present("toggled"); wg_hold(window, "toggled", scene_frame, NULL); }
            wg_say("WAITKEY alt-enter n=2");
            if (wg_check(wait_toggle(1, 20000, "again"), "again: Alt+Enter enters fullscreen", NULL)) {
                settle(); display_mode(&w, &h); GetClientRect(window, &client);
                wg_say("INFO again-mode=%dx%d again-client=%ldx%ld", w, h, client.right, client.bottom);
                if (resize_to(w, h, "again: ResizeBuffers")) { scene_draw(); read_and_verify("again"); present("again"); wg_hold(window, "again", scene_frame, NULL); }
            }
        }
    }
    hr_check(IDXGISwapChain_SetFullscreenState(swapchain, FALSE, NULL), "SetFullscreenState(FALSE) before the swap chain is released");
    settle(); display_mode(&w, &h); wg_check(w == native_w && h == native_h, "the desktop's display mode is back at the end", "mode=%dx%d desktop=%dx%d", w, h, native_w, native_h);
}

/* ---- benchmarks ---- */
static const char bench_source[] =
    "cbuffer object : register(b0) { row_major float4x4 world; float4 color; float4 light; float4 shift; };\n"
    "Texture2D tex : register(t0); SamplerState samp : register(s0);\n"
    "struct VSOUT { float4 pos : SV_POSITION; float4 color : COLOR0; float2 uv : TEXCOORD0; };\n"
    "VSOUT vs(float3 pos : POSITION, float3 normal : NORMAL, float2 uv : TEXCOORD0) {\n"
    "  VSOUT o; o.pos = mul(float4(pos, 1), world);\n"
    "  float3 n = normalize(mul(float4(normal, 0), world).xyz);\n"
    "  float d = light.w > 0.5 ? 0.25 + 0.75 * max(dot(n, light.xyz), 0) : 1;\n"
    "  o.color = float4(color.rgb * d, color.a); o.uv = uv + shift.xy; return o;\n"
    "}\n"
    "float4 ps(VSOUT i) : SV_TARGET { return tex.Sample(samp, i.uv) * i.color; }\n";
struct bench_constants { float world[16], color[4], light[4], shift[4]; };
static void counter_draw(unsigned frame) {   /* scissored... Direct3D 11 clears ignore the scissor: one-pixel-high views would need a draw; use ClearView-free rectangles */
    static ID3D11Texture2D* cell; D3D11_BOX box = {0, 0, 0, WG_COUNTER_CELL, WG_COUNTER_CELL, 1};
    if (!cell) {   /* a strip: white cell, black cell */
        static unsigned char pixels[WG_COUNTER_CELL * 2 * WG_COUNTER_CELL * 4];
        for (int y = 0; y < WG_COUNTER_CELL; y++) for (int x = 0; x < WG_COUNTER_CELL * 2; x++) { unsigned char* p = pixels + (y * WG_COUNTER_CELL * 2 + x) * 4; p[0] = p[1] = p[2] = x < WG_COUNTER_CELL ? 255 : 0; p[3] = 255; }
        D3D11_TEXTURE2D_DESC desc = {.Width = WG_COUNTER_CELL * 2, .Height = WG_COUNTER_CELL, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0},
                                     .Usage = D3D11_USAGE_DEFAULT}; D3D11_SUBRESOURCE_DATA data = {pixels, WG_COUNTER_CELL * 2 * 4, 0};
        if (FAILED(ID3D11Device_CreateTexture2D(device, &desc, &data, &cell))) return;
    }
    for (int i = -1; i <= WG_COUNTER_BITS; i++) {
        int on = i < 0 ? 1 : i == WG_COUNTER_BITS ? 0 : (frame >> i) & 1;
        box.left = on ? 0 : WG_COUNTER_CELL; box.right = box.left + WG_COUNTER_CELL;
        ID3D11DeviceContext_CopySubresourceRegion(context, (ID3D11Resource*)back_buffer, 0, (UINT)(i + 1) * WG_COUNTER_CELL, 0, 0, (ID3D11Resource*)cell, 0, &box);
    }
}
static int bench(const char* scene) {
    static struct wg_vertex cube[24]; static unsigned short index[36]; wg_cube(cube, index);
    static const struct wg_vertex full[4] = {{-1, -1, 0.5f, 0, 0, -1, 0, 0}, {1, -1, 0.5f, 0, 0, -1, 4, 0}, {1, 1, 0.5f, 0, 0, -1, 4, 3}, {-1, 1, 0.5f, 0, 0, -1, 0, 3}};
    static const unsigned short full_index[6] = {0, 1, 2, 0, 2, 3};
    int tri = !strcmp(scene, "tri"); ID3DBlob *vs = compile(bench_source, "vs", "vs_4_0"), *ps = compile(bench_source, "ps", "ps_4_0");
    ID3D11VertexShader* vshader = NULL; ID3D11PixelShader* pshader = NULL; ID3D11InputLayout* layout = NULL; ID3D11Buffer *vb = NULL, *ib = NULL, *cb = NULL;
    static const D3D11_INPUT_ELEMENT_DESC elements[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0}, {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0}};
    if (!vs || !ps) return 0;
    if (!hr_check(ID3D11Device_CreateVertexShader(device, ID3D10Blob_GetBufferPointer(vs), ID3D10Blob_GetBufferSize(vs), NULL, &vshader), "bench: CreateVertexShader") ||
        !hr_check(ID3D11Device_CreatePixelShader(device, ID3D10Blob_GetBufferPointer(ps), ID3D10Blob_GetBufferSize(ps), NULL, &pshader), "bench: CreatePixelShader") ||
        !hr_check(ID3D11Device_CreateInputLayout(device, elements, 3, ID3D10Blob_GetBufferPointer(vs), ID3D10Blob_GetBufferSize(vs), &layout), "bench: CreateInputLayout")) return 0;
    D3D11_BUFFER_DESC desc = {.ByteWidth = tri ? sizeof(cube) : sizeof(full), .Usage = D3D11_USAGE_IMMUTABLE, .BindFlags = D3D11_BIND_VERTEX_BUFFER};
    D3D11_SUBRESOURCE_DATA data = {tri ? (const void*)cube : (const void*)full, 0, 0};
    if (!hr_check(ID3D11Device_CreateBuffer(device, &desc, &data, &vb), "bench: vertex buffer")) return 0;
    desc.ByteWidth = tri ? sizeof(index) : sizeof(full_index); desc.BindFlags = D3D11_BIND_INDEX_BUFFER; data.pSysMem = tri ? (const void*)index : (const void*)full_index;
    if (!hr_check(ID3D11Device_CreateBuffer(device, &desc, &data, &ib), "bench: index buffer")) return 0;
    desc.ByteWidth = sizeof(struct bench_constants); desc.Usage = D3D11_USAGE_DEFAULT; desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (!hr_check(ID3D11Device_CreateBuffer(device, &desc, NULL, &cb), "bench: constant buffer")) return 0;
    /* 64x64 texture with its mip chain */
    static unsigned char levels[7][WG_BENCH_TEXTURE * WG_BENCH_TEXTURE * 4]; D3D11_SUBRESOURCE_DATA mips[7]; int size = WG_BENCH_TEXTURE, count = 0;
    wg_bench_texture(levels[0]);
    for (;;) { mips[count] = (D3D11_SUBRESOURCE_DATA){levels[count], (UINT)size * 4, 0}; count++; if (size == 1) break; size = wg_mip_next(levels[count - 1], size, levels[count]); }
    D3D11_TEXTURE2D_DESC tdesc = {.Width = WG_BENCH_TEXTURE, .Height = WG_BENCH_TEXTURE, .MipLevels = (UINT)count, .ArraySize = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0},
                                  .Usage = D3D11_USAGE_IMMUTABLE, .BindFlags = D3D11_BIND_SHADER_RESOURCE};
    ID3D11Texture2D* texture = NULL; ID3D11ShaderResourceView* srv = NULL; ID3D11SamplerState* sampler = NULL;
    if (!hr_check(ID3D11Device_CreateTexture2D(device, &tdesc, mips, &texture), "bench: texture") ||
        !hr_check(ID3D11Device_CreateShaderResourceView(device, (ID3D11Resource*)texture, NULL, &srv), "bench: shader resource view")) return 0;
    D3D11_SAMPLER_DESC sdesc = {.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR, .AddressU = D3D11_TEXTURE_ADDRESS_WRAP, .AddressV = D3D11_TEXTURE_ADDRESS_WRAP,
                                .AddressW = D3D11_TEXTURE_ADDRESS_WRAP, .ComparisonFunc = D3D11_COMPARISON_NEVER, .MaxLOD = D3D11_FLOAT32_MAX};
    if (!hr_check(ID3D11Device_CreateSamplerState(device, &sdesc, &sampler), "bench: sampler")) return 0;
    D3D11_DEPTH_STENCIL_DESC nodepth = {.DepthEnable = FALSE, .DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO, .DepthFunc = D3D11_COMPARISON_ALWAYS}; ID3D11DepthStencilState* depth_off = NULL;
    ID3D11Device_CreateDepthStencilState(device, &nodepth, &depth_off);
    static const float clear[4] = {0.05f, 0.07f, 0.12f, 1}, identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}; UINT stride = sizeof(struct wg_vertex), offset = 0;
    UINT sync = wg_args.vsync ? 1 : 0; HRESULT hr = S_OK;
    wg_ready(window, "bench");
    double start = wg_now(), measure_from = start + 1.0, end = measure_from + wg_args.seconds, now; int frames = 0; unsigned shown = 0;
    while ((now = wg_now()) < end && !wg_quit_requested("bench")) {
        double t = now - start; struct bench_constants c;
        bind_targets();
        ID3D11DeviceContext_ClearRenderTargetView(context, target_view, clear); ID3D11DeviceContext_ClearDepthStencilView(context, depth_view, D3D11_CLEAR_DEPTH, 1.0f, 0);
        ID3D11DeviceContext_IASetInputLayout(context, layout); ID3D11DeviceContext_IASetPrimitiveTopology(context, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11DeviceContext_IASetVertexBuffers(context, 0, 1, &vb, &stride, &offset); ID3D11DeviceContext_IASetIndexBuffer(context, ib, DXGI_FORMAT_R16_UINT, 0);
        ID3D11DeviceContext_VSSetShader(context, vshader, NULL, 0); ID3D11DeviceContext_PSSetShader(context, pshader, NULL, 0);
        ID3D11DeviceContext_VSSetConstantBuffers(context, 0, 1, &cb); ID3D11DeviceContext_PSSetShaderResources(context, 0, 1, &srv); ID3D11DeviceContext_PSSetSamplers(context, 0, 1, &sampler);
        ID3D11DeviceContext_RSSetState(context, no_cull);
        if (tri) {
            ID3D11DeviceContext_OMSetDepthStencilState(context, depth_less, 0);
            c.light[0] = WG_BENCH_LIGHT_X; c.light[1] = WG_BENCH_LIGHT_Y; c.light[2] = WG_BENCH_LIGHT_Z; c.light[3] = 1; memset(c.shift, 0, sizeof(c.shift));
            for (int i = 0; i < WG_BENCH_OBJECTS; i++) {
                float alpha; wg_bench_world(i, t, c.world, &alpha); c.color[0] = c.color[1] = c.color[2] = 1; c.color[3] = alpha;
                ID3D11DeviceContext_OMSetBlendState(context, alpha < 1 ? blend_on : blend_off, NULL, 0xFFFFFFFF);
                ID3D11DeviceContext_UpdateSubresource(context, (ID3D11Resource*)cb, 0, NULL, &c, 0, 0); ID3D11DeviceContext_DrawIndexed(context, 36, 0, 0);
            }
        } else {
            ID3D11DeviceContext_OMSetDepthStencilState(context, depth_off, 0); ID3D11DeviceContext_OMSetBlendState(context, blend_on, NULL, 0xFFFFFFFF);
            memcpy(c.world, identity, sizeof(identity)); memset(c.light, 0, sizeof(c.light));
            for (int k = 0; k < WG_BENCH_FILL_LAYERS; k++) {
                float shift; wg_bench_layer(k, t, &c.color[0], &c.color[1], &c.color[2], &shift); c.color[3] = 0.3f; c.shift[0] = shift; c.shift[1] = shift * 0.5f; c.shift[2] = c.shift[3] = 0;
                ID3D11DeviceContext_UpdateSubresource(context, (ID3D11Resource*)cb, 0, NULL, &c, 0, 0); ID3D11DeviceContext_DrawIndexed(context, 6, 0, 0);
            }
        }
        counter_draw(shown++);
        hr = IDXGISwapChain_Present(swapchain, sync, 0); if (FAILED(hr)) break;
        wg_pump();
        if (now >= measure_from) frames++;
    }
    ID3D11DeviceContext_Flush(context); double seconds = wg_now() - measure_from;
    IDXGIDevice* dxgi = NULL; IDXGIAdapter* adapter = NULL; DXGI_ADAPTER_DESC adesc; memset(&adesc, 0, sizeof(adesc)); char name[160] = "";
    if (SUCCEEDED(ID3D11Device_QueryInterface(device, &IID_IDXGIDevice, (void**)&dxgi)) && SUCCEEDED(IDXGIDevice_GetAdapter(dxgi, &adapter))) { IDXGIAdapter_GetDesc(adapter, &adesc); IDXGIAdapter_Release(adapter); }
    if (dxgi) IDXGIDevice_Release(dxgi);
    WideCharToMultiByte(CP_UTF8, 0, adesc.Description, -1, name, sizeof(name), NULL, NULL);
    char extra[300]; snprintf(extra, sizeof(extra), "api=d3d11 mode=shader renderer=\"%s\" hr=0x%08lx", name, (unsigned long)hr);
    wg_bench_report(scene, client_w, client_h, wg_args.vsync, (struct wg_bench_result){frames, seconds}, extra);
    wg_check(SUCCEEDED(hr) && frames > 0, "benchmark ran without a failed Present", "frames=%d hr=0x%08lx", frames, (unsigned long)hr);
    return 1;
}

/* ---- Direct3D 10: device, swap chain, one cleared frame ---- */
static int d3d10_main(void) {
    HMODULE library = LoadLibraryA("d3d10.dll");
    HRESULT (WINAPI *create)(IDXGIAdapter*, D3D10_DRIVER_TYPE, HMODULE, UINT, UINT, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D10Device**) =
        library ? (void*)GetProcAddress(library, "D3D10CreateDeviceAndSwapChain") : NULL;
    if (!wg_check(create != NULL, "d3d10.dll loads", "error=%lu", GetLastError())) return wg_summary();
    DXGI_SWAP_CHAIN_DESC scd = {.BufferDesc = {.Width = (UINT)client_w, .Height = (UINT)client_h, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .RefreshRate = {60, 1}}, .SampleDesc = {1, 0},
                                .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, .BufferCount = 1, .OutputWindow = window, .Windowed = TRUE, .SwapEffect = DXGI_SWAP_EFFECT_DISCARD};
    ID3D10Device* d10 = NULL; IDXGISwapChain* chain = NULL; ID3D10Texture2D *back = NULL, *staging = NULL; ID3D10RenderTargetView* view = NULL;
    HRESULT hr = create(NULL, D3D10_DRIVER_TYPE_HARDWARE, NULL, 0, D3D10_SDK_VERSION, &scd, &chain, &d10);
    if (!hr_check(hr, "D3D10CreateDeviceAndSwapChain (hardware)")) return wg_summary();
    if (hr_check(IDXGISwapChain_GetBuffer(chain, 0, &IID_ID3D10Texture2D, (void**)&back), "swap chain GetBuffer") &&
        hr_check(ID3D10Device_CreateRenderTargetView(d10, (ID3D10Resource*)back, NULL, &view), "CreateRenderTargetView")) {
        static const float clear[4] = {WG_CLEAR_R / 255.0f, WG_CLEAR_G / 255.0f, WG_CLEAR_B / 255.0f, 1};
        for (int pass = 0; pass < 2; pass++) {   /* pass 0: checked; pass 1: held on screen */
            ID3D10Device_OMSetRenderTargets(d10, 1, &view, NULL); ID3D10Device_ClearRenderTargetView(d10, view, clear);
            if (pass == 0) {
                D3D10_TEXTURE2D_DESC desc; ID3D10Texture2D_GetDesc(back, &desc); desc.Usage = D3D10_USAGE_STAGING; desc.BindFlags = 0; desc.CPUAccessFlags = D3D10_CPU_ACCESS_READ;
                D3D10_MAPPED_TEXTURE2D map;
                hr = ID3D10Device_CreateTexture2D(d10, &desc, NULL, &staging);
                if (SUCCEEDED(hr)) { ID3D10Device_CopyResource(d10, (ID3D10Resource*)staging, (ID3D10Resource*)back); hr = ID3D10Texture2D_Map(staging, 0, D3D10_MAP_READ, 0, &map); }
                if (hr_check(hr, "d3d10: back buffer copied to a staging texture and mapped")) {
                    const unsigned char *a = map.pData, *b = (const unsigned char*)map.pData + (size_t)(client_h - 1) * map.RowPitch + (size_t)(client_w - 1) * 4;
                    wg_check(a[0] == WG_CLEAR_R && a[1] == WG_CLEAR_G && a[2] == WG_CLEAR_B && b[0] == WG_CLEAR_R && b[1] == WG_CLEAR_G && b[2] == WG_CLEAR_B,
                             "d3d10: the cleared frame has the scene's background colour", "first=%d,%d,%d last=%d,%d,%d", a[0], a[1], a[2], b[0], b[1], b[2]);
                    ID3D10Texture2D_Unmap(staging, 0);
                }
            }
            hr_check(IDXGISwapChain_Present(chain, 1, 0), pass ? "d3d10: Present (second frame)" : "d3d10: Present");
        }
        if (wg_args.hold_ms > 0) {
            wg_ready(window, "d3d10"); double end = wg_now() + wg_args.hold_ms / 1000.0;
            while (wg_now() < end && !wg_quit_requested("d3d10")) { wg_pump(); ID3D10Device_ClearRenderTargetView(d10, view, clear); IDXGISwapChain_Present(chain, 1, 0); Sleep(15); }
        }
    }
    if (staging) ID3D10Texture2D_Release(staging);
    if (view) ID3D10RenderTargetView_Release(view);
    if (back) ID3D10Texture2D_Release(back);
    IDXGISwapChain_Release(chain); ID3D10Device_Release(d10); DestroyWindow(window);
    return wg_summary();
}

int main(int argc, char** argv) {
    int d3d10 = 0; for (int i = 1; i + 1 < argc; i++) if (!strcmp(argv[i], "--mode") && !strcmp(argv[i + 1], "d3d10")) d3d10 = 1;
    wg_parse(argc, argv, d3d10 ? "d3d10" : "d3d11");
    window = wg_window(wg_args.width, wg_args.height, wg_args.fullscreen && wg_args.bench); if (!window) return wg_summary();   /* a benchmark: borderless */
    RECT client; GetClientRect(window, &client); client_w = client.right; client_h = client.bottom;
    if (d3d10) return d3d10_main();
    HMODULE library = LoadLibraryA("d3d11.dll"), compiler = LoadLibraryA("d3dcompiler_47.dll");
    HRESULT (WINAPI *create)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT, const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**,
                             D3D_FEATURE_LEVEL*, ID3D11DeviceContext**) = library ? (void*)GetProcAddress(library, "D3D11CreateDeviceAndSwapChain") : NULL;
    if (!wg_check(create != NULL, "d3d11.dll loads", "error=%lu", GetLastError())) return wg_summary();
    d3d_compile = compiler ? (compile_fn)(void*)GetProcAddress(compiler, "D3DCompile") : NULL;
    if (!wg_check(d3d_compile != NULL, "d3dcompiler_47.dll D3DCompile is available", "error=%lu", GetLastError())) return wg_summary();
    static const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    DXGI_SWAP_CHAIN_DESC scd = {.BufferDesc = {.Width = (UINT)client_w, .Height = (UINT)client_h, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .RefreshRate = {60, 1}}, .SampleDesc = {1, 0},
                                .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, .BufferCount = 1, .OutputWindow = window, .Windowed = TRUE, .SwapEffect = DXGI_SWAP_EFFECT_DISCARD,
                                .Flags = wg_args.fullscreen ? DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH : 0};
    D3D_FEATURE_LEVEL level = 0;
    HRESULT hr = create(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, levels, 3, D3D11_SDK_VERSION, &scd, &swapchain, &device, &level, &context);
    if (!hr_check(hr, "D3D11CreateDeviceAndSwapChain (hardware)")) return wg_summary();
    IDXGIDevice* dxgi = NULL; IDXGIAdapter* adapter = NULL; DXGI_ADAPTER_DESC adesc; memset(&adesc, 0, sizeof(adesc)); char name[160] = "";
    if (SUCCEEDED(ID3D11Device_QueryInterface(device, &IID_IDXGIDevice, (void**)&dxgi)) && SUCCEEDED(IDXGIDevice_GetAdapter(dxgi, &adapter))) { IDXGIAdapter_GetDesc(adapter, &adesc); IDXGIAdapter_Release(adapter); }
    if (dxgi) IDXGIDevice_Release(dxgi);
    WideCharToMultiByte(CP_UTF8, 0, adesc.Description, -1, name, sizeof(name), NULL, NULL);
    wg_say("INFO adapter=\"%s\" vendor=0x%04x device=0x%04x feature-level=0x%04x video-memory-mb=%u", name, adesc.VendorId, adesc.DeviceId, (unsigned)level,
           (unsigned)(adesc.DedicatedVideoMemory >> 20));
    wg_check(level >= D3D_FEATURE_LEVEL_10_0, "feature level 10_0 or higher", "level=0x%04x", (unsigned)level);
    if (!views_create() || !states_create()) return wg_summary();
    if (wg_args.bench) { bench(wg_args.bench); return wg_summary(); }
    if (!scene_setup()) return wg_summary();

    if (wg_args.fullscreen) dxgi_fullscreen();
    else {
        scene_draw(); read_and_verify("d3d11"); present("d3d11"); wg_hold(window, "d3d11", scene_frame, NULL);

        RECT r = {0, 0, 800, 600}; AdjustWindowRect(&r, (DWORD)GetWindowLongW(window, GWL_STYLE), FALSE);
        SetWindowPos(window, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
        for (int i = 0; i < 10; i++) { wg_pump(); Sleep(20); }
        GetClientRect(window, &client); client_w = client.right; client_h = client.bottom;
        wg_check(client_w == 800 && client_h == 600, "resized: the client area is 800x600", "got=%dx%d", client_w, client_h);
        views_release();
        if (hr_check(IDXGISwapChain_ResizeBuffers(swapchain, 0, (UINT)client_w, (UINT)client_h, DXGI_FORMAT_UNKNOWN, 0), "resized: ResizeBuffers") && views_create()) {
            scene_draw(); read_and_verify("resized"); present("resized"); wg_hold(window, "resized", scene_frame, NULL);
        }
    }
    views_release();
    ID3D11DeviceContext_ClearState(context); ID3D11DeviceContext_Flush(context);
    ID3D11VertexShader_Release(scene_vs); ID3D11PixelShader_Release(scene_ps); ID3D11InputLayout_Release(scene_layout); ID3D11Buffer_Release(scene_vb); ID3D11Buffer_Release(scene_cb);
    ID3D11ShaderResourceView_Release(scene_srv); ID3D11SamplerState_Release(point_sampler); ID3D11BlendState_Release(blend_on); ID3D11BlendState_Release(blend_off);
    ID3D11DepthStencilState_Release(depth_less); ID3D11RasterizerState_Release(no_cull);
    IDXGISwapChain_Release(swapchain); ID3D11DeviceContext_Release(context);
    ULONG left = ID3D11Device_Release(device); wg_check(left == 0, "the device is released (no leaked reference)", "references=%lu", left);
    DestroyWindow(window);
    return wg_summary();
}
