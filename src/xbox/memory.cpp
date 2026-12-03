#include "xbox/memory.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#include <algorithm>

namespace
{
constexpr uint32_t first = 0x10000000, limit = 0x30000000;
constexpr uint32_t invalid = 0xc000000d, conflict = 0xc0000018, no_memory = 0xc0000017;
constexpr uint32_t page = 4096, granularity = 65536;
uint64_t align_up(uint64_t n, uint32_t bytes) { return (n + bytes - 1) & ~uint64_t(bytes - 1); }

#ifndef _WIN32
constexpr uint32_t MEM_COMMIT = 0x1000;
constexpr uint32_t MEM_RESERVE = 0x2000;
constexpr uint32_t MEM_DECOMMIT = 0x4000;
constexpr uint32_t MEM_RELEASE = 0x8000;
constexpr uint32_t PAGE_NOACCESS = 0x01;
constexpr uint32_t PAGE_READONLY = 0x02;
constexpr uint32_t PAGE_READWRITE = 0x04;
constexpr uint32_t PAGE_NOCACHE = 0x200;
constexpr uint32_t PAGE_WRITECOMBINE = 0x400;

int posix_prot(uint32_t protect)
{
    if (protect == PAGE_READWRITE) return PROT_READ | PROT_WRITE;
    if (protect == PAGE_READONLY) return PROT_READ;
    return PROT_NONE;
}
#endif

bool host_commit(void* ptr, size_t size, uint32_t protect)
{
    if (!size) return true;
#ifdef _WIN32
    return VirtualAlloc(ptr, size, MEM_COMMIT, protect) != nullptr;
#else
    const uintptr_t lo = reinterpret_cast<uintptr_t>(ptr) & ~uintptr_t(4095);
    const uintptr_t hi = (reinterpret_cast<uintptr_t>(ptr) + size + 4095) & ~uintptr_t(4095);
    return mprotect(reinterpret_cast<void*>(lo), hi - lo, posix_prot(protect)) == 0;
#endif
}

bool host_decommit(void* ptr, size_t size)
{
    if (!size) return true;
#ifdef _WIN32
    return VirtualFree(ptr, size, MEM_DECOMMIT) != 0;
#else
    // Remap anonymous zero pages with PROT_NONE so future commits are guaranteed zeroed like Windows.
    const uintptr_t lo = reinterpret_cast<uintptr_t>(ptr) & ~uintptr_t(4095);
    const uintptr_t hi = (reinterpret_cast<uintptr_t>(ptr) + size + 4095) & ~uintptr_t(4095);
    return mmap(reinterpret_cast<void*>(lo), hi - lo, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) != MAP_FAILED;
#endif
}
}

uint32_t XboxVirtualMemory::create_kernel_stack(Cpu& cpu, uint32_t bytes)
{
    if (!bytes) return 0;
    const auto size = align_up(bytes, page);
    // Keep a reserved, inaccessible page below each downward-growing stack.
    uint64_t bottom = 0xd4000000 + page;
    for (const auto& [address, length] : kernel_stacks)
    {
        if (bottom + size + page <= address) break;
        bottom = uint64_t(address) + length + page;
    }
    if (bottom + size > 0xd8000000 || !host_commit(cpu.host(uint32_t(bottom)), size, PAGE_READWRITE))
        return 0;
    kernel_stacks.emplace(uint32_t(bottom), uint32_t(size));
    return uint32_t(bottom + size);
}

void XboxVirtualMemory::delete_kernel_stack(Cpu& cpu, uint32_t top, uint32_t bottom)
{
    const auto it = kernel_stacks.find(bottom);
    if (it == kernel_stacks.end() || top - bottom != it->second)
        cpu.stop(cpu.eip, "Invalid Xbox kernel stack bounds");
    if (!host_decommit(cpu.host(bottom), it->second))
        cpu.stop(cpu.eip, "Release of Xbox kernel stack");
    kernel_stacks.erase(it);
}

