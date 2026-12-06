#pragma once

#include "cpu.h"
#include "xbox/dispatch.h"
#include <atomic>
#include <cstdint>
#include <iosfwd>
#include <map>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>
#else
#include <csetjmp>
#include <csignal>
#endif

class XboxGraphics;

namespace xbox_runtime
{
struct GuestFault
{
    uint32_t address = 0;
    bool write = false;
};

// RtlUnwind calls the guest's registered termination handlers. Each handler
// can run translated destructors and platform imports through the normal loop.
constexpr uint32_t unwind_return = 0xffffffdc;

struct UnwindFrame
{
    Cpu caller;
    uint32_t registration = 0;
};

using ThreadUnwinds = std::map<uint32_t, UnwindFrame>;

void unwind_frame(Cpu& c, ThreadUnwinds& active);

[[noreturn]] void report_guest_fault(const std::vector<PageFunction>& pages, Cpu& cpu, const GuestFault& fault);

class CpuSampler
{
public:
    void start(const Cpu* cpu, const char* output_path);
    ~CpuSampler();

private:
#ifdef _WIN32
    HANDLE thread = nullptr;
    std::atomic_bool stop{false};
    std::thread worker;
#endif
};

class GuestMemoryHookGuard
{
public:
    GuestMemoryHookGuard(XboxGraphics* graphics, std::ostream* log, uint8_t* mem);
    ~GuestMemoryHookGuard();
    GuestMemoryHookGuard(const GuestMemoryHookGuard&) = delete;
    GuestMemoryHookGuard& operator=(const GuestMemoryHookGuard&) = delete;

private:
    struct HookContext
    {
        XboxGraphics* graphics = nullptr;
        std::ostream* log = nullptr;
    };
    HookContext context_{};
#ifdef _WIN32
    PVOID veh_ = nullptr;
#endif
};

#ifdef _WIN32
int guest_memory_fault(EXCEPTION_POINTERS* exception, Cpu& cpu, GuestFault& fault,
                       XboxGraphics* graphics = nullptr, std::ostream* log = nullptr);
#else
constexpr uint32_t REG_BINARY = 3u;
constexpr uint32_t REG_DWORD = 4u;

uint64_t posix_filetime_now();
uint32_t posix_ntstatus_to_dos_error(uint32_t status);
void posix_time_to_time_fields(uint64_t filetime, int16_t fields[8]);

struct ThreadFaultScope
{
    bool active = false;
    Cpu* cpu = nullptr;
    XboxGraphics* graphics = nullptr;
    std::ostream* log = nullptr;
    GuestFault fault{};
    sigjmp_buf env{};
};

ThreadFaultScope& thread_fault_scope();
XboxGraphics* posix_active_graphics();
#endif
}
