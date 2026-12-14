/* NexusOS games round: Direct3D 12 test program (see wgcommon.h for the command line and the output).
 *
 *   wgd3d12.exe [--hold S --quit-file P] [--size WxH]
 *
 * d3d12.dll and dxgi.dll are loaded at run time. One stage, "d3d12": D3D12CreateDevice (feature level 11_0), a command
 * queue, a flip-model swap chain (CreateSwapChainForHwnd), one frame cleared to the scene's background colour, copied to
 * a read-back buffer and checked, Present. (Device creation and one frame: Wine implements Direct3D 12 with vkd3d on
 * Vulkan.) */
#define COBJMACROS
#define INITGUID
#define WIDL_C_INLINE_WRAPPERS
#include "wgcommon.h"
#include <initguid.h>
#include <d3d12.h>
#include <dxgi1_4.h>

static HWND window; static int client_w, client_h;
static ID3D12Device* device; static ID3D12CommandQueue* queue; static ID3D12CommandAllocator* allocator; static ID3D12GraphicsCommandList* list;
static ID3D12Fence* fence; static HANDLE fence_event; static UINT64 fence_value; static IDXGISwapChain3* swapchain; static ID3D12DescriptorHeap* heap;
static ID3D12Resource *buffers[2], *readback; static UINT rtv_size;
static const float clear_colour[4] = {WG_CLEAR_R / 255.0f, WG_CLEAR_G / 255.0f, WG_CLEAR_B / 255.0f, 1};

