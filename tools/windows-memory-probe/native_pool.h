// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Experimental native Windows pool primitive. Included by probe.cpp only.
// A pool is system memory, not VRAM. Caller must wait for GPU use before
// rebinding CPU addresses or dropping pool references.
#include <memory>
#include <map>
#include <optional>
#include <limits>
namespace native_memory {
constexpr uint64_t page_size = 65536;
struct Pool {
    Handle section{nullptr};
    View cpu{nullptr};
    ComPtr<ID3D12Heap> heap;
    ComPtr<ID3D12Resource> resource;
    uint64_t bytes;
    explicit Pool(ID3D12Device* dev, uint64_t n) : bytes(n) {
        if (!n || n % page_size || n > SIZE_MAX)
            throw std::invalid_argument("Invalid pool size");
        section.value = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr,
            PAGE_READWRITE | SEC_COMMIT, DWORD(n >> 32), DWORD(n), nullptr);
        if (!section.value) throw std::runtime_error("Pool section creation");
        cpu.value = MapViewOfFile(section.value, FILE_MAP_ALL_ACCESS, 0, 0, SIZE_T(n));
        if (!cpu.value) throw std::runtime_error("Pool CPU view");
        ComPtr<ID3D12Device3> d3;
        check(dev->QueryInterface(IID_PPV_ARGS(&d3)), "Pool ID3D12Device3");
        check(d3->OpenExistingHeapFromFileMapping(section.value, IID_PPV_ARGS(&heap)),
            "Pool existing heap");
        auto flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (heap->GetDesc().Flags & D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER)
            flags |= D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
        auto desc = buffer(flags);
        desc.Width = n;
        check(dev->CreatePlacedResource(heap.Get(), 0, &desc, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(&resource)), "Pool placed resource");
    }
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;
};
struct Binding {
    std::shared_ptr<Pool> pool;
    uint64_t offset;
};
struct Resolved {
    std::shared_ptr<Pool> pool;
    uint64_t offset;
    D3D12_GPU_VIRTUAL_ADDRESS gpu() const {
        return pool->resource->GetGPUVirtualAddress() + offset;
    }
};
// Own one fixed CPU page alias. The map below describes its actual backing.
// Does not pretend the GPU VA is the same when a different pool is bound.
class Alias {
    void* at_ = nullptr;
    std::optional<Binding> binding_;
public:
    Alias() {
        at_ = VirtualAlloc2(GetCurrentProcess(), nullptr, page_size,
            MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0);
        if (!at_) throw std::runtime_error("Alias reserve");
    }
    Alias(const Alias&) = delete;
    Alias& operator=(const Alias&) = delete;
    ~Alias() {
        if (binding_ && !UnmapViewOfFile2(GetCurrentProcess(), at_, MEM_PRESERVE_PLACEHOLDER))
            return; // OS will reclaim on process exit; do not free a live view.
        VirtualFree(at_, 0, MEM_RELEASE);
    }
    void* address() const { return at_; }
    void bind(std::shared_ptr<Pool> pool, uint64_t offset) {
        if (!pool || offset % page_size || offset >= pool->bytes ||
            pool->bytes - offset < page_size)
            throw std::invalid_argument("Alias offset");
        if (binding_) {
            if (!UnmapViewOfFile2(GetCurrentProcess(), at_, MEM_PRESERVE_PLACEHOLDER))
                throw std::runtime_error("Alias unmap");
            binding_.reset();
        }
        auto p = MapViewOfFile3(pool->section.value, GetCurrentProcess(), at_,
            offset, page_size, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
        if (p != at_) throw std::runtime_error("Alias map");
        binding_ = Binding{std::move(pool), offset};
    }
    std::optional<Resolved> resolve(uint64_t offset, uint64_t bytes) const {
        if (!binding_ || !bytes || offset >= page_size || bytes > page_size - offset)
            return std::nullopt;
        return Resolved{binding_->pool, binding_->offset + offset};
    }
};
}
