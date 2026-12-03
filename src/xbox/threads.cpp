#include "xbox/threads.h"
#include "xbox/runtime.h"
#ifdef _WIN32
#include <windows.h>
#include <winternl.h>
#else
#include <sys/mman.h>
#endif
#include <algorithm>
#include <format>
#include <ostream>

namespace
{
constexpr uint32_t apc_return = 0xffffffc0;
constexpr uint32_t delay_object = 0xffffffb0;
int64_t wait_deadline(Cpu& cpu, uint32_t timeout)
{
    if (!timeout) return INT64_MAX;
    const auto interval = int64_t(cpu.rd64(timeout));
    return xbox_deadline_100ns(interval);
}

#ifndef _WIN32
uint32_t ntstatus_to_dos_error(uint32_t status)
{
    switch (status)
    {
    case 0x00000000u: return 0;
    case 0xc0000008u: return 6;   // ERROR_INVALID_HANDLE
    case 0xc000000du: return 87;  // ERROR_INVALID_PARAMETER
    case 0xc000000fu: return 2;   // ERROR_FILE_NOT_FOUND
    case 0xc0000011u: return 38;  // ERROR_HANDLE_EOF
    case 0xc0000017u: return 8;   // ERROR_NOT_ENOUGH_MEMORY
    case 0xc0000022u: return 5;   // ERROR_ACCESS_DENIED
    case 0xc0000034u: return 2;   // ERROR_FILE_NOT_FOUND
    case 0xc0000035u: return 183; // ERROR_ALREADY_EXISTS
    case 0xc000003au: return 3;   // ERROR_PATH_NOT_FOUND
    case 0xc00000a2u: return 19;  // ERROR_WRITE_PROTECT
    case 0xc00000bau: return 5;   // ERROR_ACCESS_DENIED
    case 0xc0000103u: return 267; // ERROR_DIRECTORY
    case 0x80000006u: return 18;  // ERROR_NO_MORE_FILES
    default: return 31;           // ERROR_GEN_FAILURE
    }
}
#endif
}

void XboxThreads::queue_io_apc(uint32_t callback, uint32_t status_block)
{
    threads.at(current).io_apcs.push_back({callback, status_block});
}

bool XboxThreads::dispatch_apc(Cpu& cpu)
{
    auto& thread = threads.at(current);
    if (thread.io_apcs.empty()) return false;
    const auto apc = thread.io_apcs.front();
    thread.io_apcs.pop_front();
    cpu.r[0] = 0xc0; // STATUS_USER_APC on return from the alertable wait
    thread.apc_returns.push_back(cpu);
    const auto status = static_cast<int32_t>(cpu.rd32(apc.status_block));
#ifdef _WIN32
    static const auto error_code = reinterpret_cast<decltype(&RtlNtStatusToDosError)>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError"));
    const uint32_t dos_err = status < 0 ? error_code(static_cast<NTSTATUS>(status)) : 0;
#else
    const uint32_t dos_err = status < 0 ? ntstatus_to_dos_error(static_cast<uint32_t>(status)) : 0;
#endif
    cpu.push32(apc.status_block);
    cpu.push32(status < 0 ? 0 : cpu.rd32(apc.status_block + 4));
    cpu.push32(dos_err);
    cpu.push32(apc_return);
    cpu.eip = apc.callback;
    return true;
}

void XboxThreads::reap(Cpu& cpu, uint32_t id)
{
    auto it = threads.find(id);
    if (it != threads.end() && it->second.ended && !it->second.open && !it->second.references)
    {
        auto& t = it->second;
#ifdef _WIN32
        const bool ok = VirtualFree(cpu.host(t.base), t.top + 0x2000 - t.base, MEM_DECOMMIT) != 0;
#else
        const bool ok = mmap(cpu.host(t.base), t.top + 0x2000 - t.base, PROT_NONE,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) != MAP_FAILED;
#endif
        if (!ok)
            throw std::runtime_error("Cannot release Xbox thread memory");
        threads.erase(it);
    }
}

bool XboxThreads::close(Cpu& cpu, uint32_t handle)
{
    if (events.erase(handle)) return true;
    const auto it = threads.find(handle);
    if (it == threads.end() || !it->second.open) return false;
    it->second.open = false;
    reap(cpu, handle);
    return true;
}