uint32_t XboxVirtualMemory::allocate_pool(Cpu& cpu, uint32_t bytes)
{
    // Keep each host commitment independently releasable. The guest receives
    // the usable block size, excluding the padding between allocations.
    const auto size = align_up((std::max)(bytes, 1u), bytes < page ? 16 : page);
    uint64_t base = 0xd0000000;
    for (const auto& [address, used] : pool_blocks)
    {
        if (base + size <= address) break;
        base = address + align_up(used, page);
    }
    if (base + size > 0xd4000000 || !host_commit(cpu.host(uint32_t(base)), size, PAGE_READWRITE))
        return 0;
    pool_blocks.emplace(uint32_t(base), uint32_t(size));
    return uint32_t(base);
}

uint32_t XboxVirtualMemory::pool_size(Cpu& cpu, uint32_t address) const
{
    const auto it = pool_blocks.find(address);
    return it == pool_blocks.end() ? cpu.stop(cpu.eip, "Size of unknown Xbox pool block") : it->second;
}

void XboxVirtualMemory::free_pool(Cpu& cpu, uint32_t address)
{
    const auto size = pool_size(cpu, address);
    if (!host_decommit(cpu.host(address), size)) cpu.stop(cpu.eip, "Release of Xbox pool block");
    pool_blocks.erase(address);
}

uint32_t XboxVirtualMemory::contiguous_size(Cpu& cpu, uint32_t address) const
{
    const auto it = physical_blocks.find(address - 0x80000000u);
    return it == physical_blocks.end() ? cpu.stop(cpu.eip, "Size of unknown Xbox contiguous allocation") : it->second.size;
}

uint32_t XboxVirtualMemory::allocate(Cpu& cpu)
{
    const auto sp = cpu.r[4], base_ptr = cpu.rd32(sp + 4), size_ptr = cpu.rd32(sp + 12);
    const auto request = cpu.rd32(base_ptr), size = cpu.rd32(size_ptr);
    const auto flags = cpu.rd32(sp + 16), protection = cpu.rd32(sp + 20);
    // MEM_NOZERO permits unspecified initial contents. Fresh Windows pages are zeroed.
    constexpr uint32_t xbox_mem_nozero = 0x800000;
    if (cpu.rd32(sp + 8) || (flags & ~(MEM_RESERVE | MEM_COMMIT | xbox_mem_nozero)))
        return cpu.stop(cpu.eip, "Xbox virtual allocation flags or ZeroBits");
    if (!size || !(flags & (MEM_RESERVE | MEM_COMMIT))) return invalid;
    if (protection != PAGE_READWRITE && protection != PAGE_READONLY && protection != PAGE_NOACCESS)
        return cpu.stop(cpu.eip, "Xbox virtual allocation protection");
    const bool reserve = (flags & MEM_RESERVE) || !request;
    auto base = request & ~((reserve ? granularity : page) - 1);
    const uint64_t length = align_up(uint64_t(request - base) + size, page);
    if (length > limit - first) return no_memory;
    if (!request)
    {
        base = first;
        for (const auto& [start, bytes] : reservations)
        {
            if (uint64_t(base) + length <= start) break;
            base = static_cast<uint32_t>(align_up(uint64_t(start) + bytes, granularity));
        }
    }
    const uint64_t end = uint64_t(base) + length;
    if (base < first || end > limit) return request ? conflict : no_memory;
    auto next = reservations.upper_bound(base);
    auto previous = next == reservations.begin() ? reservations.end() : std::prev(next);
    const uint32_t previous_end = previous == reservations.end() ? 0 : previous->first + previous->second;
    if (reserve)
    {
        if (base < previous_end || (next != reservations.end() && end > next->first)) return conflict;
    }
    else if (end > previous_end) return conflict;
    if ((flags & MEM_COMMIT) && !host_commit(cpu.host(base), length, protection))
        return no_memory;
    if (reserve) reservations.emplace(base, static_cast<uint32_t>(length));
    cpu.wr32(base_ptr, base);
    cpu.wr32(size_ptr, static_cast<uint32_t>(length));
    return 0;
}

