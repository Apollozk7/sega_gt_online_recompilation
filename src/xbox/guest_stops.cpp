#include "cpu.h"
#include "xbox/runtime.h"
#include "app/package_paths.h"
#include <format>
#include <fstream>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <ctime>
#endif

uint32_t Cpu::stop(uint32_t pc, const char* instruction)
{
    throw std::runtime_error(std::format("{} at guest PC 0x{:08x} has no native implementation yet", instruction, pc));
}

uint32_t Cpu::unsupported(uint32_t pc, const char* instruction)
{
    return stop(pc, instruction);
}

uint32_t Cpu::untranslated(uint32_t pc)
{
    std::ofstream seeds(sgt::host::cache_directory() / "missing_seeds.txt", std::ios::app);
    seeds << std::format("{:08x}\n", pc);
    seeds.close();
    if (!seeds)
        throw std::runtime_error(std::format("Untranslated guest PC 0x{:08x}. Cannot write cache/missing_seeds.txt", pc));
    throw std::runtime_error(std::format("Untranslated guest PC 0x{:08x}", pc));
}

void x86_divide_error(Cpu&, uint32_t pc)
{
    throw std::runtime_error(std::format("Guest divide error at 0x{:08x}", pc));
}

void x86_cpuid(Cpu& c)
{
    // Retail Xbox Coppermine. The voice codec reads the feature and cache leaves.
    const auto leaf = c.r[0];
    c.r[1] = c.r[3] = 0;
    if (leaf == 0)
    {
        c.r[0] = 2;
        c.r[3] = 0x756e6547;
        c.r[2] = 0x49656e69;
        c.r[1] = 0x6c65746e;
    }
    else if (leaf == 1)
    {
        c.r[0] = 0x0000068a;
        c.r[2] = 0x0383f9ff;
    }
    else
    {
        c.r[0] = 0x03020101;
        c.r[2] = 0x0c040841;
    }
}
namespace
{
#ifdef _WIN32
thread_local int64_t clock_start;
thread_local int64_t clock_pause_start = 0;
thread_local bool clock_paused = false;
const uint64_t clock_frequency = [] {
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    return uint64_t(frequency.QuadPart);
}();

uint64_t counter_delta()
{
    if (clock_paused)
    {
        return uint64_t(clock_pause_start - clock_start);
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return uint64_t(now.QuadPart - clock_start);
}

uint64_t scale_ticks(uint64_t ticks, uint64_t units)
{
    return ticks / clock_frequency * units + ticks % clock_frequency * units / clock_frequency;
}
#else
thread_local uint64_t clock_start_ns = 0;
thread_local uint64_t clock_pause_start_ns = 0;
thread_local bool clock_paused = false;

uint64_t monotonic_ns()
{
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}

uint64_t realtime_filetime_100ns()
{
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    // 100ns ticks between 1601-01-01 and 1970-01-01.
    constexpr uint64_t epoch_bias = 116444736000000000ull;
    return epoch_bias + uint64_t(ts.tv_sec) * 10000000ull + uint64_t(ts.tv_nsec) / 100ull;
}
#endif
}

void reset_xbox_clock()
{
#ifdef _WIN32
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    clock_start = now.QuadPart;
    clock_paused = false;
#else
    clock_start_ns = monotonic_ns();
    clock_paused = false;
#endif
}

void pause_xbox_clock()
{
    if (clock_paused)
    {
        return;
    }
#ifdef _WIN32
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    clock_pause_start = now.QuadPart;
#else
    clock_pause_start_ns = monotonic_ns();
#endif
    clock_paused = true;
}

void resume_xbox_clock()
{
    if (!clock_paused)
    {
        return;
    }
#ifdef _WIN32
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    clock_start += (now.QuadPart - clock_pause_start);
#else
    clock_start_ns += (monotonic_ns() - clock_pause_start_ns);
#endif
    clock_paused = false;
}

uint64_t xbox_elapsed_ns()
{
#ifdef _WIN32
    const auto ticks = counter_delta();
    return clock_frequency == 10000000 ? ticks * 100 : scale_ticks(ticks, 1000000000);
#else
    const uint64_t now = clock_paused ? clock_pause_start_ns : monotonic_ns();
    return now - clock_start_ns;
#endif
}

int64_t xbox_deadline_100ns(int64_t interval)
{
    uint64_t delay = 0u - uint64_t(interval);
    if (interval >= 0)
    {
#ifdef _WIN32
        FILETIME ft;
        GetSystemTimePreciseAsFileTime(&ft);
        const uint64_t utc = (uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
#else
        const uint64_t utc = realtime_filetime_100ns();
#endif
        delay = uint64_t(interval) > utc ? uint64_t(interval) - utc : 0;
    }
    if (!delay) return 0;
    const auto now = xbox_uptime_100ns();
    return delay < uint64_t(INT64_MAX - now) ? now + int64_t(delay) : INT64_MAX;
}

int64_t xbox_uptime_100ns()
{
#ifdef _WIN32
    const auto ticks = counter_delta();
    return clock_frequency == 10000000 ? ticks : scale_ticks(ticks, 10000000);
#else
    return int64_t(xbox_elapsed_ns() / 100ull);
#endif
}

void x86_rdtsc(Cpu& c)
{
    // XAPI QueryPerformanceFrequency at 0x1868c5 returns this retail TSC rate.
    constexpr uint64_t frequency = 0x2bb5c755;
    const auto ns = xbox_elapsed_ns();
    const auto ticks = ns / 1000000000 * frequency + ns % 1000000000 * frequency / 1000000000;
    c.r[0] = uint32_t(ticks);
    c.r[2] = uint32_t(ticks >> 32);
}