void XboxThreads::wait(Cpu& cpu, uint32_t object)
{
    auto& thread = threads.at(current);
    thread.context = cpu;
    thread.wait_object = object;
    cpu.eip = idle_pc;
}

void XboxThreads::make_ready(uint32_t id)
{
    for (auto& [tid, thread] : threads)
        thread.yielded_idle = false;
    idle_yield_requested = false;
    ready.push_back(id);
    ready_changed = true;
}

bool XboxThreads::signal(uint32_t object, bool single)
{
    bool woke = false;
    for (auto& [id, thread] : threads)
        if (thread.wait_object == object)
        {
            thread.wait_object = 0;
            thread.deadline = INT64_MAX;
            if (!thread.suspended) make_ready(id);
            woke = true;
            if (single) break;
        }
    return woke;
}

bool XboxThreads::set_event(uint32_t handle, bool signaled)
{
    const auto it = events.find(handle);
    if (it == events.end()) return false;
    auto& event = it->second;
    const bool woke = signaled && signal(handle, event.automatic);
    event.signaled = signaled && (!event.automatic || !woke);
    return true;
}

bool XboxThreads::schedule(Cpu& cpu, int64_t now, bool interrupt)
{
    if (interrupt) return true;
    if (cpu.eip == apc_return)
    {
        auto& returns = threads.at(current).apc_returns;
        cpu = returns.back();
        returns.pop_back();
        dispatch_apc(cpu);
    }
    if (now >= next_timeout)
    {
        next_timeout = INT64_MAX;
        for (auto& [id, thread] : threads)
        {
            if (thread.deadline <= now)
            {
                thread.context.r[0] = thread.wait_object == delay_object ? 0 : 0x102;
                thread.wait_object = 0;
                thread.deadline = INT64_MAX;
                if (!thread.suspended) make_ready(id);
            }
            next_timeout = (std::min)(next_timeout, thread.deadline);
        }
    }
    const bool running = cpu.eip != exit_pc && cpu.eip != idle_pc;
    // The kernel charges the running thread at millisecond clock interrupts.
    const auto tick = now - now % 10000;
    if (cpu.eip == exit_pc)
    {
        if (current)
        {
            auto& t = threads.at(current);
            t.ended = true;
            cpu.wr32(t.top + 0x1004, 1); // dispatcher header signal state
            signal(current);
            reap(cpu, current);
        }
        if (ready.empty())
        {
            for (const auto& item : threads)
                if (item.second.wait_object)
                {
                    cpu = item.second.context;
                    cpu.eip = idle_pc;
                    return true;
                }
            for (const auto& item : threads)
                if (!item.second.ended) cpu.stop(cpu.eip, "All Xbox threads suspended");
            return false;
        }
    }
    else if (cpu.eip == idle_pc)
    {
        if (ready.empty()) return true;
    }
    else
    {
        if (!current) return true;
        if (ready.empty())
        {
            if (now >= slice_end)
                slice_end += ((now - slice_end) / quantum_100ns + 1) * quantum_100ns;
            return true;
        }
        if ((!ready_changed && !yield_requested && now < slice_end) ||
            cpu.rd8(cpu.fs_base + 0x24) >= 2)
            return true;
    }
    // NtYieldExecution selects another ready thread before requeueing its caller.
    const auto selected = std::max_element(ready.begin(), ready.end(), [&](auto a, auto b) {
        return threads.at(a).priority < threads.at(b).priority;
    });
    const auto next = *selected;
    auto& incoming = threads.at(next);
    ready_changed = false;
    if (running)
    {
        auto& outgoing = threads.at(current);
        const bool expired = now >= slice_end;
        if (!yield_requested && (incoming.priority < outgoing.priority ||
                                 (incoming.priority == outgoing.priority && !expired)))
        {
            if (expired) slice_end = tick + quantum_100ns;
            return true;
        }
        outgoing.context = cpu;
        // A higher-priority wake interrupts the current quantum. Keep the
        // interrupted thread ahead of its equal-priority peers on return.
        const bool preempted = !yield_requested && !expired;
        outgoing.remaining_quantum = preempted ? slice_end - tick : quantum_100ns;
        ready.erase(selected);
        if (preempted) ready.push_front(current);
        else ready.push_back(current);
    }
    else ready.erase(selected);
    current = next;
    cpu = incoming.context;
    slice_end = tick + incoming.remaining_quantum;
    incoming.remaining_quantum = quantum_100ns;
    yield_requested = false;
    return true;
}

