// SPDX-License-Identifier: GPL-3.0-or-later
// Standalone experiment: no game, no patched drivers, no privileged operations.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <stdexcept>
#include <initializer_list>

using Microsoft::WRL::ComPtr;
constexpr UINT64 size = 65536;
constexpr uint32_t cpu_value = 0x1234abcd, gpu_value = 0x89abcdef;
struct Handle {
    HANDLE value;
    ~Handle() { if (value) CloseHandle(value); }
};
struct View {
    void* value;
    ~View() { if (value) UnmapViewOfFile(value); }
};
static void check(HRESULT hr, const char* operation) {
    if (FAILED(hr)) {
        std::printf("%s: FAILED (0x%08lx)\n", operation, (unsigned long)hr);
        throw std::runtime_error(operation);
    }
}
static D3D12_RESOURCE_DESC buffer(D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = flags;
    return d;
}
static ComPtr<ID3D12Resource> allocate(ID3D12Device* dev, D3D12_HEAP_TYPE type,
                                       D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES p{};
    p.Type = type;
    p.CreationNodeMask = p.VisibleNodeMask = 1;
    auto d = buffer();
    ComPtr<ID3D12Resource> resource;
    check(dev->CreateCommittedResource(&p, D3D12_HEAP_FLAG_NONE, &d, state,
        nullptr, IID_PPV_ARGS(&resource)), "CreateCommittedResource");
    return resource;
}
static void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource,
                       D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = resource;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    list->ResourceBarrier(1, &b);
}
#include "native_pool.h"
static void test_rebind(ID3D12Device* dev) {
    using namespace native_memory;
    auto a = std::make_shared<Pool>(dev, 2 * page_size);
    auto b = std::make_shared<Pool>(dev, page_size);
    Alias view;
    const auto addr = view.address();
    uint32_t one = 0x11111111, two = 0x22222222, three = 0x33333333, seen = 0;
    std::memcpy(a->cpu.value, &one, sizeof(one));
    std::memcpy(static_cast<char*>(a->cpu.value) + page_size, &two, sizeof(two));
    std::memcpy(b->cpu.value, &three, sizeof(three));
    auto expect = [&](std::shared_ptr<Pool> pool, uint64_t off, uint32_t expected) {
        view.bind(pool, off);
        std::memcpy(&seen, view.address(), sizeof(seen));
        auto resolved = view.resolve(0, sizeof(seen));
        if (view.address() != addr || seen != expected || !resolved ||
            resolved->pool != pool || resolved->gpu() != pool->resource->GetGPUVirtualAddress() + off ||
            view.resolve(page_size - 1, 2))
            throw std::runtime_error("Native pool alias/translation mismatch");
    };
    expect(a, 0, one);
    auto old = view.resolve(0, sizeof(seen));
    expect(a, page_size, two);
    expect(b, 0, three);
    if (old->gpu() != a->resource->GetGPUVirtualAddress())
        throw std::runtime_error("Old resolved resource lifetime mismatch");
    uint32_t update = 0x44444444;
    std::memcpy(view.address(), &update, sizeof(update));
    expect(a, 0, one);
    expect(b, 0, update);
    std::puts("Native pool: fixed alias rebound across offsets and pools; GPU VA translation: PASS");
}
static void test(ID3D12Device* dev) {
    ComPtr<ID3D12Device3> device3;
    check(dev->QueryInterface(IID_PPV_ARGS(&device3)), "ID3D12Device3");
    Handle section{CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT,
                                      0, static_cast<DWORD>(size), nullptr)};
    if (!section.value) throw std::runtime_error("CreateFileMappingW");
    View first{MapViewOfFile(section.value, FILE_MAP_ALL_ACCESS, 0, 0, size)};
    View alias{MapViewOfFile(section.value, FILE_MAP_ALL_ACCESS, 0, 0, size)};
    if (!first.value || !alias.value) throw std::runtime_error("MapViewOfFile");
    std::memcpy(first.value, &cpu_value, sizeof(cpu_value));
    uint32_t value{};
    std::memcpy(&value, alias.value, sizeof(value));
    if (value != cpu_value) throw std::runtime_error("CPU alias mismatch");
    std::puts("CPU section alias: PASS");
    ComPtr<ID3D12Heap> heap;
    check(device3->OpenExistingHeapFromFileMapping(section.value, IID_PPV_ARGS(&heap)),
          "OpenExistingHeapFromFileMapping");
    auto props = heap->GetDesc();
    std::printf("Existing heap: pool=%u flags=0x%x size=%llu\n",
        unsigned(props.Properties.MemoryPoolPreference), unsigned(props.Flags),
        static_cast<unsigned long long>(props.SizeInBytes));
    auto flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (props.Flags & D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER)
        flags |= D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
    auto desc = buffer(flags);
    ComPtr<ID3D12Resource> shared;
    check(dev->CreatePlacedResource(heap.Get(), 0, &desc, D3D12_RESOURCE_STATE_COMMON,
        nullptr, IID_PPV_ARGS(&shared)), "CreatePlacedResource (UAV-capable)");
    std::puts("UAV-capable resource creation: PASS (no shader dispatch tested)");
    auto upload = allocate(dev, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto readback = allocate(dev, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    void* mapped = nullptr;
    D3D12_RANGE no_read{0, 0}, word{0, sizeof(uint32_t)};
    check(upload->Map(0, &no_read, &mapped), "Map upload");
    std::memcpy(mapped, &gpu_value, sizeof(gpu_value));
    upload->Unmap(0, &word);

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    check(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "CreateCommandQueue");
    check(dev->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&allocator)), "CreateCommandAllocator");
    check(dev->CreateCommandList(0, qd.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)),
          "CreateCommandList");
    check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
    Handle event{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    if (!event.value) throw std::runtime_error("CreateEventW");
    transition(list.Get(), shared.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(readback.Get(), 0, shared.Get(), 0, sizeof(cpu_value));
    transition(list.Get(), shared.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyBufferRegion(shared.Get(), 0, upload.Get(), 0, sizeof(gpu_value));
    transition(list.Get(), shared.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    check(list->Close(), "Close command list");
    check(fence->SetEventOnCompletion(1, event.value), "SetEventOnCompletion");
    ID3D12CommandList* lists[]{list.Get()};
    queue->ExecuteCommandLists(1, lists);
    if (FAILED(queue->Signal(fence.Get(), 1)) ||
        WaitForSingleObject(event.value, 15000) != WAIT_OBJECT_0) {
        std::puts("GPU submission failed or timed out; exiting probe.");
        std::exit(3);
    }
    check(dev->GetDeviceRemovedReason(), "Device status");
    check(readback->Map(0, &word, &mapped), "Map readback");
    std::memcpy(&value, mapped, sizeof(value));
    readback->Unmap(0, &no_read);
    if (value != cpu_value) throw std::runtime_error("CPU -> GPU visibility mismatch");
    std::puts("CPU -> GPU visibility: PASS");
    std::memcpy(&value, alias.value, sizeof(value));
    if (value != gpu_value) throw std::runtime_error("GPU -> CPU alias visibility mismatch");
    std::memcpy(&value, first.value, sizeof(value));
    if (value != gpu_value) throw std::runtime_error("GPU -> CPU first view mismatch");
    std::puts("GPU -> both CPU aliases: PASS");
    // Keep the D3D12 heap and resource live while unmapping/remapping a third
    // section view at a reserved CPU virtual address.
    void* fixed = VirtualAlloc2(GetCurrentProcess(), nullptr, size,
        MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0);
    if (!fixed) throw std::runtime_error("VirtualAlloc2 placeholder");
    auto map_fixed = [&]() {
        void* p = MapViewOfFile3(section.value, GetCurrentProcess(), fixed, 0, size,
            MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
        if (p != fixed) throw std::runtime_error("MapViewOfFile3 fixed alias");
    };
    map_fixed();
    std::memcpy(&value, fixed, sizeof(value));
    if (value != gpu_value) throw std::runtime_error("fixed alias initial mismatch");
    const auto gpu_va = shared->GetGPUVirtualAddress();
    if (!UnmapViewOfFile2(GetCurrentProcess(), fixed, MEM_PRESERVE_PLACEHOLDER))
        throw std::runtime_error("UnmapViewOfFile2 preserve placeholder");
    map_fixed();
    if (shared->GetGPUVirtualAddress() != gpu_va)
        throw std::runtime_error("GPU VA changed during CPU view remap");
    std::puts("Fixed CPU alias remap / same resource GPU VA: PASS");

    // Actual shader read/modify/write through a root UAV; no intermediary
    // upload or readback resource for this dispatch.
    const char* hlsl =
        "RWByteAddressBuffer page : register(u0);"
        "[numthreads(1,1,1)] void main(uint3 tid : SV_DispatchThreadID) {"
        " page.Store(0, page.Load(0) ^ 0xdeadbeefu); }";
    ComPtr<ID3DBlob> cs, errors, signature;
    auto compile = D3DCompile(hlsl, std::strlen(hlsl), nullptr, nullptr, nullptr,
        "main", "cs_5_1", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &errors);
    if (FAILED(compile) && errors)
        std::printf("Shader compiler: %s\n", static_cast<const char*>(errors->GetBufferPointer()));
    check(compile, "D3DCompile");
    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    param.Descriptor.ShaderRegister = 0;
    param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rs{};
    rs.NumParameters = 1;
    rs.pParameters = &param;
    errors.Reset();
    check(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1,
        &signature, &errors), "Serialize root signature");
    ComPtr<ID3D12RootSignature> root;
    check(dev->CreateRootSignature(0, signature->GetBufferPointer(),
        signature->GetBufferSize(), IID_PPV_ARGS(&root)), "CreateRootSignature");
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root.Get();
    pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
    ComPtr<ID3D12PipelineState> pipeline;
    check(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pipeline)),
        "CreateComputePipelineState");
    constexpr uint32_t input = 0x2468ace0u, expected = input ^ 0xdeadbeefu;
    std::memcpy(fixed, &input, sizeof(input));
    check(allocator->Reset(), "Reset allocator");
    check(list->Reset(allocator.Get(), pipeline.Get()), "Reset list");
    transition(list.Get(), shared.Get(), D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetComputeRootSignature(root.Get());
    list->SetComputeRootUnorderedAccessView(0, gpu_va);
    list->Dispatch(1, 1, 1);
    transition(list.Get(), shared.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_COMMON);
    check(list->Close(), "Close shader list");
    check(fence->SetEventOnCompletion(2, event.value), "Set shader fence event");
    queue->ExecuteCommandLists(1, lists);
    if (FAILED(queue->Signal(fence.Get(), 2)) ||
        WaitForSingleObject(event.value, 15000) != WAIT_OBJECT_0) {
        std::puts("Shader submission failed or timed out; exiting probe.");
        std::exit(3);
    }
    check(dev->GetDeviceRemovedReason(), "Shader device status");
    for (void* p : {fixed, first.value, alias.value}) {
        std::memcpy(&value, p, sizeof(value));
        if (value != expected) {
            std::printf("Shader alias mismatch: expected %08x, got %08x\n",
                unsigned(expected), unsigned(value));
            throw std::runtime_error("Compute shader shared memory mismatch");
        }
    }
    std::puts("Compute shader read/modify/write across remapped CPU aliases: PASS");
    if (!UnmapViewOfFile2(GetCurrentProcess(), fixed, MEM_PRESERVE_PLACEHOLDER) ||
        !VirtualFree(fixed, 0, MEM_RELEASE))
        throw std::runtime_error("Fixed alias cleanup");
}
int main() {
    try {
        ComPtr<IDXGIFactory1> factory;
        check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
        ComPtr<IDXGIAdapter1> adapter;
        ComPtr<ID3D12Device> device;
        for (UINT i = 0;; ++i) {
            auto hr = factory->EnumAdapters1(i, &adapter);
            if (hr == DXGI_ERROR_NOT_FOUND) break;
            check(hr, "EnumAdapters1");
            DXGI_ADAPTER_DESC1 desc{};
            check(adapter->GetDesc1(&desc), "GetDesc1");
            if (desc.VendorId == 0x1002 && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
                SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0,
                    IID_PPV_ARGS(&device)))) {
                std::printf("Adapter: %ls; dedicated VRAM: %llu MiB\n", desc.Description,
                    static_cast<unsigned long long>(desc.DedicatedVideoMemory >> 20));
                break;
            }
            adapter.Reset();
        }
        if (!device) throw std::runtime_error("No compatible AMD hardware adapter");
        D3D12_FEATURE_DATA_D3D12_OPTIONS16 options{};
        auto hr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &options, sizeof(options));
        std::printf("GPU upload heap support: %s\n", FAILED(hr) ? "unknown" :
            options.GPUUploadHeapSupported ? "yes" : "no");
        if (SUCCEEDED(hr) && options.GPUUploadHeapSupported) {
            try {
                auto upload = allocate(device.Get(), D3D12_HEAP_TYPE_GPU_UPLOAD,
                                       D3D12_RESOURCE_STATE_GENERIC_READ);
                void* ptr = nullptr;
                D3D12_RANGE no_read{0, 0}, written{0, sizeof(cpu_value)};
                check(upload->Map(0, &no_read, &ptr), "Map GPU upload heap");
                std::memcpy(ptr, &cpu_value, sizeof(cpu_value));
                upload->Unmap(0, &written);
                std::puts("GPU upload heap allocation/map: PASS (not a bidirectional heap)");
            } catch (const std::exception&) {
                std::puts("GPU upload heap allocation/map: FAILED");
            }
        }
        std::puts("Windows memory probe v3");
        test(device.Get());
        test_rebind(device.Get());
        std::puts("Shared system-memory copy and shader tests: PASS. Not proof of VRAM aliasing or game compatibility.");
        return 0;
    } catch (const std::exception& e) {
        std::printf("Probe stopped: %s\n", e.what());
        return 1;
    }
}
