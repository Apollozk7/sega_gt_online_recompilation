#pragma once
#include "cpu.h"
#include <map>

class XboxVirtualMemory
{
    // Private allocations in the title's user address space, separate from the
    // XBE image, startup stacks and kernel exports mapped by the loader.
    std::map<uint32_t, uint32_t> reservations;
    struct PhysicalBlock { uint32_t guest_base, size; };
    std::map<uint32_t, PhysicalBlock> physical_blocks;
    uint64_t dma_revision = 0;
    struct LockedPage { uint32_t physical, references; };
    std::map<uint32_t, LockedPage> locked_pages;
    uint64_t free_physical_range(uint32_t low, uint64_t end, uint64_t length, uint32_t alignment) const;
    std::map<uint32_t, uint32_t> pool_blocks, kernel_stacks;
public:
    uint32_t create_kernel_stack(Cpu& cpu, uint32_t bytes);
    void delete_kernel_stack(Cpu& cpu, uint32_t top, uint32_t bottom);
    uint32_t allocate_pool(Cpu& cpu, uint32_t bytes);
    uint32_t pool_size(Cpu& cpu, uint32_t address) const;
    void free_pool(Cpu& cpu, uint32_t address);
    uint32_t contiguous_size(Cpu& cpu, uint32_t address) const;
    uint32_t allocate(Cpu& cpu);
    uint32_t free_region(Cpu& cpu);
    uint32_t allocate_contiguous(Cpu& cpu);
    uint32_t allocate_contiguous(Cpu& cpu, uint32_t bytes, uint32_t low, uint32_t high, uint32_t requested_align);
    void free_contiguous(Cpu& cpu, uint32_t address);
    uint32_t physical_address(Cpu& cpu, uint32_t address) const;
    bool try_dma_address(uint32_t physical, uint32_t length, uint32_t& guest_address, uint32_t* remaining = nullptr) const;
    uint32_t dma_address(Cpu& cpu, uint32_t physical, uint32_t length, uint32_t* remaining = nullptr) const;
    uint64_t dma_mapping_revision() const { return dma_revision; }
    void lock_pages(Cpu& cpu, uint32_t address, uint32_t bytes, bool unlock);
};

using GuestMemoryPrepareFn = void (*)(void* ctx, Cpu& cpu, uint32_t address, uint32_t bytes, bool write);
using GuestMemoryDiscardFn = void (*)(void* ctx, uint32_t address, uint32_t bytes);
void xbox_set_guest_memory_hooks(void* ctx, GuestMemoryPrepareFn prepare, GuestMemoryDiscardFn discard);
void xbox_prepare_guest_memory(Cpu& cpu, uint32_t address, uint32_t bytes, bool write);
void xbox_discard_guest_memory(uint32_t address, uint32_t bytes);