bool XboxThreads::dispatch(Cpu& c, uint32_t import, std::ostream& log)
{
    const auto sp = c.r[4];
    if (import == 0x80000063) // KeDelayExecutionThread
    {
        const bool alertable = c.rd8(sp + 8) != 0;
        const auto deadline = wait_deadline(c, c.rd32(sp + 12));
        c.eip = c.pop32();
        c.r[4] += 12;
        c.r[0] = 0;
        if (alertable && dispatch_apc(c)) return true;
        if (deadline)
        {
            wait(c, delay_object);
            threads.at(current).deadline = deadline;
            next_timeout = (std::min)(next_timeout, deadline);
        }
        else slice_end = 0;
        return true;
    }
    if (import == 0x80000115 || import == 0x80000126) // RtlEnter/LeaveCriticalSection
    {
        const auto section = c.rd32(sp + 4), thread = c.rd32(c.fs_base + 0x28);
        const auto locks = c.rd32(section + 16), depth = c.rd32(section + 20);
        const auto owner = c.rd32(section + 24);
        c.eip = c.pop32();
        c.r[4] += 4;
        if (import == 0x80000115)
        {
            c.wr32(section + 16, locks + 1);
            if (locks != UINT32_MAX && owner != thread)
            {
                critical_waiters[section].push_back(current);
                wait(c, section);
            }
            else
            {
                c.wr32(section + 20, depth + 1);
                c.wr32(section + 24, thread);
            }
        }
        else
        {
            if (!depth || owner != thread) c.stop(c.eip, "Xbox critical section release by invalid owner");
            c.wr32(section + 16, locks - 1);
            c.wr32(section + 20, depth - 1);
            if (depth > 1) return true;
            c.wr32(section + 24, 0);
            if (locks)
            {
                auto entry = critical_waiters.find(section);
                if (entry == critical_waiters.end()) c.stop(c.eip, "Xbox critical section waiter missing");
                const auto id = entry->second.front();
                entry->second.pop_front();
                if (entry->second.empty()) critical_waiters.erase(entry);
                auto& next = threads.at(id);
                next.wait_object = 0;
                c.wr32(section + 20, 1);
                c.wr32(section + 24, c.rd32(next.context.fs_base + 0x28));
                if (!next.suspended) make_ready(id);
            }
        }
        return true;
    }
    if (import == 0x800000ea || import == 0x800000e9) // NtWaitForSingleObject[Ex]
    {
        const bool extended = import == 0x800000ea;
        const auto handle = c.rd32(sp + 4);
        const auto event = events.find(handle);
        const auto thread = threads.find(handle);
        if (event == events.end() && (thread == threads.end() || !thread->second.open))
        {
            if (!handle || (handle >= 0x50000000 && handle < next_id) ||
                (handle >= 0x51000000 && handle < next_event))
            {
                c.r[0] = 0xc0000008; // STATUS_INVALID_HANDLE for a null or closed guest handle.
                c.eip = c.pop32();
                c.r[4] += extended ? 16 : 12;
                return true;
            }
            log << std::format("Xbox wait on unrecognized handle 0x{:08x} from 0x{:08x}.\n", handle, c.rd32(sp));
            return false;
        }
        const bool alertable = c.rd8(sp + (extended ? 12 : 8)) != 0;
        const auto timeout = c.rd32(sp + (extended ? 16 : 12));
        c.eip = c.pop32();
        c.r[4] += extended ? 16 : 12;
        c.r[0] = 0;
        if (alertable && dispatch_apc(c)) return true;
        if (event != events.end() && event->second.signaled)
        {
            if (event->second.automatic) event->second.signaled = false;
            return true;
        }
        if (thread != threads.end() && thread->second.ended) return true;
        const auto deadline = wait_deadline(c, timeout);
        if (!deadline) { c.r[0] = 0x102; return true; }
        wait(c, handle);
        threads.at(current).deadline = deadline;
        next_timeout = (std::min)(next_timeout, deadline);
        return true;
    }
    if (import == 0x800000bd) // NtCreateEvent
    {
        const auto type = c.rd32(sp + 12);
        if (c.rd32(sp + 8) || type > 1) c.stop(c.eip, "Xbox named event or event type");
        const auto handle = next_event;
        next_event += 4;
        events.emplace(handle, Event{type == 1, c.rd8(sp + 16) != 0});
        c.wr32(c.rd32(sp + 4), handle);
        c.r[0] = 0;
        c.eip = c.pop32();
        c.r[4] += 16;
        return true;
    }
    if (import == 0x800000e1 || import == 0x800000ba) // NtSetEvent / NtClearEvent
    {
        const auto handle = c.rd32(sp + 4);
        const auto it = events.find(handle);
        if (it == events.end())
        {
            if (handle && handle != UINT32_MAX && !(handle >= 0x51000000 && handle < next_event))
            {
                log << "Unrecognized event handle 0x" << std::hex << handle << std::dec << '\n' << std::flush;
                return false;
            }
            c.r[0] = 0xc0000008; // STATUS_INVALID_HANDLE: null, invalid sentinel or closed event.
            c.eip = c.pop32();
            c.r[4] += import == 0x800000e1 ? 8 : 4;
            return true;
        }
        auto& event = it->second;
        if (import == 0x800000e1)
        {
            if (const auto out = c.rd32(sp + 8)) c.wr32(out, event.signaled);
        }
        set_event(handle, import == 0x800000e1);
        c.r[0] = 0;
        c.eip = c.pop32();
        c.r[4] += import == 0x800000e1 ? 8 : 4;
        return true;
    }
    if (import == 0x800000ff) // PsCreateSystemThreadEx
    {
        const uint32_t requested = c.rd32(sp + 12), tls = c.rd32(sp + 16);
        const auto suspended = c.rd8(sp + 32);
        const auto start = c.rd32(sp + 24), wrapper = c.rd32(sp + 40);
        if (c.rd32(sp + 8) || c.rd8(sp + 36) || wrapper != 0x189912)
            c.stop(c.eip, "Xbox thread extension, debugger or wrapper");
        if (!requested || requested > 0x1000000 || tls + uint64_t(16) > requested)
            c.stop(c.eip, "Unsupported Xbox thread stack or TLS size");
        const auto size = (requested + 4095) & ~4095u;
        // Keep distinct stack, PCR and KTHREAD storage for each live thread.
        uint32_t top = 0x3f000000;
        for (;;)
        {
            const auto base = top - size;
            auto clash = std::find_if(threads.begin(), threads.end(), [&](const auto& entry) {
                const auto& t = entry.second;
                return base < t.top + 0x3000 && top + 0x3000 > t.base;
            });
            if (clash == threads.end()) break;
            top = clash->second.base - 0x3000;
        }
        const auto base = top - size, kthread = top + 0x1000;
#ifdef _WIN32
        const bool allocated = base >= 0x30000000 && VirtualAlloc(c.host(base), size + 0x2000, MEM_COMMIT, PAGE_READWRITE);
#else
        const bool allocated = base >= 0x30000000 && mprotect(c.host(base), size + 0x2000, PROT_READ | PROT_WRITE) == 0;
#endif
        if (!allocated)
            throw std::runtime_error("Cannot allocate guest thread stack");
        const auto id = next_id;
        next_id += 4;
        Cpu child;
        child.mem = c.mem;
        child.fs_base = top;
        child.eip = wrapper;
        child.wr32(top, UINT32_MAX);
        child.wr32(top + 4, top);
        child.wr32(top + 8, base);
        child.wr32(top + 0x1c, top);
        child.wr32(top + 0x20, top + 0x28);
        child.wr32(top + 0x28, kthread);
        child.wr8(kthread, 6); // ThreadObject
        child.wr32(kthread + 8, kthread + 8);
        child.wr32(kthread + 12, kthread + 8);
        child.wr32(kthread + 0x28, top - tls);
        child.r[4] = (top - tls) & ~15u;
        child.push32(c.rd32(sp + 28));
        child.push32(start);
        child.push32(exit_pc);
        threads.emplace(id, Thread{child, base, top, suspended});
        if (!suspended) make_ready(id);
        c.wr32(c.rd32(sp + 4), id);
        if (const auto out_id = c.rd32(sp + 20)) c.wr32(out_id, id);
        log << std::format("Created Xbox thread 0x{:08x} for 0x{:08x}: stack 0x{:x}, TLS 0x{:x}, suspended {}.\n",
                           id, start, requested, tls, suspended) << std::flush;
        c.r[0] = 0;
        c.eip = c.pop32();
        c.r[4] += 40;
        return true;
    }
    if (import == 0x800000f6) // ObReferenceObjectByHandle
    {
        auto handle = c.rd32(sp + 4);
        if (handle == 0xfffffffeu) handle = current;
        const auto it = threads.find(handle);
        const auto type = c.rd32(sp + 8);
        if (type && type != c.rd32(0x29a760)) return false;
        c.r[0] = 0xc0000008;
        if (it != threads.end() && (it->second.open || c.rd32(sp + 4) == 0xfffffffeu))
        {
            ++it->second.references;
            c.wr32(c.rd32(sp + 12), it->second.top + 0x1000);
            c.r[0] = 0;
        }
        c.eip = c.pop32();
        c.r[4] += 12;
        return true;
    }
    if (import == 0x800000fa || import == 0x8000007c || import == 0x8000008f || import == 0x80000090)
    {
        const auto address = import == 0x800000fa ? c.r[1] : c.rd32(sp + 4);
        const auto it = std::find_if(threads.begin(), threads.end(), [&](const auto& item) {
            return item.second.top + 0x1000 == address;
        });
        if (it == threads.end()) return false;
        if (import == 0x800000fa) // ObfDereferenceObject (fastcall)
        {
            if (!it->second.references) c.stop(c.eip, "Unbalanced Xbox thread reference");
            --it->second.references;
            reap(c, it->first);
            c.eip = c.pop32();
        }
        else if (import == 0x80000090) // KeSetDisableBoostThread
        {
            c.r[0] = it->second.disable_boost;
            it->second.disable_boost = c.rd8(sp + 8) != 0;
            c.eip = c.pop32();
            c.r[4] += 8;
        }
        else if (import == 0x8000007c) // KeQueryBasePriorityThread
        {
            c.r[0] = uint32_t(it->second.base_increment);
            c.eip = c.pop32();
            c.r[4] += 4;
        }
        else // KeSetBasePriorityThread
        {
            const auto increment = int32_t(c.rd32(sp + 8));
            c.r[0] = uint32_t(it->second.base_increment);
            it->second.priority = 8 + std::clamp(increment, -7, 7);
            it->second.base_increment = increment >= 16 ? 16 : increment <= -16 ? -16 : it->second.priority - 8;
            ready_changed = true;
            c.eip = c.pop32();
            c.r[4] += 8;
        }
        return true;
    }
    if (import == 0x800000ee) // NtYieldExecution
    {
        const bool had_ready = !ready.empty();
        c.r[0] = had_ready ? 0 : 0x40000024u;
        c.eip = c.pop32();
        if (auto it = threads.find(current); it != threads.end())
        {
            it->second.yielded_idle = true;
            bool all_yielded = true;
            for (uint32_t id : ready)
            {
                const auto r = threads.find(id);
                if (r == threads.end() || !r->second.yielded_idle)
                {
                    all_yielded = false;
                    break;
                }
            }
            if (all_yielded)
            {
                it->second.yielded_idle = false;
                for (uint32_t id : ready)
                    if (auto r = threads.find(id); r != threads.end()) r->second.yielded_idle = false;
                idle_yield_requested = true;
            }
        }
        yield_requested = had_ready;
        return true;
    }
    if (import == 0x80000102) // PsTerminateSystemThread
    {
        c.eip = exit_pc;
        return true;
    }
    if (import == 0x800000e0 || import == 0x800000e7) // NtResumeThread / NtSuspendThread
    {
        const auto handle = c.rd32(sp + 4);
        const bool self = handle == 0xfffffffe;
        auto it = threads.find(self ? current : handle);
        bool switch_out = false;
        c.r[0] = 0xc0000008;
        if (it != threads.end() && (self || it->second.open) && !it->second.ended)
        {
            auto& thread = it->second;
            const auto previous = thread.suspended;
            c.r[0] = 0;
            if (import == 0x800000e0)
            {
                if (previous && !--thread.suspended && !thread.wait_object) make_ready(it->first);
            }
            else if (previous == 127) c.r[0] = 0xc000004a;
            else
            {
                ++thread.suspended;
                std::erase(ready, it->first);
                switch_out = it->first == current;
            }
            const auto out = c.rd32(sp + 8);
            if (!c.r[0] && out) c.wr32(out, previous);
        }
        c.eip = c.pop32();
        c.r[4] += 8;
        if (switch_out)
        {
            it->second.context = c;
            c.eip = idle_pc;
        }
        return true;
    }
    return false;
}
