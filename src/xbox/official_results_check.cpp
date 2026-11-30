#include "xbox/dispatch.h"
#include "xbox/runtime.h"
#include <algorithm>
#include <ostream>
#include <stdexcept>
#include <string>

void verify_official_results(Cpu& image, const std::vector<PageFunction>& pages, uint32_t stack_top, std::ostream& log)
{
    std::vector<uint8_t> outcomes;
    const auto object = stack_top - 0x1000;
    auto finish = [&](uint32_t event, uint8_t license, uint8_t previous, uint8_t rank, uint8_t expected, bool ending)
    {
        Cpu guest;
        guest.mem = image.mem;
        guest.fs_base = stack_top - 0x2000;
        guest.wr32(guest.fs_base, UINT32_MAX);
        guest.r[4] = stack_top - 0x3000;
        guest.r[1] = object;
        std::memset(guest.host(object), 0, 0x100);
        guest.wr32(object + 12, object + 0x80);
        std::memset(guest.host(0x4e4328), 0, 0x4e4488 - 0x4e4328);
        std::memset(guest.host(0x430780), 0xff, 52); // empty car and goods notice queues
        std::memset(guest.host(0x59cefc), 0, 3);
        guest.wr32(0x4e4320, 60);
        guest.wr8(0x4e4332, license);
        const auto records = license == 6 ? 0x4e4373 : 0x4e4333;
        if (license == 6 && event == 18) std::memset(guest.host(records), 1, 18);
        guest.wr8(records + event, previous);
        guest.wr32(0x5236e4, event);
        guest.wr32(0x52327c, rank - 1);
        guest.push32(0xfffffff0);
        guest.eip = 0x128e40;
        for (unsigned batch = 0; guest.eip != 0xfffffff0; ++batch)
        {
            if (batch == 10000) throw std::runtime_error("Official result exceeded its dispatch limit");
            guest.eip = run_page(pages, guest);
        }
        auto record = [&](uint32_t address, size_t count) {
            outcomes.insert(outcomes.end(), guest.host(address), guest.host(address) + count);
        };
        record(0x4e4328, 0x160); // career records
        record(0x430780, 52);    // car and goods award queues
        record(0x59cefc, 3);     // notification flags
        record(object + 0x28, 4);
        if (guest.rd8(records + event) != expected || guest.rd32(object + 0x28) != uint32_t(ending) ||
            guest.r[4] != stack_top - 0x3000)
            throw std::runtime_error("Translated result mismatch for license " + std::to_string(license) +
                ", event " + std::to_string(event) + ", rank " + std::to_string(rank));
    };
    uint8_t normal_license = 0;
    for (uint32_t event = 0; event < 19; ++event)
    {
        if (event == image.rd32(0x439e70 + 4 * (normal_license + 1))) ++normal_license;
        for (uint8_t rank = 1; rank <= 3; ++rank)
        {
            finish(event, normal_license, 0, rank, rank, false);
            finish(event, 6, 0, rank, rank, event == 18 && rank == 1);
        }
    }
    finish(18, 6, 1, 1, 1, false);
    finish(18, 6, 2, 1, 1, true);
    const auto digest = sha256(outcomes);
    if (digest != "54806131c1cefaea50eaa8d1674bd404f2bc0abb0e1e7477b2057442bc868bd5")
        throw std::runtime_error("Compiled career records, prize queues or notices differ from original: " + digest);
    log << "38 Official Events: 114 translated podium results, repeat and improved Champion-final wins passed.\n";
}