static int hr_check(HRESULT hr, const char* what) { return wg_check(SUCCEEDED(hr), what, FAILED(hr) ? "hr=0x%08lx" : NULL, (unsigned long)hr); }
static void transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b; memset(&b, 0, sizeof(b)); b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = resource;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; b.Transition.StateBefore = before; b.Transition.StateAfter = after;
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
}
static int execute_and_wait(void) {
    if (FAILED(ID3D12GraphicsCommandList_Close(list))) return 0;
    ID3D12CommandList* lists[1] = {(ID3D12CommandList*)list}; ID3D12CommandQueue_ExecuteCommandLists(queue, 1, lists);
    if (FAILED(ID3D12CommandQueue_Signal(queue, fence, ++fence_value))) return 0;
    if (ID3D12Fence_GetCompletedValue(fence) < fence_value) {
        if (FAILED(ID3D12Fence_SetEventOnCompletion(fence, fence_value, fence_event))) return 0;
        if (WaitForSingleObject(fence_event, 20000) != WAIT_OBJECT_0) return 0;
    }
    return 1;
}
/* Clear the current back buffer; with copy, also copy it into the read-back buffer. */
static int frame(int copy, D3D12_PLACED_SUBRESOURCE_FOOTPRINT* footprint) {
    UINT index = IDXGISwapChain3_GetCurrentBackBufferIndex(swapchain);
    if (FAILED(ID3D12CommandAllocator_Reset(allocator)) || FAILED(ID3D12GraphicsCommandList_Reset(list, allocator, NULL))) return 0;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heap); rtv.ptr += (SIZE_T)index * rtv_size;
    transition(buffers[index], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12GraphicsCommandList_OMSetRenderTargets(list, 1, &rtv, FALSE, NULL);
    ID3D12GraphicsCommandList_ClearRenderTargetView(list, rtv, clear_colour, 0, NULL);
    if (copy) {
        transition(buffers[index], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION source; memset(&source, 0, sizeof(source)); source.pResource = buffers[index]; source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION target; memset(&target, 0, sizeof(target)); target.pResource = readback; target.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; target.PlacedFootprint = *footprint;
        ID3D12GraphicsCommandList_CopyTextureRegion(list, &target, 0, 0, 0, &source, NULL);
        transition(buffers[index], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    } else transition(buffers[index], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    return execute_and_wait();
}
static int hold_frame(void* unused) { (void)unused; return frame(0, NULL) && SUCCEEDED(IDXGISwapChain3_Present(swapchain, 1, 0)); }

int main(int argc, char** argv) {
    wg_parse(argc, argv, "d3d12");
    HMODULE d3d12 = LoadLibraryA("d3d12.dll"), dxgi = LoadLibraryA("dxgi.dll");
    HRESULT (WINAPI *create_device)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**) = d3d12 ? (void*)GetProcAddress(d3d12, "D3D12CreateDevice") : NULL;
    HRESULT (WINAPI *create_factory)(REFIID, void**) = dxgi ? (void*)GetProcAddress(dxgi, "CreateDXGIFactory1") : NULL;
    if (!wg_check(create_device != NULL && create_factory != NULL, "d3d12.dll and dxgi.dll load", "error=%lu", GetLastError())) return wg_summary();
    IDXGIFactory2* factory = NULL; IDXGIAdapter1* adapter = NULL; char name[160] = "";
    if (!hr_check(create_factory(&IID_IDXGIFactory2, (void**)&factory), "CreateDXGIFactory1 (IDXGIFactory2)")) return wg_summary();
    if (SUCCEEDED(IDXGIFactory2_EnumAdapters1(factory, 0, &adapter))) {
        DXGI_ADAPTER_DESC1 desc; memset(&desc, 0, sizeof(desc)); IDXGIAdapter1_GetDesc1(adapter, &desc);
        WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name), NULL, NULL); IDXGIAdapter1_Release(adapter);
        wg_say("INFO adapter=\"%s\" vendor=0x%04x device=0x%04x", name, desc.VendorId, desc.DeviceId);
    }
    if (!hr_check(create_device(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void**)&device), "D3D12CreateDevice (feature level 11_0)")) return wg_summary();
    window = wg_window(wg_args.width, wg_args.height, 0); if (!window) return wg_summary();
    RECT client; GetClientRect(window, &client); client_w = client.right; client_h = client.bottom;
    D3D12_COMMAND_QUEUE_DESC queue_desc; memset(&queue_desc, 0, sizeof(queue_desc)); queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (!hr_check(ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void**)&queue), "CreateCommandQueue") ||
        !hr_check(ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void**)&allocator), "CreateCommandAllocator") ||
        !hr_check(ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, NULL, &IID_ID3D12GraphicsCommandList, (void**)&list), "CreateCommandList") ||
        !hr_check(ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&fence), "CreateFence")) return wg_summary();
    ID3D12GraphicsCommandList_Close(list); fence_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    DXGI_SWAP_CHAIN_DESC1 chain; memset(&chain, 0, sizeof(chain)); chain.Width = (UINT)client_w; chain.Height = (UINT)client_h; chain.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    chain.SampleDesc.Count = 1; chain.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; chain.BufferCount = 2; chain.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1* first = NULL;
    if (!hr_check(IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown*)queue, window, &chain, NULL, NULL, &first), "CreateSwapChainForHwnd (flip model)")) return wg_summary();
    HRESULT hr = IDXGISwapChain1_QueryInterface(first, &IID_IDXGISwapChain3, (void**)&swapchain); IDXGISwapChain1_Release(first);
    if (!hr_check(hr, "IDXGISwapChain3")) return wg_summary();
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc; memset(&heap_desc, 0, sizeof(heap_desc)); heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; heap_desc.NumDescriptors = 2;
    if (!hr_check(ID3D12Device_CreateDescriptorHeap(device, &heap_desc, &IID_ID3D12DescriptorHeap, (void**)&heap), "CreateDescriptorHeap (render target views)")) return wg_summary();
    rtv_size = ID3D12Device_GetDescriptorHandleIncrementSize(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for (UINT i = 0; i < 2; i++) {
        if (!hr_check(IDXGISwapChain3_GetBuffer(swapchain, i, &IID_ID3D12Resource, (void**)&buffers[i]), "swap chain GetBuffer")) return wg_summary();
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heap); rtv.ptr += (SIZE_T)i * rtv_size;
        ID3D12Device_CreateRenderTargetView(device, buffers[i], NULL, rtv);
    }
    D3D12_RESOURCE_DESC texture = ID3D12Resource_GetDesc(buffers[0]); D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint; UINT rows = 0; UINT64 row_bytes = 0, total = 0;
    ID3D12Device_GetCopyableFootprints(device, &texture, 0, 1, 0, &footprint, &rows, &row_bytes, &total);
    D3D12_HEAP_PROPERTIES properties; memset(&properties, 0, sizeof(properties)); properties.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer; memset(&buffer, 0, sizeof(buffer)); buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; buffer.Width = total; buffer.Height = 1; buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1; buffer.SampleDesc.Count = 1; buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (!hr_check(ID3D12Device_CreateCommittedResource(device, &properties, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&readback),
                  "CreateCommittedResource (read-back buffer)")) return wg_summary();

    if (wg_check(frame(1, &footprint), "d3d12: one frame cleared, copied and executed (fence signalled)", NULL)) {
        void* data = NULL; D3D12_RANGE range = {0, (SIZE_T)total};
        if (hr_check(ID3D12Resource_Map(readback, 0, &range, &data), "d3d12: read-back buffer mapped")) {
            const unsigned char *a = (const unsigned char*)data + footprint.Offset, *b = a + (size_t)(client_h - 1) * footprint.Footprint.RowPitch + (size_t)(client_w - 1) * 4;
            wg_check(a[0] == WG_CLEAR_R && a[1] == WG_CLEAR_G && a[2] == WG_CLEAR_B && b[0] == WG_CLEAR_R && b[1] == WG_CLEAR_G && b[2] == WG_CLEAR_B,
                     "d3d12: the cleared frame has the scene's background colour", "first=%d,%d,%d last=%d,%d,%d", a[0], a[1], a[2], b[0], b[1], b[2]);
            D3D12_RANGE none = {0, 0}; ID3D12Resource_Unmap(readback, 0, &none);
        }
        hr_check(IDXGISwapChain3_Present(swapchain, 1, 0), "d3d12: Present");
        wg_check(frame(0, NULL) && SUCCEEDED(IDXGISwapChain3_Present(swapchain, 1, 0)), "d3d12: a second frame on the other back buffer", NULL);
    }
    wg_hold(window, "d3d12", hold_frame, NULL);
    ID3D12Resource_Release(readback); ID3D12Resource_Release(buffers[0]); ID3D12Resource_Release(buffers[1]); ID3D12DescriptorHeap_Release(heap);
    IDXGISwapChain3_Release(swapchain); ID3D12Fence_Release(fence); ID3D12GraphicsCommandList_Release(list); ID3D12CommandAllocator_Release(allocator);
    ID3D12CommandQueue_Release(queue); IDXGIFactory2_Release(factory); CloseHandle(fence_event);
    ULONG left = ID3D12Device_Release(device); wg_check(left == 0, "the device is released (no leaked reference)", "references=%lu", left);
    DestroyWindow(window);
    return wg_summary();
}
