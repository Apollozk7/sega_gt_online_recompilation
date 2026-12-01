#pragma once
#include "cpu.h"
#include <deque>
#include <map>
#include <vector>
#include <iosfwd>

class XboxThreads
{
    // The title's process has 60 quantum units, charged 3 per 1 ms kernel tick.
    static constexpr int64_t quantum_100ns = 20 * 10000;
    struct IoApc { uint32_t callback, status_block; };
    struct Thread
    {
        Cpu context;
        uint32_t base, top;
        uint32_t suspended;
        int priority = 8;
        int base_increment = 0;
        unsigned references = 0;
        bool disable_boost = false;
        uint32_t wait_object = 0;
        int64_t deadline = INT64_MAX;
        bool open = true, ended = false;
        bool yielded_idle = false;
        std::deque<IoApc> io_apcs;
        std::vector<Cpu> apc_returns;
        int64_t remaining_quantum = quantum_100ns;
    };
    std::map<uint32_t, Thread> threads;
    std::map<uint32_t, std::deque<uint32_t>> critical_waiters;
    struct Event { bool automatic, signaled; };
    std::map<uint32_t, Event> events;
    uint32_t next_event = 0x51000000;
    std::deque<uint32_t> ready;
    uint32_t current = 0, next_id = 0x50000000;
    int64_t slice_end = 0;
    bool ready_changed = false;
    bool yield_requested = false;
    bool idle_yield_requested = false;
    int64_t next_timeout = INT64_MAX;
    void reap(Cpu& cpu, uint32_t id);
    void make_ready(uint32_t id);
    bool dispatch_apc(Cpu& cpu);
public:
    static constexpr uint32_t exit_pc = 0xfffffff0;
    static constexpr uint32_t idle_pc = 0xffffffd0;
    void wait(Cpu& cpu, uint32_t object);
    bool signal(uint32_t object, bool single = false);
    bool set_event(uint32_t handle, bool signaled);
    void queue_io_apc(uint32_t callback, uint32_t status_block);
    bool schedule(Cpu& cpu, int64_t now, bool interrupt);
    bool dispatch(Cpu& cpu, uint32_t import, std::ostream& log);
    bool close(Cpu& cpu, uint32_t handle);
    bool is_known_handle(uint32_t handle) const
    {
        return (handle >= 0x50000000u && handle < next_id && ((handle - 0x50000000u) & 3u) == 0) ||
               (handle >= 0x51000000u && handle < next_event && ((handle - 0x51000000u) & 3u) == 0);
    }
    bool has_ready() const { return !ready.empty(); }
    bool consume_idle_yield() { const bool v = idle_yield_requested; idle_yield_requested = false; return v; }
    int64_t next_timeout_100ns() const { return next_timeout; }
};