uint32_t XboxVirtualMemory::free_region(Cpu& cpu)
{
    const auto sp = cpu.r[4], base_ptr = cpu.rd32(sp + 4), size_ptr = cpu.rd32(sp + 8);
    const auto addr = cpu.rd32(base_ptr), size = cpu.rd32(size_ptr), flags = cpu.rd32(sp + 12);
    auto it = reservations.upper_bound(addr);
    if (it == reservations.begin()) return 0xc00000a0; // STATUS_MEMORY_NOT_ALLOCATED
    --it;
    if (addr >= it->first + it->second) return 0xc00000a0;
    if (flags != MEM_RELEASE && flags != MEM_DECOMMIT) return invalid;
    if (flags == MEM_RELEASE && (it->first != addr || size)) return invalid;
    if (!size && addr != it->first) return invalid;
    const auto base = addr & ~(page - 1);
    const uint64_t length = size ? align_up(uint64_t(addr - base) + size, page) : it->second;
    if (uint64_t(base) + length > it->first + it->second) return conflict;
    // The outer host reservation owns the entire guest address space.
    if (!host_decommit(cpu.host(base), length)) return invalid;
    if (flags == MEM_RELEASE) reservations.erase(it);
    cpu.wr32(base_ptr, base);
    cpu.wr32(size_ptr, static_cast<uint32_t>(length));
    return 0;
}

uint64_t XboxVirtualMemory::free_physical_range(uint32_t low, uint64_t end, uint64_t length, uint32_t alignment) const
{
    // Keep the 24-bit DMA aperture available for XAPI's constrained requests.
    // Fall back to it when the caller can use either bank and upper RAM is full.
    constexpr uint32_t dma_end = 1u << 24;
    if (low < dma_end && end > dma_end)
    {
        const auto upper = free_physical_range(dma_end, end, length, alignment);
        if (upper + length <= end) return upper;
    }
    auto pos = align_up((std::max)(low, uint32_t(1) << 20), alignment);
    for (const auto& [start, block] : physical_blocks)
    {
        if (pos + length <= start) break;
        if (pos < uint64_t(start) + block.size) pos = align_up(uint64_t(start) + block.size, alignment);
    }
    return pos;
}

uint32_t XboxVirtualMemory::allocate_contiguous(Cpu& cpu)
{
    const auto sp = cpu.r[4], bytes = cpu.rd32(sp + 4);
    const auto low = cpu.rd32(sp + 8), high = cpu.rd32(sp + 12), requested_align = cpu.rd32(sp + 16);
    const auto protect = cpu.rd32(sp + 20);
    if ((protect & ~(PAGE_WRITECOMBINE | PAGE_NOCACHE)) != PAGE_READWRITE)
        return cpu.stop(cpu.eip, "Xbox contiguous allocation protection");
    return allocate_contiguous(cpu, bytes, low, high, requested_align);
}

uint32_t XboxVirtualMemory::allocate_contiguous(Cpu& cpu, uint32_t bytes, uint32_t low, uint32_t high, uint32_t requested_align)
{
    const auto alignment = (std::max)(page, requested_align);
    if (!bytes || (alignment & (alignment - 1))) return 0;
    const auto length = align_up(bytes, page);
    // Physical pages backing host resources in the title's 64 MiB retail RAM
    // profile. DMA clients use the low address; CPU access uses the direct map.
    const uint64_t end = (std::min)(uint64_t(high) + 1, uint64_t(64) << 20);
    const auto pos = free_physical_range(low, end, length, alignment);
    if (pos + length > end) return 0;
    const auto address = 0x80000000u | static_cast<uint32_t>(pos);
    if (!host_commit(cpu.host(address), length, PAGE_READWRITE)) return 0;
    physical_blocks.emplace(static_cast<uint32_t>(pos), PhysicalBlock{address, static_cast<uint32_t>(length)});
    return address;
}

uint32_t XboxVirtualMemory::physical_address(Cpu& cpu, uint32_t address) const
{
    const auto locked = locked_pages.find(address & ~(page - 1));
    if (locked != locked_pages.end()) return locked->second.physical + (address & (page - 1));
    const auto physical = address - 0x80000000u;
    auto it = physical_blocks.upper_bound(physical);
    if (it != physical_blocks.begin())
    {
        --it;
        if (physical - it->first < it->second.size) return physical;
    }
    return cpu.stop(cpu.eip, "Physical address of unmapped Xbox memory");
}

bool XboxVirtualMemory::try_dma_address(uint32_t physical, uint32_t length, uint32_t& guest_address, uint32_t* remaining) const
{
    auto block = physical_blocks.upper_bound(physical);
    if (block == physical_blocks.begin()) return false;
    --block;
    if (uint64_t(physical) + length > uint64_t(block->first) + block->second.size) return false;
    if (remaining) *remaining = block->second.size - (physical - block->first);
    guest_address = block->second.guest_base + (physical - block->first);
    return true;
}

uint32_t XboxVirtualMemory::dma_address(Cpu& cpu, uint32_t physical, uint32_t length, uint32_t* remaining) const
{
    auto block = physical_blocks.upper_bound(physical);
    if (block == physical_blocks.begin()) return cpu.stop(cpu.eip, "Unmapped Xbox DMA address");
    --block;
    if (uint64_t(physical) + length > uint64_t(block->first) + block->second.size)
        return cpu.stop(cpu.eip, "Xbox DMA outside backing allocation");
    if (remaining) *remaining = block->second.size - (physical - block->first);
    return block->second.guest_base + (physical - block->first);
}

void XboxVirtualMemory::lock_pages(Cpu& cpu, uint32_t address, uint32_t bytes, bool unlock)
{
    const uint64_t end = uint64_t(address) + bytes;
    if (end > (uint64_t(1) << 32)) cpu.stop(cpu.eip, "Xbox DMA range wraps");
    for (uint64_t p = address & ~(page - 1); bytes && p < end; p += page)
    {
        const auto base = uint32_t(p);
        auto it = locked_pages.find(base);
        if (unlock)
        {
            if (it == locked_pages.end()) cpu.stop(cpu.eip, "Unbalanced Xbox DMA page unlock");
            if (--it->second.references) continue;
#ifdef _WIN32
            if (!VirtualUnlock(cpu.host(base), page)) cpu.stop(cpu.eip, "Cannot unlock Xbox DMA page");
#endif
            if (base != 0x80000000u + it->second.physical)
            {
                physical_blocks.erase(it->second.physical);
                ++dma_revision;
            }
            locked_pages.erase(it);
        }
        else if (it != locked_pages.end()) ++it->second.references;
        else
        {
            const bool direct = base >= 0x80000000u && base < 0x84000000u;
            const auto physical = direct ? physical_address(cpu, base) : free_physical_range(0, 64u << 20, page, page);
            if (physical + page > (64u << 20))
                cpu.stop(cpu.eip, "Cannot pin Xbox DMA page");
#ifdef _WIN32
            if (!VirtualLock(cpu.host(base), page))
                cpu.stop(cpu.eip, "Cannot pin Xbox DMA page");
#endif
            if (!direct) physical_blocks.emplace(uint32_t(physical), PhysicalBlock{base, page});
            locked_pages.emplace(base, LockedPage{uint32_t(physical), 1});
        }
    }
}

void XboxVirtualMemory::free_contiguous(Cpu& cpu, uint32_t address)
{
    auto it = physical_blocks.find(address - 0x80000000u);
    if (it == physical_blocks.end() || it->second.guest_base != address)
    {
        cpu.stop(cpu.eip, "Release of unknown Xbox contiguous memory");
        return;
    }
    xbox_discard_guest_memory(address, it->second.size);
    if (!host_decommit(cpu.host(address), it->second.size))
        cpu.stop(cpu.eip, "Release of unknown Xbox contiguous memory");
    else
    {
        physical_blocks.erase(it);
        ++dma_revision;
    }
}

namespace
{
thread_local void* g_memory_hook_ctx = nullptr;
thread_local GuestMemoryPrepareFn g_memory_prepare = nullptr;
thread_local GuestMemoryDiscardFn g_memory_discard = nullptr;
}

void xbox_set_guest_memory_hooks(void* ctx, GuestMemoryPrepareFn prepare, GuestMemoryDiscardFn discard)
{
    g_memory_hook_ctx = ctx;
    g_memory_prepare = prepare;
    g_memory_discard = discard;
}

void xbox_prepare_guest_memory(Cpu& cpu, uint32_t address, uint32_t bytes, bool write)
{
    if (g_memory_prepare && bytes) g_memory_prepare(g_memory_hook_ctx, cpu, address, bytes, write);
}

void xbox_discard_guest_memory(uint32_t address, uint32_t bytes)
{
    if (g_memory_discard && bytes) g_memory_discard(g_memory_hook_ctx, address, bytes);
}
