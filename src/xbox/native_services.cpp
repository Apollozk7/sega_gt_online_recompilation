#define NOMINMAX
#include "xbox/native_services.h"
#include "x86_ops.h"
#include <algorithm>
#include <array>
#include <iterator>
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#else
#include <cstdlib>
#include <sys/random.h>
#endif
#include "xbox/files.h"
#include "input/xbox_input.h"
#include "audio/xbox_audio.h"
#include "render/xbox_graphics.h"
#include "qol/xbox_qol.h"
#include "qol/greek_localization.h"

namespace
{
uint32_t mount_utility_drive(Cpu& cpu, XboxFiles& files, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    files.mount_utility(cpu.rd32(cpu.r[4] + 4) != 0);
    cpu.r[0] = 1;
    const auto caller = cpu.pop32();
    cpu.r[4] += 4;
    return caller;
}

uint32_t initialize_kernel_code_segment(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    // XAPI 0x18ce12 only changes CS when the kernel PE ends in an INIT
    // section. Platform services here are host functions with no guest INIT
    // section. The matching path at 0x18ce74 returns with no global writes.
    return cpu.pop32();
}

struct PlatformFunction
{
    uint32_t address;
    XboxPlatformService invoke;
};

uint32_t create_graphics_device(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput* input, XboxAudio&, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox device creation without SDL");
    return graphics->create_device(cpu, log);
}

uint32_t controller_service(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput* input, XboxAudio&, std::ostream& log)
{
    if (!input) return cpu.stop(cpu.eip, "Xbox controller request without SDL");
    return input->dispatch(cpu, log);
}

uint32_t initialize_audio(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio& audio, std::ostream& log)
{
    return audio.initialize(cpu, log);
}

uint32_t audio_buffer(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio& audio, std::ostream& log)
{
    return audio.buffer(cpu, log);
}

uint32_t audio_stream(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio& audio, std::ostream& log)
{
    return audio.stream(cpu, log);
}

uint32_t download_audio_effects(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio& audio, std::ostream& log)
{
    return audio.download_effects(cpu, log);
}

uint32_t effect_data(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio& audio, std::ostream& log)
{
    return audio.effect_data(cpu, log);
}

uint32_t set_mixbin_headroom(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio& audio, std::ostream&)
{
    return audio.set_headroom(cpu);
}

uint32_t lock_vertex_buffer(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream&)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox vertex buffer lock without graphics");
    return graphics->lock_vertex_buffer(cpu);
}

uint32_t finish_surface_lock(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream&)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox surface lock without graphics");
    return graphics->finish_surface_lock(cpu);
}

uint32_t wait_for_gpu(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox GPU wait without graphics");
    return graphics->wait_for_idle(cpu, log);
}

uint32_t configure_tile(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox GPU tile without graphics");
    return graphics->configure_tile(cpu, log);
}

uint32_t network_entropy(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const auto address = cpu.rd32(cpu.r[4] + 4), capacity = cpu.rd32(cpu.r[4] + 8);
#ifdef _WIN32
    if (capacity && BCryptGenRandom(nullptr, cpu.host(address), capacity, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
        throw std::runtime_error("Cannot obtain entropy for the Xbox network stack");
#else
    size_t got = 0;
    while (got < capacity)
    {
        const ssize_t n = getrandom(cpu.host(address) + got, capacity - got, 0);
        if (n < 0)
        {
            if (errno == EINTR) continue;
            throw std::runtime_error("Cannot obtain entropy for the Xbox network stack");
        }
        got += static_cast<size_t>(n);
    }
#endif
    cpu.r[0] = capacity;
    const auto caller = cpu.pop32();
    cpu.r[4] += 8;
    return caller;
}

uint32_t kick_off(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox GPU kick-off without graphics");
    return graphics->kick_off(cpu, log);
}

uint32_t read_gpu_completion(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox GPU completion read without graphics");
    return graphics->read_completion(cpu, log);
}

uint32_t set_vertex_streams(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);

uint32_t draw_indexed_vertices(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input, XboxAudio& audio, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox indexed draw without SDL");
    uint32_t next = graphics->draw_indexed_vertices(cpu, log);
    if (next == 0x210010)
    {
        cpu.eip = next;
        next = set_vertex_streams(cpu, files, graphics, input, audio, log);
        if (next == 0x20790d)
        {
            cpu.eip = next;
            next = graphics->draw_indexed_vertices(cpu, log);
        }
    }
    return next;
}

// Both SDK state writers release their locals with ADD ESP before RET n.
uint32_t finish_state_frame(Cpu& cpu, uint32_t locals, uint32_t arguments)
{
    const auto sp = cpu.r[4];
    const auto result = sp + locals;
    cpu.cf = result < sp;
    cpu.of = ((~(sp ^ locals) & (sp ^ result)) >> 31) != 0;
    cpu.af = ((sp ^ locals ^ result) & 16) != 0;
    cpu.zf = result == 0;
    cpu.sf = result >> 31;
    cpu.pf = parity(result);
    cpu.r[4] = result;
    const auto caller = cpu.pop32();
    cpu.r[4] += arguments;
    return caller;
}

uint32_t emit_light_colors(Cpu& cpu)
{
    // D3D writes ambient, diffuse and specular RGB in consecutive NV097 methods.
    cpu.push32(cpu.r[3]);
    auto sides = cpu.rd32(0x214f24);
    if (sides > 1) return 0x20f651;
    cpu.push32(cpu.r[5]);
    const auto light = cpu.rd32(cpu.r[4] + 12);
    cpu.push32(cpu.r[6]);
    cpu.push32(cpu.r[7]);
    const auto device = cpu.rd32(0x214f88);
    auto material = device + 0xf00;
    cpu.wr32(cpu.r[0], (light + 0x4820) << 7);
    for (;;)
    {
        constexpr unsigned source_offsets[] = {0x24, 4, 0x14};
        constexpr unsigned material_offsets[] = {0x10, 0, 0x20};
        for (unsigned group = 0; group < 3; ++group)
        {
            const bool copy = (cpu.r[2] & (0xcu << (2 * group))) != 0;
            for (unsigned component = 0; component < 3; ++component)
            {
                const auto source = cpu.r[1] + source_offsets[group] + 4 * component;
                const auto output = cpu.r[0] + 4 + 12 * group + 4 * component;
                if (copy) cpu.wr32(output, cpu.rd32(source));
                else
                {
                    const auto factor = material + material_offsets[group] + 4 * component;
                    const bool light_first = group == 1 && component == 0;
                    cpu.fpush(cpu.rdf32(light_first ? source : factor));
                    cpu.st(0) = cpu.fround(cpu.st(0) * cpu.rdf32(light_first ? factor : source));
                    cpu.wrf32(output, (float)cpu.st(0));
                    cpu.fpop();
                }
            }
        }
        cpu.r[0] += 40;
        if (!sides) break;
        --sides;
        cpu.wr32(cpu.r[0], (cpu.rd32(cpu.r[4] + 20) + 0x9030) << 6);
        cpu.r[2] >>= 8;
        material = device + 0xf44;
    }
    x86_compare_flags<4>(cpu, 0u, 0u);
    cpu.r[7] = cpu.pop32();
    cpu.r[6] = cpu.pop32();
    cpu.r[5] = cpu.pop32();
    cpu.r[3] = cpu.pop32();
    const auto caller = cpu.pop32();
    cpu.r[4] += 4;
    return caller;
}

uint32_t write_light_colors(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    return emit_light_colors(cpu);
}

// The fractional-power branch of the SDK coefficient calculation calls
// 0x20c3b0 with one float. The two saved status words select the reciprocal
// and scaling steps and remain visible in the caller's scratch stack.
void specular_exponential(Cpu& cpu)
{
    cpu.push32(cpu.r[5]);
    cpu.r[5] = cpu.r[4];
    cpu.r[4] -= 8;
    cpu.fpush(cpu.rdf32(cpu.r[5] + 8));
    cpu.r[1] &= 0xffff00ff;
    // FLDL2E loads the extended constant; FMULP rounds the product.
    cpu.st(0) = cpu.fround(1.442695040888963407359924681001892 * cpu.st(0));
    cpu.fpush(cpu.st(0));
    cpu.st(0) = fpu_round_int(cpu, cpu.st(0));
    fpu_compare(cpu, cpu.st(0), 0.0);
    cpu.wr16(cpu.r[5] - 8, cpu.get_fsw());
    std::swap(cpu.st(0), cpu.st(1));
    cpu.st(0) = cpu.fround(cpu.st(0) - cpu.st(1));
    fpu_compare(cpu, cpu.st(0), 0.0);
    cpu.wr16(cpu.r[5] - 4, cpu.get_fsw());
    cpu.st(0) = std::exp2(std::fabs(cpu.st(0))) - 1.0;
    cpu.fpush(1.0);
    cpu.st(1) = cpu.fround(cpu.st(0) + cpu.st(1));
    cpu.fpop();
    if (cpu.rd16(cpu.r[5] - 3) & 1)
    {
        cpu.fpush(1.0);
        cpu.st(1) = cpu.fround(cpu.st(0) / cpu.st(1));
        cpu.fpop();
    }
    if (!(cpu.rd16(cpu.r[5] - 7) & 0x40))
        cpu.st(0) = std::ldexp(cpu.st(0), (int)std::trunc(cpu.st(1)));
    x86_compare_flags<1>(cpu, 0u, 0u);
    std::swap(cpu.st(0), cpu.st(1));
    cpu.fpop();
    cpu.r[4] = cpu.r[5];
    cpu.r[5] = cpu.pop32();
    cpu.eip = cpu.pop32();
    cpu.r[4] += 4;
}

uint32_t specular_coefficients(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    if (cpu.eip == 0x20bc90)
    {
        cpu.push32(cpu.r[1]);
        const auto power = cpu.rdf32(cpu.r[4] + 8);
        cpu.fpush(power);
        fpu_compare(cpu, cpu.st(0), cpu.rdf32(0x29ac34));
        cpu.fpop();
        cpu.r[0] = (cpu.r[0] & 0xffff0000u) | cpu.get_fsw();
        x86_compare_flags<1>(cpu, (cpu.r[0] >> 8) & 5, 0);
        if (!cpu.pf)
        {
            cpu.fpush(cpu.rdf32(0x29ac3c));
            cpu.fpush(power);
            fpu_compare(cpu, cpu.st(0), cpu.st(1));
            cpu.fpop();
            cpu.fpop();
            cpu.r[0] = (cpu.r[0] & 0xffff0000u) | cpu.get_fsw();
            x86_compare_flags<1>(cpu, (cpu.r[0] >> 8) & 0x44, 0);
            if (cpu.pf)
            {
                cpu.fpush(cpu.rdf32(0x2c1af0));
                cpu.push32(cpu.r[1]);
                cpu.st(0) = cpu.fround(cpu.st(0) / power);
                cpu.wrf32(cpu.r[4], (float)cpu.st(0));
                cpu.fpop();
                cpu.push32(0x20bcd0);
                specular_exponential(cpu);
            }
            else cpu.fpush(cpu.rdf32(0x29ac3c));
            cpu.eip = 0x20bcd0;
        }
        else
        {
            cpu.r[2] = cpu.rd32(cpu.r[4] + 8);
            cpu.push32(cpu.r[2]);
            cpu.push32(0x20bd02);
            // FLDLN2 / FYL2X produces ln(power) in extended precision, even
            // with the x87 precision control set to single. The following
            // multiply is the first precision-controlled rounding.
            cpu.fpush(0.693147180559945309417232121458);
            cpu.fpush(power);
            cpu.fpop();
            cpu.st(0) = std::log(double(power));
            cpu.eip = cpu.pop32();
            cpu.r[4] += 4;
        }
    }
    if (cpu.eip == 0x20bcd0)
    {
        cpu.r[0] = cpu.rd32(cpu.r[4] + 12);
        cpu.fpush(cpu.st(0));
        cpu.r[1] = cpu.rd32(cpu.r[4] + 16);
        cpu.st(0) = -cpu.st(0);
        cpu.wrf32(cpu.r[0], (float)cpu.st(0));
        cpu.fpop();
        cpu.fpush(cpu.rdf32(0x29ac34));
        cpu.st(0) = cpu.fround(cpu.st(0) - cpu.st(1));
        cpu.st(0) = cpu.fround(cpu.st(0) * cpu.rdf32(cpu.r[4] + 8));
        cpu.st(0) = cpu.fround(cpu.rdf32(0x29ac34) - cpu.st(0));
        cpu.wrf32(cpu.r[1], (float)cpu.st(0));
        cpu.fpop();
        cpu.fpop();
    }
    else
    {
        if (cpu.eip == 0x20bd02)
        {
            cpu.st(0) = cpu.fround(cpu.st(0) * cpu.rdf32(0x2c1aec));
            cpu.wrf32(cpu.r[4] + 8, (float)cpu.st(0));
            cpu.fpop();
            cpu.push32(cpu.rd32(cpu.r[4] + 8));
            cpu.push32(0x20bd16);
            cpu.r[0] = _mm_cvttss_si32(_mm_set_ss(cpu.rdf32(cpu.r[4] + 4)));
            cpu.eip = cpu.pop32();
            cpu.r[4] += 4;
        }
        const uint32_t offset = cpu.r[0] * 4;
        cpu.r[1] = cpu.rd32(cpu.r[4] + 12);
        cpu.wr32(cpu.r[4], cpu.r[0]);
        cpu.fpush((int32_t)cpu.r[0]);
        cpu.r[2] = cpu.rd32(cpu.r[4] + 16);
        const double fraction = cpu.st(0) = cpu.fround(cpu.rdf32(cpu.r[4] + 8) - cpu.st(0));
        cpu.fpush(cpu.rdf32(0x29ac34));
        const double weight = cpu.st(0) = cpu.fround(cpu.st(0) - fraction);
        cpu.fpush(weight);
        cpu.st(0) = cpu.fround(cpu.st(0) * cpu.rdf32(0x2132c8 + offset));
        cpu.fpush(fraction);
        cpu.st(0) = cpu.fround(cpu.st(0) * cpu.rdf32(0x2132cc + offset));
        cpu.st(1) = cpu.fround(cpu.st(0) + cpu.st(1));
        cpu.fpop();
        cpu.wrf32(cpu.r[1], (float)cpu.st(0));
        cpu.fpop();
        cpu.st(0) = cpu.fround(cpu.st(0) * cpu.rdf32(0x213248 + offset));
        std::swap(cpu.st(0), cpu.st(1));
        cpu.st(0) = cpu.fround(cpu.st(0) * cpu.rdf32(0x21324c + offset));
        cpu.st(1) = cpu.fround(cpu.st(0) + cpu.st(1));
        cpu.fpop();
        cpu.wrf32(cpu.r[2], (float)cpu.st(0));
        cpu.fpop();
    }
    cpu.r[1] = cpu.pop32();
    const auto caller = cpu.pop32();
    cpu.r[4] += 12;
    return caller;
}

uint32_t write_specular_parameters(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                                   XboxAudio& audio, std::ostream& log)
{
    if (cpu.eip == 0x20f900)
    {
        cpu.r[4] -= 24;
        cpu.push32(cpu.r[3]);
        cpu.r[3] = cpu.rd32(0x214f24);
        cpu.push32(cpu.r[6]);
        cpu.push32(cpu.r[7]);
        cpu.r[7] = cpu.rd32(0x214f88);
        cpu.r[6] = cpu.r[0];
    }
    for (;;)
    {
        const auto frame = cpu.r[4];
        const bool front = cpu.eip == 0x20f900 || cpu.eip == 0x20f934 || cpu.eip == 0x20f963;
        if (cpu.eip == 0x20f900 || cpu.eip == 0x20f9a2)
        {
            const auto power = cpu.rd32(cpu.r[7] + (front ? 0xf40 : 0xf84));
            cpu.r[front ? 1 : 0] = frame + 20;
            cpu.push32(frame + 20);
            cpu.r[front ? 2 : 1] = frame + 16;
            cpu.push32(frame + 16);
            cpu.r[front ? 0 : 2] = power;
            cpu.push32(power);
            cpu.wr32(frame + 12, power);
            cpu.wr32(cpu.r[6], front ? 0x1809e0 : 0x181e28);
            cpu.push32(front ? 0x20f934 : 0x20f9c2);
        }
        else if (cpu.eip == 0x20f934 || cpu.eip == 0x20f9c2)
        {
            // The third coefficient is (a + 1) - b. For the second triplet
            // the retail SDK scales the material power before interpolation.
            cpu.fpush(cpu.rdf32(frame + 16));
            cpu.st(0) = cpu.fround(cpu.st(0) + cpu.rdf32(0x29ac34));
            cpu.r[front ? 1 : 0] = frame + 28;
            cpu.push32(frame + 28);
            cpu.r[front ? 2 : 1] = frame + 24;
            cpu.st(0) = cpu.fround(cpu.st(0) - cpu.rdf32(frame + 20));
            cpu.push32(frame + 24);
            cpu.push32(cpu.r[1]);
            cpu.wrf32(frame + 32, (float)cpu.st(0));
            cpu.fpop();
            cpu.fpush(cpu.rdf32(frame + 12));
            cpu.st(0) = cpu.fround(cpu.st(0) * cpu.rdf32(0x29ac44));
            cpu.wrf32(cpu.r[4], (float)cpu.st(0));
            cpu.fpop();
            cpu.push32(front ? 0x20f963 : 0x20f9f1);
        }
        else
        {
            cpu.fpush(cpu.rdf32(frame + 24));
            cpu.st(0) = cpu.fround(cpu.st(0) + cpu.rdf32(0x29ac34));
            cpu.st(0) = cpu.fround(cpu.st(0) - cpu.rdf32(frame + 28));
            const auto ring = cpu.r[6];
            cpu.wr32(ring + 4, cpu.rd32(frame + 16));
            cpu.wr32(ring + 8, cpu.rd32(frame + 20));
            cpu.wr32(ring + 12, cpu.rd32(frame + 32));
            cpu.wr32(ring + 16, cpu.rd32(frame + 24));
            cpu.wr32(ring + 20, cpu.rd32(frame + 28));
            cpu.wrf32(ring + 24, (float)cpu.st(0));
            cpu.fpop();
            if (graphics) graphics->record_specular_packet(!front);
            cpu.r[1] = cpu.rd32(frame + (front ? 28 : 32));
            cpu.r[2] = cpu.rd32(frame + (front ? 32 : 24));
            cpu.r[6] += 28;
            if (!front) --cpu.r[3];
            if (!cpu.r[3])
            {
                cpu.r[7] = cpu.pop32();
                cpu.r[0] = cpu.r[6];
                cpu.r[6] = cpu.pop32();
                cpu.r[3] = cpu.pop32();
                return finish_state_frame(cpu, 24, 0);
            }
            cpu.eip = 0x20f9a2;
            continue;
        }
        cpu.eip = 0x20bc90;
        if (graphics) graphics->consume_commands(cpu, log);
        const auto next = specular_coefficients(cpu, files, graphics, input, audio, log);
        if (next != 0x20f934 && next != 0x20f963 && next != 0x20f9c2 && next != 0x20f9f1) return next;
        cpu.eip = next;
    }
}

uint32_t emit_material_colors(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    cpu.r[4] -= 28;
    const auto device = cpu.rd32(0x214f88);
    auto remaining = cpu.rd32(0x214f24);
    cpu.push32(cpu.r[3]);
    cpu.push32(cpu.r[5]);
    cpu.push32(cpu.r[6]);
    cpu.push32(cpu.r[7]);
    const auto frame = cpu.r[4];
    cpu.wr32(frame + 40, device);
    cpu.wr32(frame + 36, remaining);
    bool back = false;
    for (;;)
    {
        const auto packed = cpu.rd32(back ? 0x214eb8 : 0x214ebc);
        const auto material = device + (back ? 0xf44 : 0xf00);
        const auto factor = cpu.rdf32(0x2a2844);
        const auto sources = cpu.rd32(frame + 48);
        // Red stays on the x87 stack. The SDK spills green and blue to float
        // before multiplying by the material, also in double precision mode.
        cpu.fpush((packed >> 16) & 255);
        cpu.st(0) = cpu.fround(cpu.st(0) * factor);
        cpu.fpush((packed >> 8) & 255);
        cpu.st(0) = cpu.fround(cpu.st(0) * factor);
        cpu.wrf32(frame + 20, (float)cpu.st(0));
        cpu.fpop();
        cpu.fpush(packed & 255);
        cpu.st(0) = cpu.fround(cpu.st(0) * factor);
        cpu.wrf32(frame + 16, (float)cpu.st(0));
        cpu.fpop();

        if (sources & 0xc)
        {
            cpu.wrf32(frame + 24, (float)cpu.st(0));
            cpu.fpop();
            cpu.wr32(frame + 28, cpu.rd32(frame + 20));
            cpu.wr32(frame + 32, cpu.rd32(frame + 16));
            cpu.fpush(cpu.rdf32(material + 48));
            cpu.fpush(cpu.rdf32(material + 52));
            cpu.wr32(frame + 16, cpu.rd32(material + 56));
        }
        else
        {
            const bool vertex_color = (sources & 3) != 0;
            for (unsigned channel = 0; channel < 3; ++channel)
            {
                if (channel) cpu.fpush(cpu.rdf32(frame + (channel == 1 ? 20 : 16)));
                cpu.st(0) = cpu.fround(cpu.st(0) * cpu.rdf32(material + 16 + channel * 4));
                if (!vertex_color) cpu.st(0) = cpu.fround(cpu.st(0) + cpu.rdf32(material + 48 + channel * 4));
                cpu.wr32(frame + 24 + channel * 4, vertex_color ? 0x3f800000u : 0);
            }
            cpu.wrf32(frame + 16, (float)cpu.st(0));
            cpu.fpop();
        }
        const auto ring = cpu.r[0];
        std::swap(cpu.st(0), cpu.st(1));
        cpu.wr32(ring + 12, cpu.rd32(frame + 16));
        cpu.wrf32(ring + 4, (float)cpu.st(0));
        cpu.fpop();
        cpu.wr32(ring + 20, cpu.rd32(frame + 24));
        cpu.wrf32(ring + 8, (float)cpu.st(0));
        cpu.fpop();
        cpu.wr32(ring + 24, cpu.rd32(frame + 28));
        cpu.wr32(ring, back ? 0xc17a0 : 0xc0a10);
        cpu.wr32(ring + 16, back ? 0xc17b0 : 0xc03a8);
        cpu.wr32(ring + 28, cpu.rd32(frame + 32));
        cpu.wr32(ring + 32, back ? 0x417ac : 0x403b4);
        cpu.wr32(ring + 36, cpu.rd32(material + 12));
        cpu.r[0] += 40;
        cpu.r[2] = remaining;
        cpu.r[1] = --remaining;
        cpu.wr32(frame + 36, remaining);
        if (!cpu.r[2]) break;
        cpu.wr32(frame + 48, sources >> 8);
        back = true;
    }
    cpu.r[7] = cpu.pop32();
    cpu.r[6] = cpu.pop32();
    cpu.r[5] = cpu.pop32();
    cpu.r[3] = cpu.pop32();
    return finish_state_frame(cpu, 28, 4);
}

uint32_t color_material_sources(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    cpu.r[1] = cpu.rd32(0x214e94);
    cpu.r[0] = 0;
    x86_compare_flags<4>(cpu, cpu.r[1], 0);
    if (!cpu.zf)
    {
        uint32_t sources = cpu.rd32(0x214e98);
        for (unsigned slot = 1; slot < 8; ++slot)
            sources = (sources << 2) | cpu.rd32(0x214e98 + slot * 4);
        const auto device = cpu.rd32(0x214f88);
        cpu.r[1] = cpu.rd32(cpu.rd32(device + 0x794) + 4);
        const auto declaration = cpu.r[1];
        if (!(declaration & 0x400)) sources &= 0xffffffaa;
        if (!(declaration & 0x800)) sources &= 0xffffff55;
        if (!(declaration & 0x1000)) sources &= 0xffffaaff;
        x86_compare_flags<1>(cpu, (declaration >> 8) & 0x20, 0);
        if (cpu.zf)
        {
            sources &= 0xffff55ff;
            x86_compare_flags<4>(cpu, sources, 0);
        }
        cpu.r[0] = sources;
    }
    return cpu.pop32();
}

uint32_t prepare_light_control(Cpu& cpu)
{
    if (cpu.eip == 0x20fa40)
    {
        cpu.r[4] -= 44;
        cpu.push32(cpu.r[3]);
        cpu.push32(cpu.r[5]);
        cpu.r[5] = cpu.rd32(cpu.r[4] + 56);
        cpu.r[0] = cpu.rd32(cpu.r[5]);
        x86_compare_flags<4>(cpu, cpu.r[0], cpu.rd32(cpu.r[5] + 4));
        cpu.push32(cpu.r[6]);
        cpu.push32(cpu.r[7]);
        if (!cpu.cf)
        {
            cpu.push32(0x20fa58);
            return 0x20b9f0;
        }
        cpu.eip = 0x20fa58;
    }
    if (cpu.eip == 0x20fa58)
    {
        cpu.r[1] = cpu.rd32(cpu.r[4] + 0x44);
        cpu.r[6] = cpu.r[0];
        x86_compare_flags<1>(cpu, (cpu.r[1] >> 8) & 0x10, 0);
        if (cpu.zf) return 0x20fb32;

        const auto device = cpu.r[5];
        cpu.r[3] = 1;
        cpu.r[1] = cpu.rd32(0x214e8c) || (cpu.rd8(device + 8) & 0x40);
        cpu.r[2] = cpu.rd32(device + 0x794);
        x86_compare_flags<1>(cpu, cpu.rd8(cpu.r[2] + 4) & 0x12, 0);
        bool fixed_lighting = cpu.zf;
        if (fixed_lighting)
        {
            cpu.r[2] = cpu.rd32(0x214e88);
            x86_compare_flags<4>(cpu, cpu.r[2], 0);
            fixed_lighting = !cpu.zf;
        }
        if (fixed_lighting)
        {
            cpu.r[2] = cpu.rd32(device + 0x1928) & ~0x10u;
            x86_compare_flags<4>(cpu, cpu.r[2], 1);
            fixed_lighting = !cpu.zf;
        }
        if (!fixed_lighting)
        {
            const auto ring = cpu.r[6];
            cpu.wr32(ring, 0x40314);
            cpu.wr32(ring + 4, 0);
            cpu.wr32(ring + 8, 0x403b8);
            cpu.wr32(ring + 12, cpu.r[1]);
            cpu.wr32(ring + 16, 0x40294);
            cpu.wr32(ring + 20, 0x20001);
            cpu.r[6] += 24;
            return 0x20fb32;
        }
        cpu.r[7] = 1;
        x86_compare_flags<4>(cpu, cpu.r[1], 0);
        if (!cpu.zf)
        {
            cpu.r[1] = cpu.rd32(0x214e90);
            if (cpu.r[1]) cpu.r[1] = cpu.rd32(device + 0x7cc);
            x86_compare_flags<4>(cpu, cpu.r[1], 0);
            if (!cpu.zf) cpu.r[7] = 0x10001;
            cpu.push32(0x20fac9);
            return 0x20f900;
        }
        cpu.eip = 0x20facb;
    }
    if (cpu.eip == 0x20fac9 || cpu.eip == 0x20facb)
    {
        if (cpu.eip == 0x20fac9) cpu.r[6] = cpu.r[0];
        const auto ring = cpu.r[6];
        cpu.wr32(ring, 0x40294);
        cpu.wr32(ring + 4, cpu.r[7]);
        cpu.wr32(ring + 8, 0x40314);
        cpu.wr32(ring + 12, cpu.r[3]);
        cpu.wr32(ring + 16, 0x403b8);
        cpu.wr32(ring + 20, cpu.r[3]);
        cpu.push32(0x20faed);
        return 0x20e930;
    }
    if (cpu.eip == 0x20faed)
    {
        cpu.wr32(cpu.r[5] + 0x7d0, cpu.r[0]);
        cpu.wr32(cpu.r[6] + 24, 0x40298);
        cpu.wr32(cpu.r[6] + 28, cpu.r[0]);
        cpu.push32(cpu.r[0]);
        cpu.r[0] = cpu.r[6] + 32;
        cpu.push32(0x20fb06);
        return 0x20f740;
    }
    cpu.r[6] = cpu.r[0];
    return 0x20fb32;
}

uint32_t write_dirty_light_banks(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input, XboxAudio& audio, std::ostream& log)
{
    if (cpu.eip < 0x20fb32)
    {
        const auto entry = cpu.eip;
        auto next = prepare_light_control(cpu);
        if (graphics)
        {
            graphics->record_light_control(entry, next);
            graphics->consume_commands(cpu, log);
        }
        if (next == 0x20f900 && xbox_platform_service(next))
        {
            cpu.eip = next;
            cpu.eip = write_specular_parameters(cpu, files, graphics, input, audio, log);
            if (graphics) graphics->consume_commands(cpu, log);
            if (cpu.eip != 0x20fac9) return cpu.eip;
            next = prepare_light_control(cpu);
            if (graphics)
            {
                graphics->record_light_control(0x20fac9, next);
                graphics->consume_commands(cpu, log);
            }
        }
        if (next == 0x20e930)
        {
            cpu.eip = next;
            cpu.eip = color_material_sources(cpu, files, graphics, input, audio, log);
            if (graphics) graphics->consume_commands(cpu, log);
            if (cpu.eip != 0x20faed) return cpu.eip;
            next = prepare_light_control(cpu);
            if (graphics) graphics->consume_commands(cpu, log);
        }
        if (next == 0x20f740)
        {
            cpu.eip = next;
            cpu.eip = emit_material_colors(cpu, files, graphics, input, audio, log);
            if (graphics) graphics->consume_commands(cpu, log);
            if (cpu.eip != 0x20fb06) return cpu.eip;
            next = prepare_light_control(cpu);
        }
        if (next != 0x20fb32) return next;
        cpu.eip = next;
    }
    const auto sp = cpu.r[4], device = cpu.r[5];
    if (cpu.eip == 0x20fb32)
    {
        if (graphics) graphics->record_light_bank_scan();
        cpu.r[2] = cpu.rd32(sp + 0x44);
        if (cpu.r[2] & 0xff8000)
        {
            cpu.wr32(sp + 0x14, cpu.rd32(device + 0x7d0));
            cpu.r[0] = cpu.rd32(device + 0x7cc);
            cpu.wr32(cpu.r[6], 0x403bc);
            cpu.wr32(cpu.r[6] + 4, cpu.r[0]);
            cpu.r[6] += 8;
            cpu.r[1] = 0;
            cpu.r[0] = device + 0x7ac;
            cpu.wr32(sp + 0x40, 0);
            cpu.r[3] = 0x41024;
            cpu.wr32(sp + 0x10, cpu.r[0]);
            cpu.eip = 0x20fb80;
        }
    }
    while (cpu.eip == 0x20fb80 || cpu.eip == 0x20fd5b)
    {
        if (cpu.eip == 0x20fb80)
        {
            cpu.r[0] = cpu.rd32(sp + 0x10);
            cpu.r[7] = cpu.rd32(cpu.r[0]);
            if (cpu.r[7])
            {
                cpu.r[0] = 0x10000u << (cpu.r[1] & 31);
                const auto dirty = cpu.r[2] & cpu.r[0];
                if (dirty || (cpu.r[2] & 0x8000))
                {
                    // Both SDK branches reserve at the current PUT before writing
                    // colors. A full ring resumes after the original MakeSpace call.
                    const auto cursor = cpu.r[6], limit = cpu.rd32(device + 4);
                    x86_compare_flags<4>(cpu, cursor, limit);
                    cpu.wr32(device, cursor);
                    cpu.r[0] = cursor;
                    if (cursor >= limit)
                    {
                        cpu.push32(dirty ? 0x20fbd6 : 0x20fbb0);
                        return 0x20b9f0;
                    }
                    cpu.push32(cpu.rd32(sp + 0x40));
                    cpu.r[2] = cpu.rd32(sp + 0x14);
                    cpu.r[1] = cpu.r[7];
                    const auto after = dirty ? 0x20fbe6u : 0x20fbc0u;
                    cpu.push32(after);
                    cpu.eip = 0x20f650;
                    const auto next = emit_light_colors(cpu);
                    if (next != after) return next;
                    if (graphics) graphics->record_light_color_call();
                    if (dirty) return next;
                    cpu.r[6] = cpu.r[0];
                }
            }
        }
        cpu.r[1] = cpu.rd32(sp + 0x40) + 1;
        cpu.r[7] = cpu.rd32(sp + 0x10) + 4;
        cpu.r[3] += 0x80;
        cpu.wr32(sp + 0x40, cpu.r[1]);
        cpu.wr32(sp + 0x10, cpu.r[7]);
        if (cpu.r[3] >= 0x41424) break;
        cpu.r[2] = cpu.rd32(sp + 0x44);
        cpu.eip = 0x20fb80;
    }
    cpu.r[7] = cpu.pop32();
    cpu.wr32(device, cpu.r[6]);
    cpu.r[6] = cpu.pop32();
    cpu.r[5] = cpu.pop32();
    cpu.r[3] = cpu.pop32();
    return finish_state_frame(cpu, 44, 8);
}

uint32_t write_texture_states(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream&)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox texture state without SDL");
    if (cpu.eip == 0x20f290)
    {
        // D3D skips fixed-function texture matrices for these vertex modes.
        const auto device = cpu.r[1] = cpu.rd32(cpu.r[4] + 4);
        cpu.r[0] = cpu.rd32(device + 0x794);
        cpu.r[2] = (cpu.r[2] & 0xffffff00u) | cpu.rd8(cpu.r[0] + 4);
        cpu.r[4] -= 12;
        if (cpu.r[2] & 0x12) return finish_state_frame(cpu, 12, 4);
        cpu.r[2] = cpu.rd32(device + 0x1928) & ~0x10u;
        if (cpu.r[2] == 1) return finish_state_frame(cpu, 12, 4);
        cpu.push32(cpu.r[3]);
        cpu.push32(cpu.r[5]);
        cpu.push32(cpu.r[6]);
        cpu.r[0] = 0x3ff9b4 - device;
        cpu.r[5] = 0x40420;
        cpu.wr32(cpu.r[4] + 12, 0x214b60);
        cpu.r[6] = device + 0xd0c;
        cpu.wr32(cpu.r[4] + 16, cpu.r[0]);
        cpu.r[3] = 0;
        x86_compare_flags<4>(cpu, 0u, 0u);
        cpu.push32(cpu.r[7]);
    }
    const auto next = cpu.eip == 0x20eec0 ? graphics->write_texture_states(cpu) : graphics->write_texture_matrices(cpu);
    if (next != 0x20f09b && next != 0x20f606) return next;
    cpu.r[7] = cpu.pop32();
    cpu.r[6] = cpu.pop32();
    cpu.r[5] = cpu.pop32();
    cpu.r[3] = cpu.pop32();
    return next == 0x20f09b ? finish_state_frame(cpu, 24, 8) : finish_state_frame(cpu, 12, 4);
}

static bool flush_texture_states_fast(Cpu& cpu, XboxGraphics* graphics, std::ostream& log, uint32_t dev, uint32_t mask)
{
    if (!graphics || graphics->is_checking_geometry() || graphics->is_fragmented_strip() || dev != 0x214f90)
        return false;
    graphics->consume_commands_inline(cpu, log);
    const float global_bias = cpu.rdf32(dev + 0x968);
    const float bias_scale = cpu.rdf32(0x2b27a0);
    const float half = cpu.rdf32(0x29ac44);
    for (unsigned stage = 0; stage < 4; ++stage, mask >>= 1)
    {
        if (!(mask & 1)) continue;
        const uint32_t state = 0x214af4u + stage * 128u;
        const uint32_t address = ((cpu.rd32(state + 4) << 8 | cpu.rd32(state)) << 8) |
            cpu.rd32(0x214e78u + 4u * cpu.rd16(state + 0x6c)) | cpu.rd32(state - 4);
        uint32_t control = (cpu.rd32(state + 0x18) << 26) | cpu.rd32(state + 0x28) |
            cpu.rd32(state + 0x20) | 0x3ffc0u;
        if (cpu.rd32(dev + 0xf88u + stage * 4u)) control |= 0x40000000u;
        uint32_t min_filter = cpu.rd32(state + 12), mag_filter = cpu.rd32(state + 8);
        uint32_t mode = 0x2000u;
        if (min_filter > 3 || mag_filter > 3)
        {
            if (min_filter == 5 || mag_filter == 5) mode = 0x4000u;
            mode |= 0x70000u;
            min_filter = 2;
            mag_filter = 4;
        }
        else if (min_filter == 3 || mag_filter == 3)
        {
            const uint32_t anisotropy = cpu.rd32(state + 0x1c);
            min_filter = mag_filter = anisotropy ? 2u : 1u;
            if (anisotropy) control |= (anisotropy - 1u) << 4;
        }
        cpu.wr32(dev + 0x774u + stage * 4u, control | 0x40000000u);
        const float bias = (cpu.rdf32(state + 0x14) + global_bias) * bias_scale + half;
        const uint32_t bias_bits = uint32_t(std::clamp(_mm_cvttss_si32(_mm_set_ss(bias)), -4096, 4095)) & 8191u;
        const uint32_t format = cpu.rd32(state + 0x2c) < 25 ? cpu.rd32(state + 0x24) : 0xc0000000u;
        const uint32_t filter = bias_bits | cpu.rd32(0x213044u + 4u * (cpu.rd32(state + 16) + 3u * min_filter)) |
            (mag_filter << 24) | format | mode;
        graphics->set_texture_state_direct(stage, address, control, filter);
    }
    return true;
}

static bool flush_texture_matrices_fast(Cpu& cpu, XboxGraphics* graphics, std::ostream& log, uint32_t dev)
{
    if (!graphics || graphics->is_checking_geometry() || graphics->is_fragmented_strip() || dev != 0x214f90)
        return false;
    const uint32_t decl = cpu.rd32(dev + 0x794);
    if (cpu.rd8(decl + 4) & 0x12) return true;
    if ((cpu.rd32(dev + 0x1928) & ~0x10u) == 1) return true;
    graphics->consume_commands_inline(cpu, log);
    const uint32_t decl_inputs = cpu.rd32(decl + 16);
    for (unsigned stage = 0; stage < 4; ++stage)
    {
        const uint32_t state = 0x214b60u + stage * 128u;
        const uint32_t transform = cpu.rd32(state - 28);
        if (!transform)
        {
            graphics->set_texture_matrix_direct(stage, false, nullptr);
            continue;
        }
        const uint32_t coordinates = cpu.rd32(state);
        unsigned inputs = coordinates >> 16 ? 3u : (decl_inputs >> ((coordinates & 3u) * 8u)) & 255u;
        if (!inputs) inputs = 2;
        const unsigned outputs = transform & 255u;
        const bool projected = (transform & 256u) != 0;
        if ((inputs != 2 && inputs != 3) || outputs < 2 || outputs > 4 ||
            (outputs == 2 && projected) || (inputs == 2 && outputs == 4 && !projected))
            return false;
        const auto* columns = reinterpret_cast<const float*>(cpu.host(dev + 0xce0u + stage * 64u));
        auto x = _mm_loadu_ps(columns);
        auto y = _mm_loadu_ps(columns + 4);
        auto z = inputs == 3 ? _mm_loadu_ps(columns + 8) : _mm_setzero_ps();
        auto w = _mm_loadu_ps(columns + 4 * inputs);
        _MM_TRANSPOSE4_PS(x, y, z, w);
        if (outputs < 4)
        {
            w = projected ? z : _mm_set_ps(1.f, 0.f, 0.f, 0.f);
            if (outputs == 2 || projected) z = _mm_setzero_ps();
        }
        alignas(16) float mat[16];
        _mm_storeu_ps(mat, x);
        _mm_storeu_ps(mat + 4, y);
        _mm_storeu_ps(mat + 8, z);
        _mm_storeu_ps(mat + 12, w);
        graphics->set_texture_matrix_direct(stage, true, mat);
    }
    return true;
}

static bool flush_shader_stages_fast(Cpu& cpu, XboxGraphics* graphics, std::ostream& log, uint32_t dev)
{
    if (!graphics || graphics->is_checking_geometry() || graphics->is_fragmented_strip()) return false;
    uint32_t value = 0;
    if (cpu.rd32(dev + 0x784) == 0)
    {
        auto stage_mode = [&](uint32_t tex_flags, uint32_t bump_op) -> uint32_t {
            if (int32_t(tex_flags) < 0) return 0;
            if (bump_op == 0x19) return 6;
            if (bump_op == 0x1a) return 7;
            if (tex_flags & 4) return 3;
            if ((tex_flags & 0x40000000) || (tex_flags & 0xf0) == 0x30) return 2;
            return 1;
        };
        const uint32_t s3 = stage_mode(cpu.rd32(dev + 0x18), cpu.rd32(0x214c20));
        const uint32_t s2 = stage_mode(cpu.rd32(dev + 0x14), cpu.rd32(0x214ba0));
        const uint32_t s1 = stage_mode(cpu.rd32(dev + 0x10), cpu.rd32(0x214b20));
        const uint32_t t0 = cpu.rd32(dev + 0x0c);
        uint32_t s0 = 1;
        if (int32_t(t0) < 0) s0 = 0;
        else if (t0 & 4) s0 = 3;
        else if ((t0 & 0x40000000) || (t0 & 0xf0) == 0x30) s0 = 2;
        value = (((s3 << 5) | s2) << 5 | s1) << 5 | s0;
    }
    else
    {
        value = cpu.rd32(dev + 0x790);
        if (cpu.rd32(dev + 0x78c) != 0)
        {
            auto adjust_stage = [](uint32_t mode, uint32_t tex_flags) -> uint32_t {
                if (int32_t(tex_flags) < 0 && mode != 4 && mode != 5 && mode != 10 && mode != 0x11)
                    return 0;
                if (mode >= 1 && mode <= 3)
                {
                    if (tex_flags & 4) return 3;
                    return ((tex_flags & 0x40000000) || (tex_flags & 0xf0) == 0x30) ? 2u : 1u;
                }
                if (mode == 0xd || mode == 0xe)
                    return ((tex_flags & 4) != 0) ? 0xeu : 0xdu;
                return mode;
            };
            const uint32_t s3 = adjust_stage((value >> 15) & 0x1f, cpu.rd32(dev + 0x18));
            const uint32_t s2 = adjust_stage((value >> 10) & 0x1f, cpu.rd32(dev + 0x14));
            const uint32_t s1 = adjust_stage((value >> 5) & 0x1f, cpu.rd32(dev + 0x10));
            const uint32_t s0 = adjust_stage(value & 0x1f, cpu.rd32(dev + 0x0c));
            value = (((s3 << 5) | s2) << 5 | s1) << 5 | s0;
        }
    }
    graphics->consume_commands_inline(cpu, log);
    graphics->set_shader_stages_direct(value);
    return true;
}

static bool flush_fog_state_fast(Cpu& cpu, XboxGraphics* graphics, std::ostream& log, uint32_t dev)
{
    if (!graphics || graphics->is_checking_geometry() || graphics->is_fragmented_strip()) return false;
    // Skip fast path when RHW transformed vertices need 0x208700 shader upload.
    if (cpu.rd8(cpu.rd32(dev + 0x794) + 4) & 2) return false;
    graphics->consume_commands_inline(cpu, log);
    const bool update_final = (cpu.rd32(dev + 0x784) == 0 || cpu.rd32(dev + 0x788) == 0);
    if (cpu.rd32(0x214e60) == 0)
    {
        const uint32_t final_abcd = (cpu.rd32(0x214e8c) != 0) ? 0xeu : 0xcu;
        graphics->set_fog_disabled_direct(update_final, final_abcd);
        return true;
    }
    const uint32_t table_mode = cpu.rd32(0x214e64);
    float fog_start = cpu.rdf32(0x214e68);
    float fog_end = cpu.rdf32(0x214e6c);
    const float fog_density = cpu.rdf32(0x214e70);
    uint32_t coord = (cpu.rd32(0x214e74) == 0) ? 2u : 1u;
    uint32_t nv_mode = 0x2601;
    float p0 = 0.0f, p1 = 0.0f;
    if (table_mode == 0)
    {
        p0 = 1.0f;
        p1 = 1.0f;
        nv_mode = 0x2601;
        coord = 0;
    }
    else if (table_mode == 3)
    {
        const float inv = (fog_end != fog_start)
            ? float(double(cpu.rdf32(0x29ac34)) / (double(fog_end) - double(fog_start)))
            : cpu.rdf32(0x213ca0);
        p0 = float(double(fog_end) * double(inv) + double(cpu.rdf32(0x29ac34)));
        p1 = -inv;
        nv_mode = 0x2601;
    }
    else if (table_mode == 1)
    {
        p0 = 1.5f;
        p1 = float(double(fog_density) * double(cpu.rdf32(0x2c1af8)));
        nv_mode = 0x800;
    }
    else
    {
        p0 = 1.5f;
        p1 = float(double(fog_density) * double(cpu.rdf32(0x2c1af4)));
        nv_mode = 0x801;
    }
    const uint32_t final_abcd = (cpu.rd32(0x214e8c) != 0) ? 0x130e0300u : 0x130c0300u;
    graphics->set_fog_enabled_direct(coord, nv_mode, p0, p1, 0.0f, update_final, final_abcd);
    return true;
}

static void mul4x4_sse(const float* a, const float* b, float* out)
{
    const __m128 b0 = _mm_loadu_ps(b);
    const __m128 b1 = _mm_loadu_ps(b + 4);
    const __m128 b2 = _mm_loadu_ps(b + 8);
    const __m128 b3 = _mm_loadu_ps(b + 12);
    for (int row = 0; row < 4; ++row)
    {
        const float* r = a + row * 4;
        const __m128 prod = _mm_add_ps(
            _mm_add_ps(_mm_mul_ps(_mm_set1_ps(r[0]), b0), _mm_mul_ps(_mm_set1_ps(r[1]), b1)),
            _mm_add_ps(_mm_mul_ps(_mm_set1_ps(r[2]), b2), _mm_mul_ps(_mm_set1_ps(r[3]), b3)));
        _mm_storeu_ps(out + row * 4, prod);
    }
}

static void transpose4x4_sse(const float* src, float* dst)
{
    __m128 r0 = _mm_loadu_ps(src);
    __m128 r1 = _mm_loadu_ps(src + 4);
    __m128 r2 = _mm_loadu_ps(src + 8);
    __m128 r3 = _mm_loadu_ps(src + 12);
    _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
    _mm_storeu_ps(dst, r0);
    _mm_storeu_ps(dst + 4, r1);
    _mm_storeu_ps(dst + 8, r2);
    _mm_storeu_ps(dst + 12, r3);
}

static bool flush_fixed_transforms_fast(Cpu& cpu, XboxGraphics* graphics, std::ostream& log,
                                        uint32_t dev, uint32_t dirty_mask)
{
    if (!graphics || graphics->is_checking_geometry() || graphics->is_fragmented_strip()) return false;
    if (int32_t(dirty_mask) < 0) return true;
    if (cpu.rd8(cpu.rd32(dev + 0x794) + 4) & 0x12) return true;
    if ((cpu.rd32(dev + 0x1928) & 0xffffffefu) == 1) return true;
    if (cpu.rd32(0x214f14) != 0) return false; // Vertex blending uses multiple world matrices.

    alignas(16) float mv[16], mv_t[16], comp[16], comp_t[16], inv12[12];
    const auto* world = reinterpret_cast<const float*>(cpu.host(dev + 0xde0));
    const auto* view = reinterpret_cast<const float*>(cpu.host(dev + 0xc60));
    const auto* proj = reinterpret_cast<const float*>(cpu.host(dev + 0x980));
    mul4x4_sse(world, view, mv);
    mul4x4_sse(mv, proj, comp);

    const bool need_inv = (cpu.rd32(dev + 0x950) != 0 || cpu.rd32(0x214e88) != 0);
    if (need_inv)
    {
        const double lo01 = float(double(mv[5]) * mv[0] - double(mv[4]) * mv[1]);
        const double lo02 = float(double(mv[9]) * mv[0] - double(mv[8]) * mv[1]);
        const double lo03 = double(mv[0]) * mv[13] - double(mv[12]) * mv[1];
        const double lo12 = double(mv[9]) * mv[4] - double(mv[8]) * mv[5];
        const double lo13 = double(mv[13]) * mv[4] - double(mv[12]) * mv[5];
        const double lo23 = double(mv[13]) * mv[8] - double(mv[12]) * mv[9];
        const double hi01 = double(mv[2]) * mv[7] - double(mv[6]) * mv[3];
        const double hi02 = double(mv[2]) * mv[11] - double(mv[10]) * mv[3];
        const double hi03 = double(mv[2]) * mv[15] - double(mv[14]) * mv[3];
        const double hi12 = float(double(mv[6]) * mv[11] - double(mv[10]) * mv[7]);
        const double hi13 = float(double(mv[6]) * mv[15] - double(mv[14]) * mv[7]);
        const double hi23 = float(double(mv[10]) * mv[15] - double(mv[14]) * mv[11]);

        const float adj[12]{
            float((hi23 * mv[5] - hi13 * mv[9]) + hi12 * mv[13]),
            float((hi03 * mv[9] - hi02 * mv[13]) - hi23 * mv[1]),
            float((hi13 * mv[1] - hi03 * mv[5]) + hi01 * mv[13]),
            float((hi02 * mv[5] - hi01 * mv[9]) - hi12 * mv[1]),
            float((hi13 * mv[8] - hi12 * mv[12]) - hi23 * mv[4]),
            float((hi23 * mv[0] - hi03 * mv[8]) + hi02 * mv[12]),
            float((mv[4] * hi03 - hi01 * mv[12]) - hi13 * mv[0]),
            float((hi12 * mv[0] - hi02 * mv[4]) + hi01 * mv[8]),
            float((lo23 * mv[7] - lo13 * mv[11]) + lo12 * mv[15]),
            float((lo03 * mv[11] - lo02 * mv[15]) - lo23 * mv[3]),
            float((lo13 * mv[3] - lo03 * mv[7]) + lo01 * mv[15]),
            float((lo02 * mv[7] - lo01 * mv[11]) - lo12 * mv[3]),
        };
        const float det = float(((double(adj[3]) * mv[12] + double(adj[2]) * mv[8]) + double(adj[1]) * mv[4]) + double(adj[0]) * mv[0]);
        if (!std::isfinite(det) || det == 0.0f) return false;
        if (cpu.rd32(0x214f28) == 0)
        {
            const float inv_det = 1.0f / det;
            for (int k = 0; k < 12; ++k) inv12[k] = adj[k] * inv_det;
        }
        else
        {
            const float sign = std::signbit(det) ? -1.0f : 1.0f;
            for (int k = 0; k < 12; ++k) inv12[k] = adj[k] * sign;
        }
    }
    transpose4x4_sse(mv, mv_t);
    transpose4x4_sse(comp, comp_t);
    graphics->consume_commands_inline(cpu, log);
    graphics->set_fixed_transforms_direct(mv_t, need_inv ? inv12 : nullptr, comp_t);
    return true;
}

inline void eval_specular_pair(Cpu& cpu, float power, float& out_a, float& out_b)
{
    if (!(power > cpu.rdf32(0x29ac34)))
    {
        double e = double(cpu.rdf32(0x29ac3c));
        if (power != cpu.rdf32(0x29ac3c))
        {
            const float arg = float(double(cpu.rdf32(0x2c1af0)) / double(power));
            e = std::exp(double(arg));
        }
        out_a = float(-e);
        out_b = float(double(cpu.rdf32(0x29ac34)) - (double(cpu.rdf32(0x29ac34)) - e) * double(power));
    }
    else
    {
        const float scaled = float(std::log(double(power)) * double(cpu.rdf32(0x2c1aec)));
        const int idx = _mm_cvttss_si32(_mm_set_ss(scaled));
        const uint32_t offset = uint32_t(idx) * 4u;
        const double frac = double(scaled) - double(idx);
        const double w = double(cpu.rdf32(0x29ac34)) - frac;
        out_a = float(w * double(cpu.rdf32(0x2132c8 + offset)) + frac * double(cpu.rdf32(0x2132cc + offset)));
        out_b = float(w * double(cpu.rdf32(0x213248 + offset)) + frac * double(cpu.rdf32(0x21324c + offset)));
    }
}

bool flush_lighting_fast(Cpu& cpu, XboxGraphics* graphics, std::ostream& log, uint32_t device, uint32_t dirty)
{
    if (!graphics || graphics->is_checking_geometry()) return false;
    if (cpu.rd32(0x214f24) != 0) return false; // Two-sided lighting falls back to full SDK path.
    graphics->consume_commands_inline(cpu, log);
    if (dirty & 0x1000)
    {
        const bool spec_on = cpu.rd32(0x214e8c) != 0 || (cpu.rd8(device + 8) & 0x40) != 0;
        const uint32_t decl = cpu.rd32(cpu.rd32(device + 0x794) + 4);
        const bool fixed_lighting = !(decl & 0x12) && cpu.rd32(0x214e88) != 0 && ((cpu.rd32(device + 0x1928) & ~0x10u) != 1);
        if (!fixed_lighting)
        {
            graphics->set_lighting_off_direct(spec_on);
        }
        else
        {
            uint32_t lc = 1;
            if (spec_on)
            {
                if (cpu.rd32(0x214e90) && cpu.rd32(device + 0x7cc)) lc = 0x10001;
                const uint32_t power_bits = cpu.rd32(device + 0xf40);
                static uint32_t cached_power_bits = 0xffffffffu;
                static std::array<float, 6> cached_spec{};
                if (power_bits != cached_power_bits)
                {
                    float power;
                    std::memcpy(&power, &power_bits, 4);
                    float a0, b0, a1, b1;
                    eval_specular_pair(cpu, power, a0, b0);
                    eval_specular_pair(cpu, power * cpu.rdf32(0x29ac44), a1, b1);
                    cached_spec = {a0, b0, (a0 + 1.0f) - b0, a1, b1, (a1 + 1.0f) - b1};
                    cached_power_bits = power_bits;
                }
                graphics->set_specular_parameters_direct(cached_spec);
            }
            uint32_t sources = 0;
            if (cpu.rd32(0x214e94) != 0)
            {
                sources = cpu.rd32(0x214e98);
                for (unsigned slot = 1; slot < 8; ++slot)
                    sources = (sources << 2) | cpu.rd32(0x214e98 + slot * 4);
                if (!(decl & 0x400)) sources &= 0xffffffaa;
                if (!(decl & 0x800)) sources &= 0xffffff55;
                if (!(decl & 0x1000)) sources &= 0xffffaaff;
                if (!(decl & 0x2000)) sources &= 0xffff55ff;
            }
            cpu.wr32(device + 0x7d0, sources);
            const uint32_t packed = cpu.rd32(0x214ebc);
            const auto* mat = reinterpret_cast<const float*>(cpu.host(device + 0xf00));
            const float factor = cpu.rdf32(0x2a2844);
            const float amb[3] = {
                float((packed >> 16) & 255) * factor,
                float((packed >> 8) & 255) * factor,
                float(packed & 255) * factor
            };
            std::array<float, 3> scene_amb{};
            std::array<float, 4> mat_em{};
            if (sources & 0xc)
            {
                scene_amb = {mat[12], mat[13], mat[14]};
                mat_em = {amb[0], amb[1], amb[2], mat[3]};
            }
            else
            {
                const bool vc = (sources & 3) != 0;
                const float c = vc ? 1.0f : 0.0f;
                for (int ch = 0; ch < 3; ++ch)
                {
                    float v = amb[ch] * mat[4 + ch];
                    if (!vc) v += mat[12 + ch];
                    scene_amb[ch] = v;
                    mat_em[ch] = c;
                }
                mat_em[3] = mat[3];
            }
            graphics->set_front_material_direct(lc, true, true, sources, scene_amb, mat_em);
        }
    }
    if (dirty & 0xff8000)
    {
        const uint32_t cm_sources = cpu.rd32(device + 0x7d0);
        graphics->set_light_mask_direct(cpu.rd32(device + 0x7cc));
        const auto* mat = reinterpret_cast<const float*>(cpu.host(device + 0xf00));
        const auto* view = reinterpret_cast<const float*>(cpu.host(device + 0xc60));
        const auto* slots = reinterpret_cast<const uint32_t*>(cpu.host(device + 0x7ac));
        const bool color_dirty = (dirty & 0x8000) != 0;
        for (unsigned bank = 0; bank < 8; ++bank)
        {
            const uint32_t light_addr = slots[bank];
            if (!light_addr) continue;
            const bool bank_dirty = (dirty & (0x10000u << bank)) != 0;
            if (!bank_dirty && !color_dirty) continue;
            const auto* lp = reinterpret_cast<const float*>(cpu.host(light_addr));
            const auto* li = reinterpret_cast<const uint32_t*>(cpu.host(light_addr));
            float colors[9];
            // Ambient (light+0x24, mat+0x10), Diffuse (light+0x04, mat+0x00), Specular (light+0x14, mat+0x20)
            static constexpr unsigned src_idx[3] = {9, 1, 5};
            static constexpr unsigned mat_idx[3] = {4, 0, 8};
            for (unsigned g = 0; g < 3; ++g)
            {
                const bool copy = (cm_sources & (0xcu << (2 * g))) != 0;
                for (unsigned c = 0; c < 3; ++c)
                    colors[g * 3 + c] = copy ? lp[src_idx[g] + c] : (lp[src_idx[g] + c] * mat[mat_idx[g] + c]);
            }
            graphics->set_light_bank_fields_direct(bank, 0, colors, 9);
            graphics->record_light_color_call();
            if (!bank_dirty) continue;
            const uint32_t type = li[0];
            if (type == 3)
            {
                const float lx = lp[0x1b], ly = lp[0x1c], lz = lp[0x1d];
                float dx = lx * view[0] + ly * view[4] + lz * view[8];
                float dy = lx * view[1] + ly * view[5] + lz * view[9];
                float dz = lx * view[2] + ly * view[6] + lz * view[10];
                const float len2 = dx * dx + dy * dy + dz * dz;
                if (len2 > 0.0f)
                {
                    const float inv = 1.0f / std::sqrt(len2);
                    dx *= inv; dy *= inv; dz *= inv;
                }
                float hx = dx, hy = dy, hz = dz - 1.0f;
                const float hlen2 = hx * hx + hy * hy + hz * hz;
                if (hlen2 > 0.0f)
                {
                    const float hinv = 1.0f / std::sqrt(hlen2);
                    hx *= hinv; hy *= hinv; hz *= hinv;
                }
                float range_f;
                const uint32_t range_bits = 0x7149f2cau;
                std::memcpy(&range_f, &range_bits, 4);
                const float dir_block[7] = {range_f, hx, hy, hz, dx, dy, dz};
                graphics->set_light_bank_fields_direct(bank, 9, dir_block, 7);
            }
            else
            {
                const float range_f = lp[0x13];
                graphics->set_light_bank_fields_direct(bank, 9, &range_f, 1);
                const float px = lp[0x0d], py = lp[0x0e], pz = lp[0x0f];
                const float pos_att[6] = {
                    px * view[0] + py * view[4] + pz * view[8] + view[12],
                    px * view[1] + py * view[5] + pz * view[9] + view[13],
                    px * view[2] + py * view[6] + pz * view[10] + view[14],
                    lp[0x15], lp[0x16], lp[0x17]
                };
                graphics->set_light_bank_fields_direct(bank, 23, pos_att, 6);
                if (type == 2)
                {
                    const float lx = lp[0x1b], ly = lp[0x1c], lz = lp[0x1d];
                    const float dx = lx * view[0] + ly * view[4] + lz * view[8];
                    const float dy = lx * view[1] + ly * view[5] + lz * view[9];
                    const float dz = lx * view[2] + ly * view[6] + lz * view[10];
                    const float scale = (1.0f / std::sqrt(dx * dx + dy * dy + dz * dz)) * lp[0x21];
                    const float spot_block[7] = {
                        lp[0x1e], lp[0x1f], lp[0x20],
                        dx * scale, dy * scale, dz * scale,
                        lp[0x22]
                    };
                    graphics->set_light_bank_fields_direct(bank, 16, spot_block, 7);
                }
            }
        }
    }
    return true;
}

inline unsigned make_combiner_cache_key(Cpu& cpu, uint32_t device, XboxGraphics::CombinerCacheKey& key)
{
    uint32_t* w = key.words.data();
    for (unsigned s = 0; s < 4; ++s)
    {
        const auto* stage = reinterpret_cast<const uint32_t*>(cpu.host(0x214af0 + s * 0x80 + 0x30));
        std::memcpy(w + s * 9, stage, 36);
    }
    w[36] = cpu.rd32(0x214ec8);
    w[37] = cpu.rd32(0x214e8c);
    w[38] = cpu.rd32(0x214e60);
    w[39] = cpu.rd32(device + 8);
    w[40] = cpu.rd32(device + 12);
    w[41] = cpu.rd32(device + 16);
    w[42] = cpu.rd32(device + 20);
    w[43] = cpu.rd32(device + 24);
    const uint32_t vs = cpu.rd32(device + 0x794);
    w[44] = vs ? cpu.rd32(vs + 4) : 0u;
    uint32_t h = 2166136261u;
    for (unsigned i = 0; i < 45; ++i)
        h = (h ^ w[i]) * 16777619u;
    return (h ^ (h >> 16)) & 255u;
}

// 0x20ff90 applies SDK dirty-state groups in hardware submission order.
uint32_t flush_device_state(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                            XboxAudio& audio, std::ostream& log)
{
    struct Step { uint32_t mask, entry, after; unsigned shift; bool pass_mask; };
    // shift 8 tests BH, shift 0 tests BL, and the light-bank test uses all 32 bits.
    static constexpr Step steps[]{
        {0x100, 0x20e9d0, 0x20ffa9, 8, false}, {0x800, 0x212520, 0x20ffb5, 8, true},
        {0x4000, 0x20eb40, 0x20ffc2, 8, false}, {0xf, 0x20eec0, 0x20ffce, 0, true},
        {0x2000, 0x20f0b0, 0x20ffd9, 8, false}, {0x400, 0x20f290, 0x20ffe4, 8, false},
        {0xff1000, 0x20fa40, 0x20fff3, 0, true}, {0x200, 0x20fd90, 0x20ffff, 8, true}
    };
    unsigned i = 0;
    if (cpu.eip == 0x20ff90)
    {
        cpu.push32(cpu.r[3]);
        cpu.r[3] = cpu.rd32(0x214ae8);
        cpu.push32(cpu.r[6]);
        cpu.r[6] = cpu.rd32(0x214f88);
    }
    else
    {
        if (cpu.eip == 0x20ffb5)
        {
            cpu.r[3] = cpu.r[0];
            if (graphics && graphics->pending_combiner_capture)
            {
                graphics->consume_commands_inline(cpu, log);
                graphics->finish_combiner_capture(cpu.rd32(cpu.r[6] + 8), cpu.r[3]);
            }
        }
        while (i < std::size(steps) && steps[i].after != cpu.eip) ++i;
        if (i == std::size(steps)) return cpu.stop(cpu.eip, "Xbox dirty render state continuation");
        ++i;
    }
    for (; i < std::size(steps); ++i)
    {
        const auto& step = steps[i];
        const auto enabled = cpu.r[3] & step.mask;
        if (!enabled) continue;
        if (step.entry == 0x212520 && graphics && !graphics->is_checking_geometry())
        {
            if (cpu.rd32(cpu.r[6] + 0x784) != 0) continue;
            XboxGraphics::CombinerCacheKey key{};
            const unsigned slot = make_combiner_cache_key(cpu, cpu.r[6], key);
            graphics->consume_commands_inline(cpu, log);
            uint32_t dev_flags = key.words[39];
            uint32_t dirty = cpu.r[3];
            if (graphics->apply_combiner_cache(slot, key, dev_flags, dirty))
            {
                cpu.wr32(cpu.r[6] + 8, dev_flags);
                cpu.r[3] = dirty;
                continue;
            }
            graphics->begin_combiner_capture(slot, key, cpu.r[3]);
        }
        if (step.entry == 0x20eb40 && flush_shader_stages_fast(cpu, graphics, log, cpu.r[6])) continue;
        if (step.entry == 0x20eec0 && flush_texture_states_fast(cpu, graphics, log, cpu.r[6], cpu.r[3])) continue;
        if (step.entry == 0x20f0b0 && flush_fog_state_fast(cpu, graphics, log, cpu.r[6])) continue;
        if (step.entry == 0x20f290 && flush_texture_matrices_fast(cpu, graphics, log, cpu.r[6])) continue;
        if (step.entry == 0x20fa40 && flush_lighting_fast(cpu, graphics, log, cpu.r[6], cpu.r[3])) continue;
        if (step.entry == 0x20fd90 && flush_fixed_transforms_fast(cpu, graphics, log, cpu.r[6], cpu.r[3])) continue;
        if (step.mask == 0xff1000) x86_compare_flags<4>(cpu, enabled, 0);
        else x86_compare_flags<1>(cpu, enabled >> step.shift, 0);
        if (step.pass_mask) cpu.push32(cpu.r[3]);
        cpu.push32(cpu.r[6]);
        cpu.push32(step.after);
        if (step.entry != 0x20eec0 && step.entry != 0x20f290 && step.entry != 0x20fa40) return step.entry;
        if (graphics) graphics->consume_commands_inline(cpu, log);
        cpu.eip = step.entry;
        const auto next = step.entry == 0x20fa40
            ? write_dirty_light_banks(cpu, files, graphics, input, audio, log)
            : write_texture_states(cpu, files, graphics, input, audio, log);
        if (next != step.after) return next;
    }
    const auto clean = cpu.r[3] & 0xc0000070;
    x86_compare_flags<4>(cpu, clean, 0);
    cpu.r[6] = cpu.pop32();
    cpu.wr32(0x214ae8, clean);
    cpu.r[3] = cpu.pop32();
    return cpu.pop32();
}

uint32_t set_vertex_streams(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input, XboxAudio& audio, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox vertex streams without SDL");
    // CDevice_SetStateVB snapshots the dirty word before publishing a cleared
    // copy. Other dirty state is emitted first, including any SDK ring stalls.
    if (cpu.eip == 0x210010)
    {
        cpu.r[4] -= 12;
        cpu.push32(cpu.r[3]);
        const auto dirty = cpu.r[3] = cpu.rd32(0x214ae8);
        cpu.push32(cpu.r[6]);
        cpu.r[6] = cpu.r[1];
        cpu.wr32(cpu.r[4] + 16, cpu.r[6]);
        cpu.r[0] = dirty & ~0x50u;
        cpu.wr32(0x214ae8, cpu.r[0]);
        x86_compare_flags<4>(cpu, dirty & 0x3fffff8fu, 0);
        if (!cpu.zf)
        {
            cpu.push32(0x210038);
            cpu.eip = 0x20ff90;
            const auto next = flush_device_state(cpu, files, graphics, input, audio, log);
            if (next != 0x210038) return next;
        }
        cpu.eip = 0x210038;
    }
    if (cpu.eip == 0x210038)
    {
        if (!(cpu.r[3] & 0x40000000))
        {
            cpu.push32(cpu.r[7]);
            cpu.r[7] = cpu.rd32(cpu.r[4] + 0x1c);
            if ((cpu.r[3] & 0x40) || cpu.rd32(cpu.r[6] + 0x20) != cpu.r[7])
            {
                cpu.r[0] = cpu.rd32(cpu.r[6] + 0x794);
                cpu.r[1] = cpu.rd32(cpu.r[6] + 4);
                cpu.push32(cpu.r[5]);
                cpu.wr32(cpu.r[6] + 0x20, cpu.r[7]);
                cpu.r[5] = 0x4a2b68 + (cpu.rd32(cpu.r[0] + 4) & 16);
                cpu.wr32(cpu.r[4] + 0x10, cpu.r[0]);
                cpu.r[0] = cpu.rd32(cpu.r[6]);
                x86_compare_flags<4>(cpu, cpu.r[0], cpu.r[1]);
                if (!cpu.cf)
                {
                    cpu.push32(0x21007f);
                    return 0x20b9f0;
                }
                cpu.eip = 0x21007f;
            }
            else cpu.r[7] = cpu.pop32();
        }
        if (cpu.eip == 0x210038)
        {
            cpu.r[6] = cpu.pop32();
            cpu.r[3] = cpu.pop32();
        }
    }
    if (cpu.eip == 0x21007f)
    {
        const auto next = graphics->set_vertex_streams(cpu);
        if (next != 0x210122 && next != 0x21019b) return next;
    }
    const auto caller = finish_state_frame(cpu, 12, 4);
    if (caller != 0x20790d) return caller;
    cpu.eip = caller;
    return graphics->draw_indexed_vertices(cpu, log);
}

uint32_t multiply_transform(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream&)
{
    // The SDK holds all four result rows before storing, including in-place products.
    const auto sp = cpu.r[4], left = cpu.r[0] = cpu.rd32(sp + 8);
    const auto right = cpu.rd32(sp + 12), output = cpu.rd32(sp + 4);
    if ((left | right | output) & 15 || (std::max)({left, right, output}) > UINT32_MAX - 63)
        return 0x20bb94;
    const auto* rhs = reinterpret_cast<const float*>(cpu.host(right));
    const auto r0 = _mm_loadu_ps(rhs), r1 = _mm_loadu_ps(rhs + 4);
    const auto r2 = _mm_loadu_ps(rhs + 8), r3 = _mm_loadu_ps(rhs + 12);
    for (unsigned i = 0; i < 4; ++i)
    {
        const auto row = _mm_loadu_ps(reinterpret_cast<const float*>(cpu.host(left + 16 * i)));
        const auto x = _mm_mul_ps(_mm_shuffle_ps(row, row, 0), r0);
        const auto y = _mm_mul_ps(_mm_shuffle_ps(row, row, 0x55), r1);
        cpu.xmm[0] = _mm_mul_ps(_mm_shuffle_ps(row, row, 0xaa), r2);
        cpu.xmm[1] = _mm_mul_ps(_mm_shuffle_ps(row, row, 0xff), r3);
        cpu.xmm[2 + i] = _mm_add_ps(_mm_add_ps(_mm_add_ps(x, y), cpu.xmm[0]), cpu.xmm[1]);
        // Keep the SDK instruction order for exceptional NaN payload propagation.
        if (_mm_movemask_ps(_mm_cmpunord_ps(cpu.xmm[2 + i], cpu.xmm[2 + i]))) return 0x20bb94;
    }
    for (unsigned i = 0; i < 4; ++i)
        _mm_storeu_ps(reinterpret_cast<float*>(cpu.host(output + 16 * i)), cpu.xmm[2 + i]);
    cpu.r[1] = output;
    if (graphics) graphics->record_transform(true);
    const auto caller = cpu.pop32();
    cpu.r[4] += 12;
    return caller;
}


uint32_t write_transform_packet(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream&)
{
    const auto sp = cpu.r[4], output = cpu.r[0] = cpu.rd32(sp + 4);
    cpu.r[1] = cpu.rd32(sp + 8);
    cpu.wr32(output, cpu.r[1]);
    const auto source = cpu.rd32(sp + 12);
    // Overlapping reads and writes must keep the original scalar instruction order.
    const auto intersects = [](uint32_t a, unsigned n, uint32_t b, unsigned m) {
        return a < uint64_t(b) + m && b < uint64_t(a) + n;
    };
    if (output > UINT32_MAX - 67 || source > UINT32_MAX - 63 ||
        intersects(output, 68, source, 64) || intersects(source, 64, X86_MMIO_PAGE, 4096) ||
        intersects(output, 68, X86_MMIO_PAGE, 4096))
        return 0x20b1fa;
    const auto* src = reinterpret_cast<const float*>(cpu.host(source));
    auto a = _mm_loadu_ps(src), b = _mm_loadu_ps(src + 4), c = _mm_loadu_ps(src + 8), d = _mm_loadu_ps(src + 12);
    _MM_TRANSPOSE4_PS(a, b, c, d);
    auto* dst = reinterpret_cast<float*>(cpu.host(output + 4));
    _mm_storeu_ps(dst, a);
    _mm_storeu_ps(dst + 4, b);
    _mm_storeu_ps(dst + 8, c);
    _mm_storeu_ps(dst + 12, d);
    cpu.r[2] = cpu.rd32(source + 44);
    cpu.r[1] = cpu.rd32(source + 60);
    if (graphics) graphics->record_transform(false);
    const auto caller = cpu.pop32();
    cpu.r[4] += 12;
    return caller;
}

template<class Real>
void prepare_inverse_transform(Cpu& cpu, const std::array<float, 16>& matrix, uint32_t sp)
{
    // The SDK spills five 2x2 minors to float before constructing the adjugate.
    // Other intermediates keep the precision selected by the Xbox x87 control word.
    Real m[16];
    std::copy(matrix.begin(), matrix.end(), m);
    const Real lo01 = float(m[5] * m[0] - m[4] * m[1]);
    const Real lo02 = float(m[9] * m[0] - m[8] * m[1]);
    const Real lo03 = m[0] * m[13] - m[12] * m[1];
    const Real lo12 = m[9] * m[4] - m[8] * m[5];
    const Real lo13 = m[13] * m[4] - m[12] * m[5];
    const Real lo23 = m[13] * m[8] - m[12] * m[9];
    const Real hi01 = m[2] * m[7] - m[6] * m[3];
    const Real hi02 = m[2] * m[11] - m[10] * m[3];
    const Real hi03 = m[2] * m[15] - m[14] * m[3];
    const Real hi12 = float(m[6] * m[11] - m[10] * m[7]);
    const Real hi13 = float(m[6] * m[15] - m[14] * m[7]);
    const Real hi23 = float(m[10] * m[15] - m[14] * m[11]);

    const Real first = (hi23 * m[5] - hi13 * m[9]) + hi12 * m[13];
    const float adj[16]{
        float(first), float((hi03 * m[9] - hi02 * m[13]) - hi23 * m[1]),
        float((hi13 * m[1] - hi03 * m[5]) + hi01 * m[13]),
        float((hi02 * m[5] - hi01 * m[9]) - hi12 * m[1]),
        float((hi13 * m[8] - hi12 * m[12]) - hi23 * m[4]),
        float((hi23 * m[0] - hi03 * m[8]) + hi02 * m[12]),
        float((m[4] * hi03 - hi01 * m[12]) - hi13 * m[0]),
        float((hi12 * m[0] - hi02 * m[4]) + hi01 * m[8]),
        float((lo23 * m[7] - lo13 * m[11]) + lo12 * m[15]),
        float((lo03 * m[11] - lo02 * m[15]) - lo23 * m[3]),
        float((lo13 * m[3] - lo03 * m[7]) + lo01 * m[15]),
        float((lo02 * m[7] - lo01 * m[11]) - lo12 * m[3]),
        float((m[10] * lo13 - m[14] * lo12) - m[6] * lo23),
        float((m[2] * lo23 - m[10] * lo03) + m[14] * lo02),
        float((m[6] * lo03 - m[14] * lo01) - m[2] * lo13),
        float((m[2] * lo12 - m[6] * lo02) + m[10] * lo01)
    };
    const Real determinant = ((adj[3] * m[12] + adj[2] * m[8]) + adj[1] * m[4]) + adj[0] * m[0];
    // Preserve the locals and popped FPU register values left at 0x20c18f.
    const float locals[]{adj[7], adj[5], adj[6], adj[1], adj[2], adj[3], adj[4], adj[0],
        matrix[8], matrix[4], float(hi12), float(hi13), matrix[0],
        adj[8], adj[12], adj[9], adj[13], adj[10], adj[14], adj[11], adj[15]};
    std::memcpy(cpu.host(sp), locals, sizeof(locals));
    cpu.wrf32(sp + 0x5c, float(determinant));
    cpu.st(0) = hi12 * m[13];
    cpu.st(1) = first;
    cpu.st(2) = m[9];
    cpu.st(3) = hi01 * m[8];
    cpu.st(4) = hi13 * m[0];
    cpu.st(5) = hi03 * m[8];
    cpu.st(6) = adj[0] * m[0];
    cpu.st(7) = determinant;
    std::memcpy(&cpu.r[0], &matrix[13], 4);
    std::memcpy(&cpu.r[1], &matrix[8], 4);
    std::memcpy(&cpu.r[2], &matrix[12], 4);
}

uint32_t inverse_transform(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream&)
{
    const auto sp = cpu.r[4] -= 0x54;
    const auto source = cpu.rd32(sp + 0x5c);
    const auto precision = cpu.fcw & 0x300;
    if ((cpu.fcw & 0xc3f) != 0x3f || (precision != 0 && precision != 0x200) ||
        sp > UINT32_MAX - 0x64 || source > UINT32_MAX - 63 ||
        (source < sp + 0x64 && uint64_t(source) + 64 > sp) ||
        (source < X86_MMIO_PAGE + 4096 && uint64_t(source) + 64 > X86_MMIO_PAGE))
        return 0x20be43;
    std::array<float, 16> matrix;
    std::memcpy(matrix.data(), cpu.host(source), sizeof(matrix));
    for (float value : matrix)
    {
        // The retail x87 has a wider exponent range than SSE single precision.
        // Keep very large, tiny and non-finite inputs on the original path.
        uint32_t bits;
        std::memcpy(&bits, &value, 4);
        bits &= 0x7fffffff;
        if (bits && (bits < 0x39800000 || bits > 0x45800000)) return 0x20be43;
    }
    if (precision) prepare_inverse_transform<double>(cpu, matrix, sp);
    else prepare_inverse_transform<float>(cpu, matrix, sp);
    if (graphics) graphics->record_inverse_transform();
    return 0x20c18f;
}

uint32_t bind_texture(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox texture binding without SDL");
    return graphics->bind_texture(cpu, log);
}

// The depth-format jump table writes the SDK's depth scale and leaves the
// output pointer in a format-specific register. The following call stores
// the depth pitch alongside it before reserving the surface binding packet.
uint32_t prepare_bound_depth(Cpu& cpu)
{
    const auto depth = cpu.rd32(cpu.r[4] + 4);
    const auto format = cpu.rd8(depth + 13);
    if (format < 0x2a || format > 0x31) return 0x20c760;
    const auto index = format - 0x2au;
    const auto branch = cpu.rd32(0x20c7a8 + index * 4);
    const auto output = cpu.rd32(cpu.r[4] + 8);
    uint32_t scale;
    switch (branch)
    {
    case 0x20c772: scale = 0x477fff00; break;
    case 0x20c77f: scale = 0x4b7fffff; break;
    case 0x20c78c: scale = 0x43fff800; break;
    case 0x20c799: scale = 0x7149f2ca; break;
    default: return 0x20c760;
    }
    cpu.r[0] = branch == 0x20c77f ? output : depth;
    cpu.r[1] = branch == 0x20c78c ? output : index;
    if (branch == 0x20c772 || branch == 0x20c799) cpu.r[2] = output;
    x86_compare_flags<4>(cpu, format, 0x2a);
    cpu.wr32(output, scale);
    auto next = cpu.pop32();
    cpu.r[4] += 8;
    if (next != 0x205e5a) return next;

    cpu.push32(cpu.r[3]);
    cpu.push32(0x205e60);
    cpu.push32(cpu.r[6]);
    cpu.r[6] = cpu.rd32(cpu.r[4] + 8);
    const auto extent = cpu.rd32(cpu.r[6] + 16);
    if (extent)
    {
        cpu.r[0] = ((extent >> 24) + 1) * 64;
    }
    else
    {
        const auto descriptor = cpu.rd32(cpu.r[6] + 12);
        cpu.r[1] = (descriptor >> 20) & 15;
        cpu.r[2] = 1u << cpu.r[1];
        const auto storage = (descriptor >> 8) & 255;
        if (storage == 12) cpu.r[0] = cpu.r[2] * 2;
        else if (storage == 14 || storage == 15) cpu.r[0] = cpu.r[2] * 4;
        else cpu.r[0] = ((cpu.rd8(0x212ae0 + storage) & 0x3c) * cpu.r[2]) >> 3;
    }
    cpu.r[6] = cpu.pop32();
    next = cpu.pop32();
    cpu.r[4] += 4;
    if (next != 0x205e60) return next;
    cpu.wr32(cpu.r[7] + 0x94c, cpu.r[0]);
    return 0x205e66;
}

uint32_t reserve_surface_binding(Cpu& cpu, XboxGraphics* graphics)
{
    cpu.r[0] = cpu.rd32(cpu.r[7]);
    x86_compare_flags<4>(cpu, cpu.r[0], cpu.rd32(cpu.r[7] + 4));
    if (!cpu.cf)
    {
        cpu.push32(0x205e72);
        return 0x20b9f0;
    }
    x86_compare_flags<4>(cpu, cpu.r[3], cpu.r[6]);
    cpu.r[1] = cpu.rd32(cpu.r[5] + 4);
    cpu.r[2] = cpu.r[0];
    cpu.wr32(cpu.r[4] + 24, cpu.r[1]);
    if (!cpu.zf) cpu.r[0] = cpu.rd32(cpu.r[3] + 4);
    cpu.wr32(cpu.r[4] + 16, cpu.zf ? cpu.r[6] : cpu.r[0]);
    cpu.wr32(cpu.r[4] + 20, 2);
    cpu.r[5] = 0x40100;
    cpu.r[3] = 0x40110;
    return graphics ? graphics->write_surface_bindings(cpu) : 0x205ea0;
}

// SetRenderTarget keeps a binding reference in bits 19..22 of each Xbox
// resource header. A surface view also holds its parent while bound.
uint32_t bind_surface_resources(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream&)
{
    const auto retain = [&](uint32_t resource, uint32_t caller) {
        cpu.push32(resource);
        cpu.push32(caller);
        cpu.r[0] = cpu.rd32(cpu.r[4] + 4);
        cpu.r[1] = cpu.rd32(cpu.r[0]);
        if (!(cpu.r[1] & 0x780000))
        {
            cpu.r[1] &= 0x70000;
            if (cpu.r[1] == 0x50000)
            {
                cpu.r[1] = cpu.rd32(cpu.r[0] + 0x14);
                if (cpu.r[1]) cpu.wr32(cpu.r[1], cpu.rd32(cpu.r[1]) + 0x80000);
            }
        }
        const auto old = cpu.rd32(cpu.r[0]);
        const auto value = old + 0x80000u;
        cpu.wr32(cpu.r[0], value);
        x86_compare_flags<4>(cpu, value, 0);
        cpu.cf = value < old;
        cpu.of = ((old ^ value) & (0x80000u ^ value)) >> 31;
        const auto next = cpu.pop32();
        cpu.r[4] += 4;
        return next;
    };
    const auto release = [&](uint32_t slot, uint32_t caller) {
        // The outgoing surface (or parent) receives the current GPU fence tag.
        const auto parent = cpu.rd32(cpu.r[0] + 0x14);
        cpu.wr32((parent ? parent : cpu.r[0]) + 8, cpu.rd32(cpu.r[7] + 0x2c));
        cpu.r[2] = cpu.rd32(cpu.r[7] + slot);
        cpu.push32(cpu.r[2]);
        cpu.push32(caller);
        cpu.push32(cpu.r[6]);
        cpu.r[6] = cpu.rd32(cpu.r[4] + 8);
        cpu.r[0] = cpu.rd32(cpu.r[6]);
        cpu.r[1] = cpu.r[0] & 0x780000;
        if (cpu.r[1] == 0x80000)
        {
            if ((cpu.r[0] & 0x70000) == 0x50000)
            {
                cpu.r[0] = cpu.rd32(cpu.r[6] + 0x14);
                if (cpu.r[0])
                {
                    cpu.r[1] = cpu.r[2] = cpu.rd32(cpu.r[0]) - 0x80000;
                    cpu.wr32(cpu.r[0], cpu.r[2]);
                    if (!(cpu.r[1] & 0x78ffff))
                    {
                        x86_compare_flags<4>(cpu, 0, 0);
                        cpu.push32(cpu.r[0]);
                        cpu.push32(0x208fa4);
                        return 0x208cf0u;
                    }
                }
            }
            cpu.r[0] = cpu.rd32(cpu.r[6]);
            if (!(cpu.r[0] & 0xffff))
            {
                x86_compare_flags<4>(cpu, 0, 0);
                cpu.push32(cpu.r[6]);
                cpu.push32(0x208fb3);
                return 0x208cf0u;
            }
        }
        const auto old = cpu.r[0];
        cpu.r[0] = old + 0xfff80000u;
        cpu.wr32(cpu.r[6], cpu.r[0]);
        x86_compare_flags<4>(cpu, cpu.r[0], 0);
        cpu.cf = cpu.r[0] < old;
        cpu.of = ((old ^ cpu.r[0]) & (0xfff80000u ^ cpu.r[0])) >> 31;
        cpu.r[6] = cpu.pop32();
        const auto next = cpu.pop32();
        cpu.r[4] += 4;
        return next;
    };

    cpu.r[4] -= 12;
    cpu.push32(cpu.r[3]);
    cpu.push32(cpu.r[5]);
    cpu.r[5] = cpu.rd32(cpu.r[4] + 24);
    cpu.push32(cpu.r[6]);
    cpu.r[6] = 0;
    cpu.push32(cpu.r[7]);
    cpu.r[7] = cpu.rd32(0x214f88);
    if (!cpu.r[5])
    {
        cpu.r[5] = cpu.rd32(cpu.r[7] + 0x1a04);
        cpu.wr32(cpu.r[4] + 32, cpu.r[5]);
    }
    if (graphics) graphics->record_surface_resources();
    auto next = retain(cpu.r[5], 0x205de9);
    if (next != 0x205de9) return next;
    cpu.r[0] = cpu.rd32(cpu.r[7] + 0x1a04);
    if (cpu.r[0])
    {
        next = release(0x1a04, 0x205e0e);
        if (next != 0x205e0e) return next;
    }
    cpu.r[0] = cpu.rd32(cpu.r[7] + 0x1a08);
    cpu.wr32(cpu.r[7] + 0x1a04, cpu.r[5]);
    if (cpu.r[0])
    {
        next = release(0x1a08, 0x205e39);
        if (next != 0x205e39) return next;
    }
    cpu.r[3] = cpu.rd32(cpu.r[4] + 36);
    cpu.wr32(cpu.r[7] + 0x1a08, cpu.r[3]);
    if (!cpu.r[3]) return reserve_surface_binding(cpu, graphics);
    next = retain(cpu.r[3], 0x205e4d);
    if (next != 0x205e4d) return next;
    cpu.r[0] = cpu.r[7] + 0x948;
    cpu.push32(cpu.r[0]);
    cpu.push32(cpu.r[3]);
    cpu.push32(0x205e5a);
    next = prepare_bound_depth(cpu);
    if (next != 0x205e66) return next;
    if (graphics) graphics->record_surface_depth();
    return reserve_surface_binding(cpu, graphics);
}

uint32_t write_surface_bindings(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream&)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox render target without SDL");
    return graphics->write_surface_bindings(cpu);
}

uint32_t set_dxt1_noise(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    cpu.push32(cpu.r[3]);
    cpu.r[3] = cpu.rd32(cpu.r[4] + 8);
    cpu.push32(cpu.r[6]);
    cpu.push32(cpu.r[7]);
    const auto device = cpu.r[7] = cpu.rd32(0x214f88);
    const auto surface = cpu.rd32(device + 0x1a04);
    const auto format_class = cpu.rd8(0x212ae0 + cpu.rd8(surface + 13)) & 0x3cu;
    cpu.r[2] = (cpu.r[2] & 0xffffff00) | format_class;
    cpu.r[6] = format_class == 0x20 ? cpu.r[3] : 0;
    cpu.r[0] = cpu.rd32(device + 8);
    cpu.r[1] = cpu.r[0] & 1;
    x86_compare_flags<4>(cpu, cpu.r[6], cpu.r[1]);
    if (!cpu.zf)
    {
        cpu.r[1] = cpu.rd32(device + 4);
        cpu.wr32(device + 8, cpu.r[0] ^ 1);
        const auto cursor = cpu.r[0] = cpu.rd32(device);
        x86_compare_flags<4>(cpu, cursor, cpu.r[1]);
        if (!cpu.cf)
        {
            cpu.push32(0x204829);
            return 0x20b9f0;
        }
        cpu.wr32(cursor, 0x40110);
        cpu.wr32(cursor + 4, 0);
        cpu.wr32(cursor + 8, 0x40100);
        cpu.wr32(cursor + 12, (cpu.r[6] << 5) | 8);
        cpu.r[0] = cursor + 16;
        cpu.wr32(device, cpu.r[0]);
        x86_compare_flags<4>(cpu, cpu.r[0], 0);
        cpu.cf = cpu.r[0] < cursor;
        cpu.of = ((cursor ^ cpu.r[0]) & (16u ^ cpu.r[0])) >> 31;
    }
    cpu.r[7] = cpu.pop32();
    cpu.r[6] = cpu.pop32();
    cpu.wr32(0x214f6c, cpu.r[3]);
    cpu.r[3] = cpu.pop32();
    const auto caller = cpu.pop32();
    cpu.r[4] += 4;
    return caller;
}

uint32_t surface_extent(const Cpu& cpu, uint32_t target, unsigned axis)
{
    const auto size = cpu.rd32(target + 16);
    if (size) return ((size >> (12 * axis)) & 0xfff) + 1;
    return 1u << ((cpu.rd32(target + 12) >> (20 + 4 * axis)) & 15);
}

uint32_t set_multisample_target(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream&)
{
    if (graphics) graphics->record_multisample_target();
    const auto device = cpu.r[1];
    cpu.r[4] -= 16;
    for (unsigned reg : {3u, 5u, 6u, 7u}) cpu.push32(cpu.r[reg]);
    const auto sp = cpu.r[4];
    cpu.wr32(sp + 24, cpu.r[2]);
    cpu.r[6] = device;
    const auto surface = cpu.rd32(device + 0x1a04);
    const auto back_buffer = cpu.rd32(device + 0x1a14);
    // Each SDK conversion spills a single-precision argument and uses CVTTSS2SI.
    auto convert = [&](double value, uint32_t return_pc)
    {
        const auto rounded = float(cpu.fround(value + cpu.rdf32(0x29ac44)));
        cpu.wrf32(sp - 4, rounded);
        cpu.wr32(sp - 8, return_pc);
        return uint32_t(_mm_cvttss_si32(_mm_set_ss(rounded)));
    };
    auto width = surface_extent(cpu, surface, 0), height = surface_extent(cpu, surface, 1);
    double scale_y;
    if (surface == back_buffer)
    {
        cpu.r[5] = cpu.rd32(0x214f58);
        cpu.wr32(sp + 16, cpu.rd32(device + 0x96c));
        cpu.wr32(sp + 20, cpu.rd32(device + 0x970));
        const auto source = cpu.rd32(device + 0x1a18);
        auto scaled = [&](unsigned axis, uint32_t return_pc)
        {
            const auto dimension = surface_extent(cpu, source, axis);
            cpu.wr32(sp + 28, dimension);
            return convert(cpu.fround(dimension * double(cpu.rdf32(sp + 16 + 4 * axis))), return_pc);
        };
        width = std::min(width, scaled(0, 0x2051c3));
        height = std::min(height, scaled(1, 0x205210));
        scale_y = cpu.rdf32(sp + 20);
        cpu.r[2] = back_buffer;
    }
    else
    {
        cpu.r[5] = cpu.rd32(0x214f5c);
        cpu.wrf32(sp + 16, 1.0f);
        scale_y = cpu.rdf32(0x29ac34);
        cpu.r[2] = width;
    }
    auto format = cpu.rd32(device + 0x1a0c);
    auto flags = cpu.rd32(device + 8) & ~0x8000u;
    if (cpu.r[5] && !(format & 0x200))
    {
        flags |= 0x8000;
        width = (width + 1) >> 1;
        const auto half = cpu.rdf32(0x29ac44);
        cpu.wrf32(sp + 16, float(cpu.fround(double(cpu.rdf32(sp + 16)) * half)));
        if (cpu.r[5] == 2)
        {
            height = (height + 1) >> 1;
            scale_y = cpu.fround(scale_y * half);
            format |= 0x2000;
        }
        else format |= 0x1000;
    }
    cpu.wr32(device + 8, flags);
    cpu.wr32(device + 0x954, width);
    cpu.wr32(device + 0x958, height);
    cpu.wr32(device + 0x95c, cpu.rd32(sp + 16));
    cpu.wrf32(device + 0x960, float(scale_y));
    const auto scale_x = cpu.rdf32(sp + 16);
    fpu_compare(cpu, scale_x, scale_y);
    cpu.r[1] = height;
    if (scale_x < scale_y) cpu.r[1] = cpu.rd32(sp + 16);
    else cpu.wrf32(sp + 16, float(scale_y));
    cpu.r[3] = format;
    cpu.r[7] = width;
    cpu.r[0] = cpu.rd32(device);
    const auto limit = cpu.rd32(device + 4);
    x86_compare_flags<4>(cpu, cpu.r[0], limit);
    if (!cpu.cf)
    {
        cpu.push32(0x205394);
        return 0x20b9f0;
    }
    const auto scale = cpu.rdf32(sp + 16);
    auto cursor = cpu.r[0];
    cpu.wr32(cursor, 0x40208);
    cpu.wr32(cursor + 4, format);
    cursor += 8;
    const auto previous = cpu.rdf32(device + 0x964);
    fpu_compare(cpu, previous, scale);
    if (previous != scale)
    {
        cpu.wr32(device + 0x964, cpu.rd32(sp + 16));
        const auto index = convert(cpu.fround(double(scale) + scale), 0x2053d2);
        cpu.wr32(device + 0x968, cpu.rd32(0x212b24 + 4 * index));
        cpu.wr32(sp + 20, cpu.rd32(0x214f64));
        cpu.wr32(0x214ae8, cpu.rd32(0x214ae8) | 0x10f);
        const auto scaled_line = cpu.fround(double(cpu.rdf32(sp + 20)) * scale);
        const auto line_width = convert(cpu.fround(scaled_line * cpu.rdf32(0x29b204)), 0x205418);
        cpu.wr32(cursor, 0x40380);
        cpu.wr32(cursor + 4, std::min(line_width, 0x1ffu));
        cursor += 8;
        cpu.r[2] = cpu.rd32(sp + 16);
    }
    cpu.r[3] = cpu.r[0] = cursor;
    cpu.wr32(device, cursor);
    cpu.r[1] = cpu.rd32(0x214f68);
    cpu.r[7] = (cpu.rd32(0x214f54) << 16) | cpu.r[1];
    if ((cpu.rd32(device + 8) & 0x8000) && cpu.rd32(0x214f50)) cpu.r[7] |= 1;
    x86_compare_flags<4>(cpu, cursor, cpu.rd32(device + 4));
    if (!cpu.cf)
    {
        cpu.push32(0x205462);
        return 0x20b9f0;
    }
    cpu.wr32(cursor, 0x41d7c);
    cpu.wr32(cursor + 4, cpu.r[7]);
    cpu.r[2] = cpu.rd32(device + 0x794);
    cpu.r[0] = cursor + 8;
    cpu.wr32(device, cpu.r[0]);
    x86_compare_flags<1>(cpu, cpu.rd8(cpu.r[2] + 4) & 2u, 0);
    if (!cpu.zf)
    {
        cpu.r[1] = device;
        cpu.push32(0x205483);
        return 0x208700;
    }
    cpu.r[0] = cpu.rd32(sp + 24);
    cpu.push32(cpu.r[0]);
    cpu.push32(0x20548d);
    return 0x2060d0;
}

// The viewport setter resets scissoring to the complete scaled viewport.
// Its zero-rectangle call never copies a guest rectangle array.
uint32_t reset_viewport_scissor(Cpu& cpu)
{
    cpu.r[4] -= 20;
    for (unsigned reg : {3u, 5u, 6u, 7u}) cpu.push32(cpu.r[reg]);
    const auto sp = cpu.r[4], device = cpu.rd32(0x214f88);
    cpu.r[5] = device;
    cpu.r[0] = cpu.rd32(device + 0x95c);
    cpu.r[1] = cpu.rd32(device + 0x960);
    cpu.wr32(sp + 16, cpu.r[0]);
    cpu.wr32(sp + 20, cpu.r[1]);
    const auto cursor = cpu.r[7] = cpu.rd32(device);
    x86_compare_flags<4>(cpu, cursor, cpu.rd32(device + 4));
    if (!cpu.cf)
    {
        cpu.push32(0x206bde);
        return 0x20b9f0;
    }
    uint32_t rect[4];
    constexpr uint32_t conversions[] = {0x206c15, 0x206c40, 0x206c6d, 0x206c98};
    for (unsigned i = 0; i < 4; ++i)
    {
        const auto value = cpu.rd32(device + 0xee0 + 4 * i);
        double coordinate = int32_t(value);
        if (int32_t(value) < 0) coordinate = cpu.fround(coordinate + cpu.rdf32(0x29ada8));
        const double scaled = cpu.fround(coordinate * cpu.rdf32(sp + 16 + (i & 1) * 4));
        const auto rounded = float(cpu.fround(scaled + cpu.rdf32(0x29ac44)));
        cpu.wrf32(sp - 4, rounded);
        cpu.wr32(sp - 8, conversions[i]);
        rect[i] = uint32_t(_mm_cvttss_si32(_mm_set_ss(rounded)));
        if (i == 1) cpu.wr32(sp + 24, rect[i]);
    }
    cpu.wr32(cursor, 0x80200);
    cpu.wr32(cursor + 4, (rect[2] << 16) | rect[0]);
    cpu.wr32(cursor + 8, (rect[3] << 16) | rect[1]);
    cpu.wr32(cursor + 12, 0x402b4);
    cpu.wr32(cursor + 16, 0);
    cpu.wr32(cursor + 20, 0x402c0);
    cpu.wr32(cursor + 24, cpu.rd32(device + 0x954) << 16);
    cpu.wr32(cursor + 28, 0x402e0);
    cpu.wr32(cursor + 32, cpu.rd32(device + 0x958) << 16);
    cpu.wr32(device, cursor + 36);
    cpu.wr32(device + 0x1c00, 0);
    cpu.wr32(device + 0x1c04, 0);
    cpu.r[0] = cpu.r[1] = cpu.r[2] = 0;
    for (unsigned reg : {7u, 6u, 5u, 3u}) cpu.r[reg] = cpu.pop32();
    const auto locals = cpu.r[4];
    cpu.r[4] += 20;
    x86_compare_flags<4>(cpu, cpu.r[4], 0);
    cpu.cf = cpu.r[4] < locals;
    cpu.af = ((locals ^ 20u ^ cpu.r[4]) >> 4) & 1;
    cpu.of = ((locals ^ cpu.r[4]) & (20u ^ cpu.r[4])) >> 31;
    cpu.r[4] += 16;
    cpu.push32(0x2062d3);
    return 0x2043c0;
}

double scaled_viewport_component(const Cpu& cpu, uint32_t device, unsigned component)
{
    const auto bits = cpu.rd32(device + 0xee0 + 4 * component);
    double value = int32_t(bits);
    if (int32_t(bits) < 0) value = cpu.fround(value + cpu.rdf32(0x29ada8));
    return cpu.fround(value * cpu.rdf32(device + 0x95c + 4 * (component & 1)));
}

uint32_t write_viewport_transform(Cpu& cpu)
{
    const auto entry_sp = cpu.r[4];
    cpu.r[4] -= 36;
    const auto start = cpu.r[2];
    if (start > UINT32_MAX - 52 || (uint64_t(start) < uint64_t(entry_sp) + 4 && uint64_t(start) + 52 > entry_sp - 72))
    {
        x86_compare_flags<4>(cpu, entry_sp, 36);
        return 0x204e23;
    }
    cpu.push32(cpu.r[6]);
    cpu.r[6] = cpu.r[1];
    cpu.push32(cpu.r[7]);
    const auto device = cpu.r[6], sp = cpu.r[4];
    auto cursor = cpu.r[2];
    const bool programmable = (cpu.rd8(cpu.rd32(device + 0x794) + 4) & 0x12) != 0;
    const auto source = programmable ? cpu.rd32(0x214f88) : device;
    const auto flags = cpu.rd32(source + 8);
    auto origin = [&](unsigned axis)
    {
        const double value = cpu.fround(scaled_viewport_component(cpu, source, axis) + cpu.rdf32(source + 0xef8 + 4 * axis));
        return (flags & 0x8000) && cpu.rd32(0x214f50) ? cpu.fround(value - cpu.rdf32(0x29ac44)) : value;
    };
    const double x = origin(0), y = origin(1);
    if (programmable)
    {
        const auto offset = sp + 12, scale = sp + 28, scratch = sp - 28;
        cpu.wr32(sp - 4, scale);
        cpu.wr32(sp - 8, offset);
        cpu.wr32(sp - 12, 0x204e48);
        const float width = float(cpu.fround(scaled_viewport_component(cpu, source, 2) * cpu.rdf32(0x29ac44)));
        const float height = float(cpu.fround(scaled_viewport_component(cpu, source, 3) * cpu.rdf32(0x29ac94)));
        const double depth = cpu.rdf32(source + 0x948), near_z = cpu.rdf32(source + 0xef0);
        const float zscale = float(cpu.fround(cpu.fround(cpu.rdf32(source + 0xef4) - near_z) * depth));
        const float zoffset = float(cpu.fround(near_z * depth));
        cpu.wrf32(scratch, width);
        cpu.wrf32(scratch + 4, height);
        cpu.wrf32(scratch + 8, zoffset);
        cpu.wrf32(scratch + 12, zscale);
        cpu.wrf32(offset, float(cpu.fround(width + x)));
        cpu.wrf32(offset + 4, float(cpu.fround(-height + y)));
        cpu.wrf32(offset + 8, zoffset);
        cpu.wr32(offset + 12, 0);
        cpu.wrf32(scale, width);
        cpu.wrf32(scale + 4, height);
        cpu.wrf32(scale + 8, zscale);
        cpu.wr32(scale + 12, 0);
        cpu.r[1] = 0;
        cpu.r[2] = cpu.rd32(scale + 8);
        if (!(cpu.rd32(device + 8) & 0x200))
        {
            cpu.wr32(cursor, 0x100a20);
            std::memcpy(cpu.host(cursor + 4), cpu.host(offset), 16);
            cpu.wr32(cursor + 20, 0x100af0);
            std::memcpy(cpu.host(cursor + 24), cpu.host(scale), 16);
            cpu.r[2] = cpu.rd32(scale + 4);
            cursor += 40;
        }
        cpu.r[1] = cpu.rd8(device + 0x1c18);
    }
    else
    {
        cpu.r[1] = flags;
        cpu.r[2] = cpu.rd32(device + 0xee4);
        cpu.wr32(cursor, 0x100a20);
        cpu.wrf32(cursor + 4, float(x));
        cpu.wrf32(cursor + 8, float(y));
        cpu.wr32(cursor + 12, 0);
        cpu.wr32(cursor + 16, 0);
        cursor += 20;
    }
    const auto bounds = device + (programmable ? 0x1c10 : 0x1c08);
    if (!(cpu.rd8(device + 0x1c18) & (programmable ? 2u : 1u)))
    {
        if (cpu.rd32(0x214f2c) == 2)
        {
            const auto depth = cpu.rd32(device + 0x948);
            if (programmable) cpu.r[2] = depth;
            const double w = cpu.fround(double(cpu.rdf32(device + 0x944)) * cpu.rdf32(device + 0x93c));
            cpu.wr32(bounds + 4, depth);
            cpu.wrf32(bounds, float(cpu.fround(w * cpu.rdf32(device + 0x948))));
        }
        else if (programmable)
        {
            cpu.wr32(bounds, 0);
            cpu.wr32(bounds + 4, cpu.rd32(device + 0x948));
        }
        else
        {
            const double depth = cpu.rdf32(device + 0x948);
            cpu.wrf32(bounds, float(cpu.fround(cpu.rdf32(device + 0xef0) * depth)));
            cpu.wrf32(bounds + 4, float(cpu.fround(cpu.rdf32(device + 0xef4) * depth)));
        }
    }
    cpu.wrf32(cursor + 4, cpu.rdf32(bounds));
    cpu.wr32(cursor, 0x80394);
    cpu.r[0] = cursor + 12;
    cpu.wrf32(cursor + 8, cpu.rdf32(bounds + 4));
    cpu.r[7] = cpu.pop32();
    cpu.r[6] = cpu.pop32();
    const auto locals = cpu.r[4];
    cpu.r[4] += 36;
    x86_compare_flags<4>(cpu, cpu.r[4], 0);
    cpu.cf = cpu.r[4] < locals;
    cpu.af = ((locals ^ 36u ^ cpu.r[4]) >> 4) & 1;
    cpu.of = ((locals ^ cpu.r[4]) & (36u ^ cpu.r[4])) >> 31;
    return cpu.pop32();
}

uint32_t viewport_transform_packet(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    return write_viewport_transform(cpu);
}

uint32_t update_viewport_projection(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input, XboxAudio& audio, std::ostream& log)
{
    cpu.push32(cpu.r[5]);
    if (cpu.df) return 0x2043c1; // REP STOSD walks backwards with DF set.
    cpu.r[5] = cpu.r[4];
    cpu.r[4] = (cpu.r[4] & ~15u) - 0x5c;
    cpu.push32(cpu.r[7]);
    const auto sp = cpu.r[4], device = cpu.rd32(0x214f88);
    double x = cpu.fround(scaled_viewport_component(cpu, device, 2) * cpu.rdf32(0x29ac44));
    const double y = cpu.fround(scaled_viewport_component(cpu, device, 3) * cpu.rdf32(0x29ac94));
    cpu.wrf32(sp + 20, float(x));
    cpu.wrf32(sp + 12, float(y));
    cpu.wrf32(sp + 24, float(-y));
    const double zmin = cpu.rdf32(device + 0xef0), zmax = cpu.rdf32(device + 0xef4);
    const double depth = cpu.rdf32(device + 0x948);
    cpu.wrf32(sp + 16, float(cpu.fround(cpu.fround(zmax - zmin) * depth)));
    cpu.wrf32(sp + 28, float(cpu.fround(depth * zmin)));
    double vertical = cpu.rdf32(sp + 12), homogeneous = cpu.rdf32(0x29ac34);
    if (cpu.rd32(0x214f2c) == 2)
    {
        homogeneous = cpu.fround(cpu.rdf32(device + 0x944) * depth);
        x = cpu.fround(x * homogeneous);
        vertical = cpu.fround(vertical * homogeneous);
        for (unsigned offset : {16u, 20u, 24u, 28u})
            cpu.wrf32(sp + offset, float(cpu.fround(homogeneous * cpu.rdf32(sp + offset))));
    }
    const auto matrix = sp + 32;
    std::memset(cpu.host(matrix), 0, 64);
    cpu.wrf32(matrix, float(x));
    cpu.wrf32(matrix + 20, float(vertical));
    cpu.wr32(matrix + 40, cpu.rd32(sp + 16));
    cpu.wr32(matrix + 48, cpu.rd32(sp + 20));
    cpu.wr32(matrix + 52, cpu.rd32(sp + 24));
    cpu.wr32(matrix + 56, cpu.rd32(sp + 28));
    cpu.wrf32(matrix + 60, float(homogeneous));
    cpu.r[7] = matrix + 64;
    cpu.r[0] = matrix;
    cpu.r[1] = device + 0xca0;
    cpu.r[2] = device + 0x980;
    cpu.push32(matrix);
    cpu.push32(cpu.r[1]);
    cpu.push32(cpu.r[2]);
    cpu.push32(0x2044f1);
    // The last arithmetic instruction before the product is ADD EDX,0x980.
    x86_compare_flags<4>(cpu, cpu.r[2], 0);
    cpu.cf = cpu.r[2] < device;
    cpu.of = ((device ^ cpu.r[2]) & (0x980u ^ cpu.r[2])) >> 31;
    const auto next = multiply_transform(cpu, files, graphics, input, audio, log);
    if (next != 0x2044f1) return next;
    const auto dirty = cpu.rd32(0x214ae8) | 0x200;
    cpu.wr32(0x214ae8, dirty);
    x86_compare_flags<4>(cpu, dirty, 0);
    cpu.r[7] = cpu.pop32();
    cpu.r[4] = cpu.r[5];
    cpu.r[5] = cpu.pop32();
    return cpu.pop32();
}

uint32_t set_target_viewport(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input, XboxAudio& audio, std::ostream& log)
{
    if (graphics) graphics->record_target_viewport();
    cpu.r[4] -= 12;
    cpu.push32(cpu.r[5]);
    const auto viewport = cpu.r[5] = cpu.rd32(cpu.r[4] + 20);
    cpu.push32(cpu.r[6]);
    const auto device = cpu.r[6] = cpu.rd32(0x214f88);
    x86_compare_flags<4>(cpu, viewport, 0);
    if (viewport)
    {
        auto surface = cpu.rd32(device + 0x1a04);
        if (surface == cpu.rd32(device + 0x1a14)) surface = cpu.rd32(device + 0x1a18);
        cpu.push32(cpu.r[3]);
        cpu.push32(cpu.r[7]);
        const auto sp = cpu.r[4];
        const auto x = cpu.rd32(viewport), y = cpu.rd32(viewport + 4);
        cpu.wr32(sp + 20, x);
        cpu.wr32(sp + 24, y);
        auto clipped_end = [&](unsigned axis, uint32_t origin, uint32_t first_pc, uint32_t clamp_pc)
        {
            const auto end = std::min(origin + cpu.rd32(viewport + 8 + 4 * axis), surface_extent(cpu, surface, axis));
            const auto scale = cpu.rdf32(device + 0x95c + 4 * axis);
            const auto limit = cpu.rd32(device + 0x954 + 4 * axis);
            auto convert = [&](double value, uint32_t return_pc)
            {
                const auto rounded = float(cpu.fround(value));
                cpu.wrf32(sp - 4, rounded);
                cpu.wr32(sp - 8, return_pc);
                return uint32_t(_mm_cvttss_si32(_mm_set_ss(rounded)));
            };
            cpu.wr32(sp + 16, end);
            if (convert(cpu.fround(double(end) * scale) + cpu.rdf32(0x29ac44), first_pc) <= limit)
                return end;
            cpu.wr32(sp + 16, limit);
            double bound = int32_t(limit);
            if (int32_t(limit) < 0) bound = cpu.fround(bound + cpu.rdf32(0x29ada8));
            return convert(bound / scale, clamp_pc);
        };
        const auto right = clipped_end(0, x, 0x2061fd, 0x206222);
        const auto bottom = clipped_end(1, y, 0x206251, 0x206276);
        cpu.wr32(device + 0xee0, x);
        cpu.wr32(device + 0xeec, bottom - y);
        cpu.wr32(device + 0xee4, y);
        cpu.r[5] = right - x;
        cpu.wr32(device + 0xee8, cpu.r[5]);
        cpu.r[1] = cpu.rd32(viewport + 16);
        cpu.wr32(device + 0xef0, cpu.r[1]);
        cpu.r[2] = cpu.rd32(viewport + 20);
        cpu.wr32(device + 0xef4, cpu.r[2]);
        cpu.r[0] = cpu.rd32(0x214ae8) | 0x100;
        cpu.wr32(0x214ae8, cpu.r[0]);
        x86_compare_flags<4>(cpu, cpu.r[0], 0);
        cpu.r[7] = cpu.pop32();
        cpu.r[3] = cpu.pop32();
    }
    cpu.push32(0);
    cpu.push32(0);
    cpu.push32(0);
    cpu.push32(0x2062ce);
    const auto next = reset_viewport_scissor(cpu);
    if (next != 0x2043c0) return next;
    const auto projected = update_viewport_projection(cpu, files, graphics, input, audio, log);
    if (projected != 0x2062d3) return projected;
    cpu.r[0] = cpu.rd32(device);
    x86_compare_flags<4>(cpu, cpu.r[0], cpu.rd32(device + 4));
    if (!cpu.cf)
    {
        cpu.push32(0x2062df);
        return 0x20b9f0;
    }
    cpu.r[2] = cpu.r[0];
    cpu.r[1] = device;
    cpu.push32(0x2062e8);
    const auto written = write_viewport_transform(cpu);
    if (written != 0x2062e8) return written;
    cpu.wr32(device, cpu.r[0]);
    cpu.r[6] = cpu.pop32();
    cpu.r[5] = cpu.pop32();
    const auto locals = cpu.r[4];
    cpu.r[4] += 12;
    x86_compare_flags<4>(cpu, cpu.r[4], 0);
    cpu.cf = cpu.r[4] < locals;
    cpu.af = ((locals ^ 12u ^ cpu.r[4]) >> 4) & 1;
    cpu.of = ((locals ^ cpu.r[4]) & (12u ^ cpu.r[4])) >> 31;
    const auto caller = cpu.pop32();
    cpu.r[4] += 4;
    return caller;
}

uint32_t write_fence(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox fence without SDL");
    if (cpu.eip == 0x20b680) return graphics->begin_fence(cpu, log);
    return graphics->write_fence(cpu, log);
}

uint32_t get_visibility_result(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    if (graphics) graphics->retire_visibility(cpu, log, false);
    const auto slot = cpu.rd32(cpu.r[4] + 4);
    const auto device = cpu.r[1] = cpu.rd32(0x214f88);
    cpu.push32(cpu.r[6]);
    const auto page = cpu.r[6] = cpu.rd32(device + 0x7d4 + 4 * (slot >> 8));
    const auto address = cpu.r[0] = page + (slot & 255) * 16;
    cpu.r[2] = cpu.rd32(address + 12);
    cpu.r[6] = cpu.pop32();
    if (cpu.r[2] == UINT32_MAX)
    {
        if (graphics) graphics->record_busy_visibility();
        const auto tag = cpu.r[0] = cpu.rd32(address);
        const auto current = cpu.rd32(device + 0x2c);
        x86_compare_flags<4>(cpu, tag, current);
        if (tag == current)
        {
            cpu.push32(0);
            cpu.push32(0x205b29);
            return 0x20b680;
        }
        cpu.r[0] = 0x88760828;
    }
    else
    {
        cpu.r[1] = cpu.rd32(address + 8);
        cpu.r[2] = cpu.rd32(cpu.r[4] + 8);
        cpu.wr32(cpu.r[2], cpu.r[1]);
        cpu.r[1] = cpu.rd32(cpu.r[4] + 12);
        if (cpu.r[1])
        {
            cpu.r[2] = cpu.rd32(address);
            cpu.wr32(cpu.r[1], cpu.r[2]);
            cpu.r[0] = cpu.rd32(address + 4);
            cpu.wr32(cpu.r[1] + 4, cpu.r[0]);
        }
        cpu.r[0] = 0;
        x86_compare_flags<4>(cpu, 0u, 0u);
    }
    const auto caller = cpu.pop32();
    cpu.r[4] += 12;
    return caller;
}

uint32_t set_material(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream&)
{
    if (graphics) graphics->record_material_copy();
    cpu.push32(cpu.r[6]);
    cpu.r[6] = cpu.rd32(cpu.r[4] + 8);
    cpu.push32(cpu.r[7]);
    cpu.r[7] = cpu.rd32(0x214f88) + 0xf00;
    cpu.r[1] = 17;
    x86_movs<4>(cpu, 1);
    cpu.r[1] = cpu.rd32(0x214ae8) | 0x9000;
    x86_compare_flags<4>(cpu, cpu.r[1], 0u);
    cpu.r[7] = cpu.pop32();
    cpu.wr32(0x214ae8, cpu.r[1]);
    cpu.r[6] = cpu.pop32();
    const auto caller = cpu.pop32();
    cpu.r[4] += 4;
    return caller;
}

uint32_t set_texture_factor(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    const auto device = cpu.rd32(0x214f88);
    const auto factor = cpu.rd32(cpu.r[4] + 4);
    if (graphics && !graphics->is_checking_geometry() && !graphics->is_fragmented_strip() && !cpu.rd32(device + 0x784))
    {
        graphics->consume_commands_inline(cpu, log);
        graphics->set_texture_factor_direct(factor);
        cpu.wr32(0x214f40, factor);
        const auto caller = cpu.pop32();
        cpu.r[4] += 4;
        return caller;
    }
    cpu.push32(cpu.r[6]);
    cpu.r[6] = device;
    cpu.r[0] = cpu.rd32(device + 0x784);
    x86_compare_flags<4>(cpu, cpu.r[0], 0u);
    if (!cpu.r[0])
    {
        const auto ring = cpu.r[0] = cpu.rd32(device);
        const auto limit = cpu.rd32(device + 4);
        if (ring >= limit)
        {
            x86_compare_flags<4>(cpu, ring, limit);
            return 0x204728;
        }
        const auto ring_factor = cpu.r[1] = cpu.rd32(cpu.r[4] + 8);
        cpu.wr32(ring, 0x400a60);
        for (unsigned i = 0; i < 16; ++i) cpu.wr32(ring + 4 + 4 * i, ring_factor);
        cpu.r[0] = ring + 68;
        cpu.r[2] = 0;
        x86_compare_flags<4>(cpu, 0u, 0u);
        cpu.cf = cpu.r[0] < ring + 64;
        cpu.wr32(device, cpu.r[0]);
        cpu.wr32(0x214f40, ring_factor);
        if (graphics) graphics->consume_texture_factor(cpu, log, ring, factor);
    }
    else
    {
        cpu.r[0] = cpu.rd32(cpu.r[4] + 8);
        cpu.wr32(0x214f40, cpu.r[0]);
    }
    cpu.r[6] = cpu.pop32();
    const auto caller = cpu.pop32();
    cpu.r[4] += 4;
    return caller;
}

uint32_t set_texture_coordinates(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    const auto sp = cpu.r[4];
    cpu.push32(cpu.r[3]);
    const auto index = cpu.r[3] = cpu.rd32(sp + 8);
    cpu.push32(cpu.r[5]);
    cpu.push32(cpu.r[6]);
    const auto device = cpu.r[6] = cpu.rd32(0x214f88);
    cpu.push32(cpu.r[7]);
    const auto stage = cpu.r[7] = cpu.rd32(sp + 4);
    cpu.wr32(0x214b60 + 128 * stage, index);
    const auto start = cpu.r[0] = cpu.rd32(device);
    auto ring = start;
    cpu.r[1] = cpu.rd32(device + 4);
    cpu.r[2] = cpu.r[5] = 0;
    cpu.wr32(sp + 4, 0);
    cpu.wr32(sp + 8, index);
    x86_compare_flags<4>(cpu, ring, cpu.r[1]);
    if (ring >= cpu.r[1]) return 0x204af2;

    const auto mode = index >> 16;
    uint32_t generator = 0;
    if (mode)
    {
        cpu.wr32(ring, 0x41964 + 4 * stage);
        cpu.wr32(ring + 4, 0xff000000);
        ring += 8;
        cpu.wr32(sp + 8, stage);
        if (mode == 1 || mode == 3)
        {
            generator = mode == 1 ? 0x8511 : 0x8512;
            cpu.r[2] = 1;
            cpu.wr32(sp + 4, 1);
        }
        else generator = mode < 3 ? 0x2400 : 0x2401;
    }
    cpu.wr8(0x4a2b71 + stage, uint8_t(cpu.rd8(sp + 8) + 9));
    cpu.wr32(ring, (stage + 0xc03c) << 4);
    for (unsigned coordinate = 1; coordinate <= 3; ++coordinate)
        cpu.wr32(ring + 4 * coordinate, generator);
    cpu.wr32(device, ring + 16);
    const auto mask = cpu.rd32(device + 0x950);
    if (!mask && cpu.r[2]) cpu.wr32(0x214ae8, cpu.rd32(0x214ae8) | 0x200);
    cpu.r[1] = stage;
    const auto bit = 1u << (stage & 31);
    cpu.r[2] = cpu.r[2] ? bit : 0;
    cpu.wr32(device + 0x950, (mask & ~bit) | cpu.r[2]);
    cpu.r[0] = cpu.rd32(0x214ae8) | 0x47f;
    cpu.wr32(0x214ae8, cpu.r[0]);
    x86_compare_flags<4>(cpu, cpu.r[0], 0u);
    cpu.r[7] = cpu.pop32();
    cpu.r[6] = cpu.pop32();
    cpu.r[5] = cpu.pop32();
    cpu.r[3] = cpu.pop32();
    const auto caller = cpu.pop32();
    cpu.r[4] += 8;
    if (graphics) graphics->consume_texture_coordinates(cpu, log, stage, mode != 0, generator, start);
    return caller;
}

uint32_t set_device_transform(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput* input, XboxAudio&, std::ostream&)
{
    const uint32_t ret_205920 = cpu.rd32(cpu.r[4]);
    const uint32_t ret_16f8a0 = (ret_205920 == 0x16f8bbu) ? cpu.rd32(cpu.r[4] + 12u) : 0u;
    const auto slot = cpu.r[0] = cpu.rd32(cpu.r[4] + 4);
    cpu.r[2] = cpu.rd32(cpu.r[4] + 8);
    cpu.push32(cpu.r[3]);
    const auto device = cpu.r[3] = cpu.rd32(0x214f88);
    cpu.push32(cpu.r[6]);
    cpu.push32(cpu.r[7]);
    cpu.r[7] = device + 0xc60 + slot * 64;
    cpu.r[1] = 16;
    cpu.r[6] = cpu.r[2];
    x86_movs<4>(cpu, 1);
    if (slot == 6 && ret_16f8a0 && input && input->qol)
        input->qol->apply_turntable_world_transform(cpu, device + 0xc60 + 6 * 64, ret_16f8a0);
    cpu.r[1] = cpu.rd32(0x212c50 + 4 * slot);
    cpu.r[6] = cpu.rd32(0x214ae8) | cpu.r[1];
    cpu.wr32(0x214ae8, cpu.r[6]);
    x86_compare_flags<4>(cpu, slot, 1u);
    if (slot == 1) return 0x205964; // The projection also classifies depth and clip planes.
    cpu.r[7] = cpu.pop32();
    cpu.r[6] = cpu.pop32();
    cpu.r[3] = cpu.pop32();
    const auto caller = cpu.pop32();
    cpu.r[4] += 8;
    return caller;
}

uint32_t describe_fixed_vertices(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream&)
{
    if (graphics) graphics->record_fixed_declaration();
    const auto sp = cpu.r[4], output = cpu.r[0] = cpu.rd32(sp + 4);
    cpu.push32(cpu.r[3]);
    cpu.push32(cpu.r[6]);
    cpu.push32(cpu.r[7]);
    cpu.wr32(output + 4, 0);
    cpu.wr32(output + 16, 0);
    for (unsigned slot = 0; slot < 16; ++slot) cpu.wr32(output + 0x1c + slot * 16, 2);
    const auto format = cpu.rd32(sp + 8);
    uint32_t stride = 0;
    const auto attribute = [&](unsigned slot, uint32_t encoding, unsigned bytes) {
        cpu.wr32(output + 0x18 + slot * 16, stride);
        cpu.wr32(output + 0x1c + slot * 16, encoding);
        stride += bytes;
    };
    const auto position = format & 14;
    if (position)
    {
        // The position slot's offset is retained by the SDK.
        const bool transformed = position == 4;
        cpu.wr32(output + 0x1c, transformed ? 0x42 : 0x32);
        stride = transformed ? 16 : 12;
        if (transformed) cpu.wr32(output + 4, 2);
        if (position >= 6)
        {
            const auto weights = (position - 6) / 2 + 1;
            attribute(1, weights * 16 + 2, weights * 4);
        }
    }
    if (format & 0x10) attribute(2, 0x32, 12);
    if (format & 0x40)
    {
        attribute(3, 0x40, 4);
        cpu.wr32(output + 4, cpu.rd32(output + 4) | 0x400);
    }
    if (format & 0x80)
    {
        attribute(4, 0x40, 4);
        cpu.wr32(output + 4, cpu.rd32(output + 4) | 0x800);
    }
    auto dimensions = format >> 16;
    const auto sets = (format >> 8) & 15;
    cpu.wr32(sp + 4, dimensions);
    cpu.r[1] = 0x40;
    if (sets)
    {
        cpu.wr32(sp + 8, sets);
        cpu.push32(cpu.r[5]);
        uint32_t packed = 0;
        for (unsigned i = 0; i < sets; ++i)
        {
            const auto components = cpu.rd32(0x212f28 + 4 * (dimensions & 3));
            attribute(9 + i, components * 16 + 2, components * 4);
            packed |= components << ((i * 8) & 31);
            dimensions >>= 2;
        }
        cpu.wr32(output + 16, packed);
        cpu.wr32(sp + 4, dimensions);
        cpu.wr32(sp + 8, 0);
        cpu.r[1] = sets * 8;
        cpu.r[5] = cpu.pop32();
    }
    cpu.r[2] = stride;
    cpu.r[7] = cpu.pop32();
    cpu.r[6] = cpu.pop32();
    cpu.r[3] = cpu.pop32();
    x86_compare_flags<4>(cpu, 0u, 0u);
    const auto caller = cpu.pop32();
    cpu.r[4] += 8;
    return caller;
}

uint32_t set_vertex_shader(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    const auto handle = cpu.rd32(cpu.r[4] + 4);
    const auto dev = cpu.rd32(0x214f88);
    const auto old_desc = cpu.rd32(dev + 0x794);
    const auto old_flags = cpu.rd32(old_desc + 4);
    const auto old_texdim = cpu.rd32(old_desc + 0x10);
    // Keep programmable vertex shaders, RHW (transformed) shaders, and mode transitions
    // on the original SDK path so viewport/passthrough packets run verbatim.
    if (!graphics || graphics->is_checking_geometry() || graphics->is_fragmented_strip() ||
        (old_flags & 0x12) != 0)
    {
        cpu.push32(cpu.r[1]);
        return 0x2087f1;
    }
    uint32_t desc = 0;
    if (handle & 1)
    {
        if (cpu.rd8(handle + 3) & 0x10)
        {
            cpu.push32(cpu.r[1]);
            return 0x2087f1;
        }
        desc = handle - 1;
        if (cpu.rd32(desc + 4) & 0x12)
        {
            cpu.push32(cpu.r[1]);
            return 0x2087f1;
        }
    }
    else
    {
        if ((handle & 14) == 4)
        {
            cpu.push32(cpu.r[1]);
            return 0x2087f1;
        }
        desc = 0x217620;
        graphics->record_fixed_declaration();
        cpu.wr32(desc + 4, 0);
        cpu.wr32(desc + 16, 0);
        for (unsigned slot = 0; slot < 16; ++slot) cpu.wr32(desc + 0x1c + slot * 16, 2);
        uint32_t stride = 0;
        auto attr = [&](unsigned slot, uint32_t encoding, unsigned bytes) {
            cpu.wr32(desc + 0x18 + slot * 16, stride);
            cpu.wr32(desc + 0x1c + slot * 16, encoding);
            stride += bytes;
        };
        const auto position = handle & 14;
        if (position)
        {
            cpu.wr32(desc + 0x1c, 0x32);
            stride = 12;
            if (position >= 6)
            {
                const auto weights = (position - 6) / 2 + 1;
                attr(1, weights * 16 + 2, weights * 4);
            }
        }
        if (handle & 0x10) attr(2, 0x32, 12);
        uint32_t flags = 0;
        if (handle & 0x40) { attr(3, 0x40, 4); flags |= 0x400; }
        if (handle & 0x80) { attr(4, 0x40, 4); flags |= 0x800; }
        if (flags) cpu.wr32(desc + 4, flags);
        auto dimensions = handle >> 16;
        const auto sets = (handle >> 8) & 15;
        if (sets)
        {
            uint32_t packed = 0;
            for (unsigned i = 0; i < sets; ++i)
            {
                const auto components = cpu.rd32(0x212f28 + 4 * (dimensions & 3));
                attr(9 + i, components * 16 + 2, components * 4);
                packed |= components << ((i * 8) & 31);
                dimensions >>= 2;
            }
            cpu.wr32(desc + 16, packed);
        }
    }
    const auto new_flags = cpu.rd32(desc + 4);
    const auto new_texdim = cpu.rd32(desc + 0x10);
    uint32_t dirty = cpu.rd32(0x214ae8) | 0x70;
    if (old_texdim != new_texdim) dirty |= 0x400;
    if (old_flags != new_flags) dirty |= 0x1600;
    cpu.wr32(0x214ae8, dirty);
    cpu.wr32(dev + 0x794, desc);
    cpu.wr32(dev + 0x798, handle);
    cpu.wr32(dev + 0x79c, 0);
    graphics->consume_commands_inline(cpu, log);
    graphics->set_vertex_shader_defaults(new_flags);
    const auto caller = cpu.pop32();
    cpu.r[4] += 4;
    return caller;
}

uint32_t bind_mesh_stream(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const auto device = cpu.r[1] = cpu.rd32(0x214f88);
    cpu.push32(cpu.r[6]);
    cpu.push32(cpu.r[7]);
    const auto buffer = cpu.r[7] = cpu.rd32(cpu.r[4] + 16);
    if (buffer) cpu.wr32(buffer, cpu.rd32(buffer) + 0x80000);
    const auto slot = cpu.r[6] = cpu.rd32(cpu.r[4] + 12) * 12;
    if (const auto old = cpu.rd32(slot + 0x217450))
    {
        cpu.wr32(old + 8, cpu.rd32(device + 0x2c));
        cpu.r[0] = cpu.rd32(slot + 0x217450);
        cpu.r[1] = cpu.r[2] = cpu.rd32(cpu.r[0]) - 0x80000;
        cpu.wr32(cpu.r[0], cpu.r[2]);
        if (!(cpu.r[2] & 0x78ffff))
        {
            x86_compare_flags<4>(cpu, 0u, 0u);
            cpu.push32(cpu.r[0]);
            cpu.push32(0x208440);
            return 0x208cf0; // Retail resource destruction can call guest code.
        }
    }
    const auto old_stride = cpu.rd32(slot + 0x217448);
    const auto stride = cpu.r[0] = cpu.rd32(cpu.r[4] + 20);
    cpu.r[1] = cpu.rd32(0x214ae8) | (stride == old_stride ? 0x40u : 0x70u);
    cpu.wr32(slot + 0x217448, stride);
    cpu.wr32(slot + 0x217450, buffer);
    cpu.r[7] = cpu.pop32();
    cpu.wr32(0x214ae8, cpu.r[1]);
    cpu.r[6] = cpu.pop32();
    x86_compare_flags<4>(cpu, cpu.r[1], 0u);
    const auto caller = cpu.pop32();
    cpu.r[4] += 12;
    return caller;
}

uint32_t bind_mesh_indices(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    cpu.push32(cpu.r[6]);
    const auto device = cpu.r[6] = cpu.rd32(0x214f88);
    cpu.push32(cpu.r[7]);
    const auto buffer = cpu.r[7] = cpu.rd32(cpu.r[4] + 12);
    if (buffer) cpu.wr32(buffer, cpu.rd32(buffer) + 0x80000);
    cpu.wr32(0x214ae4, buffer ? cpu.rd32(buffer + 4) : 0);
    cpu.r[0] = cpu.rd32(device + 0x7a0);
    uint32_t base;
    if (cpu.r[0])
    {
        cpu.r[1] = cpu.r[2] = cpu.rd32(cpu.r[0]) - 0x80000;
        const auto references = cpu.r[2] & 0x78ffff;
        x86_compare_flags<4>(cpu, references, 0u);
        cpu.wr32(cpu.r[0], cpu.r[2]);
        if (!references)
        {
            cpu.push32(cpu.r[0]);
            cpu.push32(0x20694e);
            return 0x208cf0;
        }
        base = cpu.r[2] = cpu.rd32(cpu.r[4] + 16);
    }
    else
    {
        x86_compare_flags<4>(cpu, 0u, 0u);
        base = cpu.r[0] = cpu.rd32(cpu.r[4] + 16);
    }
    cpu.wr32(device + 0x7a0, buffer);
    cpu.r[7] = cpu.pop32();
    cpu.wr32(device + 0x1c, base);
    cpu.r[6] = cpu.pop32();
    const auto caller = cpu.pop32();
    cpu.r[4] += 8;
    return caller;
}

uint32_t set_mesh_vertex_state(Cpu& cpu)
{
    const uint32_t enable = cpu.rd8(cpu.r[4] + 4) != 0;
    cpu.r[1] = cpu.rd32(0x631c80);
    x86_compare_flags<4>(cpu, cpu.r[1], enable);
    if (cpu.r[1] != enable)
    {
        cpu.r[1] = cpu.rd32(0x214ae8) | 0x1200;
        cpu.wr32(0x631c80, enable);
        cpu.wr32(0x214ae8, cpu.r[1]);
        cpu.wr32(0x214e88, enable);
        x86_compare_flags<4>(cpu, cpu.r[1], 0u);
    }
    cpu.r[0] = 1;
    return cpu.pop32();
}

uint32_t mesh_vertex_state(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream&)
{
    if (cpu.eip == 0x16fcc0) return set_mesh_vertex_state(cpu);
    if (graphics) graphics->record_mesh_selection();
    const auto material = cpu.r[1];
    cpu.r[2] = cpu.rd32(material + 0x7c);
    const auto format = cpu.rd32(cpu.r[2] + cpu.r[0] * 0x48 + 0x28);
    if (format == 0x1c2)
    {
        cpu.r[0] = 0;
        x86_compare_flags<1>(cpu, 0u, 0u);
    }
    else if (format == 0x1d2)
    {
        cpu.r[2] = cpu.rd32(material + 0x8c);
        uint32_t stage = 0;
        while (int32_t(stage) < int32_t(cpu.r[2]) &&
               !(cpu.rd8(material + 0x94 + stage * 0x14) & 0x10))
            ++stage;
        const bool found = int32_t(stage) < int32_t(cpu.r[2]);
        cpu.r[1] = !found;
        cpu.r[0] = (stage & ~0xffu) | cpu.r[1];
        x86_compare_flags<1>(cpu, uint32_t(found), 0u);
    }
    else
    {
        const auto difference = format - 0x1c2;
        x86_compare_flags<4>(cpu, difference, 0x10u);
        cpu.r[0] = ((difference - 0x10) & ~0xffu) | 1;
    }
    const auto caller = cpu.pop32();
    if (caller != 0x1719f2) return caller;
    // Draw_original_material_meshes pushes the entire EAX, including its high
    // bytes, before calling the state setter. Both stack writes remain visible.
    cpu.push32(cpu.r[0]);
    cpu.push32(0x1719f8);
    return set_mesh_vertex_state(cpu);
}

uint32_t write_cull_mode(Cpu& cpu, XboxGraphics& graphics)
{
    cpu.push32(cpu.r[6]);
    const auto device = cpu.r[6] = cpu.rd32(0x214f88);
    const auto ring = cpu.r[0] = cpu.rd32(device);
    const auto limit = cpu.rd32(device + 4);
    x86_compare_flags<4>(cpu, ring, limit);
    if (ring >= limit) return 0x20462e; // MakeSpace resumes the SDK at 0x204633.

    graphics.record_cull_packet();
    const auto mode = cpu.r[1] = cpu.rd32(cpu.r[4] + 8);
    cpu.wr32(ring, 0x40308);
    cpu.wr32(ring + 4, mode != 0);
    if (mode)
    {
        cpu.push32(cpu.r[7]);
        const auto winding = cpu.rd32(0x214f38);
        cpu.wr32(ring + 8, 0x4039c);
        cpu.r[0] = ring + 16;
        cpu.r[7] = cpu.pop32();
        cpu.r[2] = 0x404u + (mode != winding);
        x86_compare_flags<4>(cpu, cpu.r[2], 0u);
        cpu.wr32(ring + 12, cpu.r[2]);
    }
    else
    {
        cpu.r[0] = ring + 8;
        x86_compare_flags<4>(cpu, cpu.r[0], 0u);
        cpu.af = ((ring ^ 8u ^ cpu.r[0]) >> 4) & 1;
        cpu.cf = cpu.r[0] < ring;
        cpu.of = (~(ring ^ 8u) & (ring ^ cpu.r[0])) >> 31;
    }
    cpu.wr32(device, cpu.r[0]);
    cpu.wr32(0x214f3c, mode);
    cpu.r[6] = cpu.pop32();
    const auto caller = cpu.pop32();
    cpu.r[4] += 4;
    return caller;
}

uint32_t mesh_culling(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput* input, XboxAudio&, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox mesh culling without SDL");
    if (cpu.eip == 0x204620)
    {
        if (!graphics->is_checking_geometry() && !graphics->is_fragmented_strip())
        {
            const auto mode = cpu.rd32(cpu.r[4] + 4);
            graphics->consume_commands_inline(cpu, log);
            graphics->set_cull_mode_direct(mode != 0, mode ? (0x404u + (mode != cpu.rd32(0x214f38))) : 0u);
            cpu.wr32(0x214f3c, mode);
            const auto caller = cpu.pop32();
            cpu.r[4] += 4;
            return caller;
        }
        const auto next = write_cull_mode(cpu, *graphics);
        graphics->consume_commands(cpu, log);
        return next;
    }
    const bool force_two_sided =
        input && input->qol && input->qol->should_disable_goods_culling(cpu.rd32(cpu.r[4]), cpu.r[7]);
    const auto view = force_two_sided ? 2u : (cpu.rd32(0x5ee23c) & 6);
    uint32_t mode = 0;
    if (view != 2)
    {
        cpu.r[1] = cpu.rd32(cpu.r[4] + 4);
        if (cpu.r[1] == 2 || cpu.r[1] == 3)
            mode = 0x900u + ((cpu.r[1] == 3) == (view == 4));
    }
    const auto previous = cpu.rd32(0x631d34);
    if (previous != mode || (force_two_sided && cpu.rd32(0x214f3c) != 0))
    {
        if (!graphics->is_checking_geometry() && !graphics->is_fragmented_strip())
        {
            cpu.wr32(0x631d34, mode);
            graphics->consume_commands_inline(cpu, log);
            graphics->set_cull_mode_direct(mode != 0, mode ? (0x404u + (mode != cpu.rd32(0x214f38))) : 0u);
            cpu.wr32(0x214f3c, mode);
            cpu.r[0] = (mode & ~0xffu) | 1u;
            return cpu.pop32();
        }
        if (mode)
        {
            cpu.r[0] = mode;
            cpu.r[1] = previous;
        }
        else cpu.r[0] = previous;
        x86_compare_flags<4>(cpu, previous, mode);
        cpu.push32(mode);
        cpu.wr32(0x631d34, mode);
        const auto after = mode == 0x901 ? 0x16fe25u : mode ? 0x16fe4cu : 0x16fe69u;
        cpu.push32(after);
        cpu.eip = 0x204620;
        const auto next = write_cull_mode(cpu, *graphics);
        graphics->consume_commands(cpu, log);
        if (next != after) return next;
    }
    cpu.r[0] = ((mode ? mode : previous) & ~0xffu) | 1;
    return cpu.pop32();
}

uint32_t prepare_material_mesh_draw(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics,
                                    XboxInput* input, XboxAudio& audio, std::ostream& log)
{
    const auto material = cpu.r[7], offset = cpu.r[5];
    if (cpu.eip == 0x1719f8)
    {
        cpu.r[2] = cpu.rd32(material + 0x7c);
        const auto flags = cpu.rd32(cpu.r[2] + offset) & 0x380;
        cpu.r[4] += 4;
        switch (flags)
        {
        case 0x080: cpu.r[0] = 0x1d2; break;
        case 0x100: cpu.r[0] = 0x1c2; break;
        case 0x180: cpu.r[0] = cpu.rd32(0x6317d8); break;
        case 0x200: cpu.r[0] = cpu.rd32(0x6317dc); break;
        default: cpu.r[0] = 0x112; break;
        }
        const auto previous = cpu.rd32(0x6318d8);
        if (previous != cpu.r[0])
        {
            x86_compare_flags<4>(cpu, previous, cpu.r[0]);
            cpu.push32(cpu.r[0]);
            cpu.wr32(0x6318d8, cpu.r[0]);
            cpu.push32(0x171a58);
            cpu.eip = 0x2087f0;
            const auto next = set_vertex_shader(cpu, files, graphics, input, audio, log);
            if (next != 0x171a58) return next;
        }
    }
    auto table = cpu.rd32(material + 0x7c);
    const bool alternate = cpu.rd32(table + offset + 0x14) == UINT32_MAX;
    cpu.r[0] = table + offset;
    cpu.r[6] = cpu.rd32(cpu.r[0] + (alternate ? 0x38 : 0x20));
    const auto old_stream = cpu.rd32(0x631da0);
    cpu.r[1] = alternate ? old_stream : table;
    if (cpu.r[6] != old_stream)
    {
        const auto stride = cpu.rd32(cpu.r[0] + 0x2c);
        cpu.r[alternate ? 1 : 2] = stride;
        cpu.push32(stride);
        cpu.push32(cpu.r[6]);
        cpu.push32(0);
        const auto after = alternate ? 0x171d43u : 0x171a83u;
        cpu.push32(after);
        const auto next = bind_mesh_stream(cpu, files, graphics, input, audio, log);
        if (next != after) return next;
        cpu.wr32(0x631da0, cpu.r[6]);
    }

    table = cpu.rd32(material + 0x7c);
    cpu.r[alternate ? 2 : 0] = table;
    cpu.r[6] = cpu.rd32(table + offset + (alternate ? 0x3c : 0x24));
    if (cpu.r[6] != cpu.rd32(0x631ae0))
    {
        cpu.push32(0);
        cpu.push32(cpu.r[6]);
        const auto after = alternate ? 0x171d60u : 0x171aa0u;
        cpu.push32(after);
        const auto next = bind_mesh_indices(cpu, files, graphics, input, audio, log);
        if (next != after) return next;
        cpu.wr32(0x631ae0, cpu.r[6]);
    }

    table = cpu.rd32(material + 0x7c);
    const auto mesh = table + offset, topology = cpu.rd32(0x628ce8);
    const auto index_base = cpu.rd32(0x214ae4);
    const auto factor = cpu.rd32(0x29abb8 + 8 * topology);
    const auto addend = cpu.rd32(0x29abbc + 8 * topology);
    cpu.r[6] = alternate ? addend : index_base;
    cpu.push32(alternate ? index_base : index_base + 2 * cpu.rd32(mesh + 0x18));
    const auto product = factor * cpu.rd32(mesh + 0x34);
    const auto count = product + addend;
    cpu.r[0] = alternate ? topology : mesh;
    cpu.r[1] = alternate ? count : topology;
    cpu.r[2] = alternate ? table : count;
    x86_compare_flags<4>(cpu, count, 0u);
    cpu.cf = count < product;
    cpu.af = ((product ^ addend ^ count) >> 4) & 1;
    cpu.of = (~(product ^ addend) & (product ^ count)) >> 31;
    cpu.push32(count);
    cpu.push32(topology);
    cpu.push32(alternate ? 0x171d91 : 0x171ad9);
    if (graphics) graphics->record_material_draw();
    // The normal SDL draw entry records the material and vehicle before submission.
    return 0x2078f0;
}

uint32_t finish_material_stages(Cpu& cpu)
{
    if (cpu.eip == 0x171742)
    {
        cpu.wr32(0x628d00, cpu.r[7]);
        if (int32_t(cpu.r[7]) < 4)
        {
            cpu.r[6] = cpu.r[7] * 128;
            cpu.r[5] = 0;
            cpu.r[3] = 1;
        }
    }
    while (int32_t(cpu.r[7]) < 4)
    {
        const auto stage = cpu.r[7], slot = cpu.r[6];
        if (cpu.eip != 0x171777 && cpu.rd32(0x631d80 + 4 * stage) != cpu.r[5])
        {
            x86_compare_flags<4>(cpu, cpu.rd32(0x631d80 + 4 * stage), cpu.r[5]);
            cpu.push32(cpu.r[5]);
            cpu.push32(stage);
            cpu.wr32(0x631d80 + 4 * stage, cpu.r[5]);
            cpu.push32(0x171777);
            return 0x206750;
        }
        if (cpu.rd32(slot + 0x631910) != cpu.r[3])
        {
            cpu.r[0] = cpu.rd32(0x214ae8) | 0x800;
            cpu.wr32(slot + 0x631910, cpu.r[3]);
            cpu.wr32(0x214ae8, cpu.r[0]);
            cpu.wr32(slot + 0x214b20, cpu.r[3]);
        }
        ++cpu.r[7];
        cpu.r[6] += 128;
        cpu.eip = 0x171760;
    }
    cpu.r[7] = cpu.pop32();
    cpu.r[6] = cpu.pop32();
    cpu.r[5] = cpu.pop32();
    cpu.r[3] = cpu.pop32();
    const auto old_sp = cpu.r[4];
    cpu.r[4] += 0x2c;
    x86_compare_flags<4>(cpu, cpu.r[4], 0u);
    cpu.cf = cpu.r[4] < old_sp;
    cpu.af = ((old_sp ^ 0x2c ^ cpu.r[4]) >> 4) & 1;
    cpu.of = (~(old_sp ^ 0x2cu) & (old_sp ^ cpu.r[4])) >> 31;
    return cpu.pop32();
}

uint32_t material_coordinates(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                              XboxAudio& audio, std::ostream& log)
{
    if (cpu.eip == 0x171742 || cpu.eip == 0x171777) return finish_material_stages(cpu);
    const auto sp = cpu.r[4], slot = cpu.r[6], stage = cpu.r[7];
    if (cpu.eip == 0x1713cc)
    {
        if (graphics) graphics->record_material_stage();
        const auto record = cpu.rd32(sp + 0x20);
        const auto flags = cpu.rd32(record + 0x94);
        uint32_t coordinates, dimensions;
        if (flags & 0x10)
        {
            cpu.r[2] = cpu.rd32(cpu.rd32(sp + 0x24));
            const bool cube = (cpu.rd8(cpu.r[2] + 12) & 2) != 0;
            cpu.r[5] = (cube ? 0x498828 : 0x498928) + stage * 64;
            coordinates = 0x30000;
            dimensions = cube ? 3 : cpu.r[3];
        }
        else
        {
            for (unsigned axis = 0; axis < 2; ++axis)
            {
                const auto bits = flags >> axis;
                const auto wrap = (bits & 4) ? cpu.r[3] : (bits & 1) ? 3u : 1u;
                cpu.r[2] = wrap;
                cpu.wr32(sp + 0x10, wrap);
                if (cpu.rd32(slot + 0x6318e0 + 4 * axis) != wrap)
                {
                    cpu.wr32(slot + 0x6318e0 + 4 * axis, wrap);
                    cpu.wr32(slot + 0x214af0 + 4 * axis, wrap);
                    cpu.wr32(0x214ae8, cpu.rd32(0x214ae8) | (1u << (stage & 31)));
                }
            }
            cpu.r[5] = 0x498728 + stage * 64;
            coordinates = 0;
            dimensions = 3;
        }
        cpu.r[0] = dimensions;
        cpu.r[1] = coordinates;
        if (cpu.rd32(slot + 0x631934) != dimensions)
        {
            cpu.r[2] = cpu.rd32(0x214ae8) | 0x400;
            cpu.wr32(slot + 0x631934, dimensions);
            cpu.wr32(0x214ae8, cpu.r[2]);
            cpu.wr32(slot + 0x214b44, dimensions);
        }
        const auto previous = cpu.rd32(slot + 0x631950);
        if (previous != coordinates)
        {
            cpu.push32(coordinates);
            cpu.push32(stage);
            cpu.wr32(slot + 0x631950, coordinates);
            cpu.push32(0x171504);
            cpu.eip = 0x204ac0;
            const auto next = set_texture_coordinates(cpu, files, graphics, input, audio, log);
            if (next != 0x171504) return next;
        }
        cpu.eip = 0x171504;
    }
    if (cpu.eip == 0x171504 && cpu.r[5] != cpu.rd32(0x628cb4 + 4 * stage))
    {
        cpu.push32(cpu.r[5]);
        cpu.r[1] = stage + 2;
        cpu.push32(cpu.r[1]);
        cpu.push32(0x171517);
        cpu.eip = 0x205920;
        const auto next = set_device_transform(cpu, files, graphics, input, audio, log);
        if (next != 0x171517) return next;
        cpu.eip = next;
    }
    if (cpu.eip == 0x171517) cpu.wr32(0x628cb4 + 4 * stage, cpu.r[5]);

    if (cpu.rd32(sp + 0x1c) == 1)
        cpu.wr32(sp + 0x1c, cpu.r[3]);
    else
    {
        const auto flags = cpu.rd32(cpu.rd32(sp + 0x20) + 0x94);
        cpu.r[3] = 0x800;
        // The material selects four color words and four alpha words. Changed
        // words update the title cache and the SDK's deferred combiner state.
        for (unsigned group = 0; group < 2; ++group)
        {
            const auto row = 0x498b30 + 16 * ((flags >> (5 + 4 * group)) & 15);
            for (unsigned i = 0; i < 4; ++i)
            {
                const auto value = cpu.rd32(row + 4 * i);
                cpu.r[i == 3 ? 0 : 1] = value;
                const auto offset = slot + 16 * group + 4 * i;
                if (cpu.rd32(0x631910 + offset) == value) continue;
                const auto dirty = cpu.rd32(0x214ae8) | 0x800;
                cpu.wr32(0x631910 + offset, value);
                cpu.wr32(0x214ae8, dirty);
                cpu.wr32(0x214b20 + offset, value);
                if (i == 3) cpu.r[1] = dirty;
            }
        }
    }
    cpu.r[2] = cpu.rd32(sp + 0x14) + 1;
    cpu.r[5] = cpu.rd32(sp + 0x40);
    ++cpu.r[7];
    cpu.wr32(sp + 0x14, cpu.r[2]);
    x86_compare_flags<4>(cpu, cpu.r[7], 4u);
    if (int32_t(cpu.r[7]) < 4) return 0x170eb0;
    cpu.r[0] = cpu.rd32(sp + 0x1c);
    x86_compare_flags<4>(cpu, cpu.r[0], 0u);
    if (cpu.r[0]) return 0x1716ac;
    cpu.eip = 0x171742;
    return finish_material_stages(cpu);
}

uint32_t prepare_material_sampler(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input, XboxAudio& audio, std::ostream& log)
{
    const auto sp = cpu.r[4], stage = cpu.r[7];
    bool mipmapped = cpu.eip == 0x17128c;
    if (cpu.eip == 0x17116f)
    {
        const auto layer = cpu.rd32(sp + 0x14);
        const auto material = cpu.r[2] = cpu.rd32(sp + 0x40);
        const auto record = cpu.r[3] = material + 20 * layer;
        const auto texture = cpu.rd32(cpu.rd32(sp + 0x24));
        cpu.r[5] = cpu.rd32(record + 0x94) & 0xc0000;
        cpu.wr32(sp + 0x20, record);
        mipmapped = (cpu.rd8(texture + 12) & 3) == 1;
        const auto handle = cpu.r[0] = cpu.rd32(texture + (mipmapped ? 0x114 : 0x38));
        const auto cached = cpu.r[1] = cpu.rd32(0x631d80 + stage * 4);
        if (cached != handle)
        {
            x86_compare_flags<4>(cpu, cached, handle);
            cpu.push32(handle);
            cpu.push32(stage);
            cpu.wr32(0x631d80 + stage * 4, handle);
            cpu.push32(mipmapped ? 0x17128c : 0x1711bc);
            return 0x206750;
        }
    }

    const auto slot = cpu.r[6] = stage * 128;
    const auto bit = 1u << (stage & 31);
    const auto set = [&](unsigned offset, uint32_t value) {
        cpu.wr32(slot + 0x6318e0 + offset, value);
        cpu.wr32(slot + 0x214af0 + offset, value);
        const auto dirty = cpu.rd32(0x214ae8) | bit;
        cpu.wr32(0x214ae8, dirty);
        return dirty;
    };
    cpu.r[2] = 1;
    const unsigned initial = mipmapped ? 0x1c : 0x14;
    cpu.r[0] = cpu.rd32(slot + 0x6318e0 + initial);
    if (cpu.r[0])
    {
        cpu.r[0] = 0;
        cpu.r[1] = set(initial, 0);
        cpu.r[3] = mipmapped ? cpu.rd32(sp + 0x20) : bit;
    }
    if (mipmapped)
    {
        cpu.xmm[0] = _mm_add_ss(_mm_set_ss(cpu.rdf32(cpu.r[3] + 0x9c)), _mm_set_ss(cpu.rdf32(0x628d1c)));
        const auto bias = uint32_t(_mm_cvtsi128_si32(_mm_castps_si128(cpu.xmm[0])));
        cpu.wr32(sp + 0x28, bias);
        cpu.r[1] = cpu.rd32(slot + 0x6318f8);
        if (cpu.r[1] != bias)
        {
            cpu.r[3] = bit;
            cpu.r[1] = set(0x18, bias);
        }
        cpu.r[0] = cpu.rd32(slot + 0x6318f4);
        const auto mip_filter = cpu.r[5] == 0x80000 ? 2u : 1u;
        if (cpu.r[0] != mip_filter)
        {
            const auto dirty = set(0x14, mip_filter);
            if (mip_filter == 2)
            {
                cpu.r[0] = dirty;
                cpu.r[2] = bit;
                cpu.r[1] = stage;
            }
            else
            {
                cpu.r[0] = bit;
                cpu.r[1] = dirty;
            }
        }
    }
    const uint32_t filter = cpu.r[5] == 0x40000 ? 1 : 2;
    cpu.r[3] = 2;
    if (cpu.rd32(slot + 0x6318f0) != filter)
    {
        const auto dirty = set(0x10, filter);
        cpu.r[0] = filter == 1 ? bit : dirty;
        cpu.r[1] = filter == 1 ? dirty : stage;
        if (filter == 2) cpu.r[2] = bit;
    }
    const auto old_filter = cpu.rd32(slot + 0x6318ec);
    x86_compare_flags<4>(cpu, old_filter, filter);
    if (old_filter != filter)
    {
        cpu.r[1] = set(0x0c, filter);
        cpu.r[0] = filter == 1 ? 1u : bit;
        if (filter == 1) cpu.r[2] = bit;
        x86_compare_flags<4>(cpu, cpu.r[1], 0u);
    }
    cpu.eip = 0x1713cc;
    return material_coordinates(cpu, files, graphics, input, audio, log);
}

uint32_t begin_material_stage(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                              XboxAudio& audio, std::ostream& log)
{
    if (cpu.eip == 0x170b80)
    {
        cpu.r[4] -= 0x2c;
        cpu.push32(cpu.r[3]);
        cpu.push32(cpu.r[5]);
        cpu.r[5] = cpu.rd32(cpu.r[4] + 0x38);
        cpu.r[0] = cpu.rd32(cpu.r[5] + 4);
        cpu.push32(cpu.r[6]);
        cpu.push32(cpu.r[7]);
        cpu.r[1] = cpu.r[7] = 0;
        cpu.wr32(cpu.r[4] + 0x14, 0);
        const auto environment = cpu.r[0] & 0x08000000;
        x86_compare_flags<4>(cpu, environment, 0u);
        if (environment) return 0x170ba1;
        cpu.wr32(cpu.r[4] + 0x1c, 0);
        cpu.wr32(cpu.r[4] + 0x18, UINT32_MAX);
    }
    const auto sp = cpu.r[4], material = cpu.r[5];
    cpu.r[1] = cpu.rd32(sp + 0x14);
    cpu.r[2] = 5 * cpu.r[1] + 0x28;
    const auto address = material + 4 * cpu.r[2];
    cpu.wr32(sp + 0x24, address);
    cpu.r[0] = cpu.rd32(address);
    if (!cpu.r[0])
    {
        cpu.r[0] = cpu.rd32(sp + 0x1c);
        x86_compare_flags<4>(cpu, cpu.r[0], 0u);
        if (cpu.r[0]) return 0x1716ac;
        cpu.eip = 0x171742;
        return finish_material_stages(cpu);
    }
    if ((cpu.rd8(material + 0xe0) & 3) && (cpu.rd8(cpu.r[0] + 12) & 2))
    {
        cpu.r[2] = cpu.rd32(0x62b608);
        if (cpu.r[2] && !cpu.rd32(sp + 0x1c))
        {
            cpu.r[0] = 0;
            x86_compare_flags<4>(cpu, 0u, 0u);
            return 0x170efb; // The retail material selects its projected-light combination here.
        }
    }
    cpu.eip = 0x17116f;
    return prepare_material_sampler(cpu, files, graphics, input, audio, log);
}

uint32_t set_material_textures(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                               XboxAudio& audio, std::ostream& log)
{
    // A material has at most four hardware stages. Finish consecutive native
    // stages together. Refills, resource destruction and projected lighting can
    // run guest code and must return to the dispatcher at the original PC.
    for (;;)
    {
        switch (cpu.eip)
        {
        case 0x170b80:
        case 0x170eb0:
            cpu.eip = begin_material_stage(cpu, files, graphics, input, audio, log);
            break;
        case 0x17116f:
        case 0x1711bc:
        case 0x17128c:
            cpu.eip = prepare_material_sampler(cpu, files, graphics, input, audio, log);
            break;
        case 0x1713cc:
        case 0x171504:
        case 0x171517:
        case 0x171742:
        case 0x171777:
            cpu.eip = material_coordinates(cpu, files, graphics, input, audio, log);
            break;
        case 0x206750:
            cpu.eip = bind_texture(cpu, files, graphics, input, audio, log);
            break;
        default:
            return cpu.eip;
        }
    }
}

uint32_t finish_material_draw(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);

bool apply_polygon_depth_offset_fast(Cpu& cpu, XboxGraphics* graphics, uint32_t poly_off)
{
    if (!graphics || !graphics->can_fast_simple_states(cpu, 5)) return false;
    const uint32_t enable = poly_off != 0 ? 1u : 0u;
    float f1 = float(int32_t(poly_off));
    if (int32_t(poly_off) < 0) f1 += cpu.rdf32(0x29ada8);
    f1 = -(f1 * cpu.rdf32(0x4a2160));
    const float f2 = cpu.rdf32(0x4a2164) * f1;
    uint32_t bits2 = 0, bits1 = 0;
    std::memcpy(&bits2, &f2, sizeof(bits2));
    std::memcpy(&bits1, &f1, sizeof(bits1));
    const auto write_rs = [&](uint32_t cache, uint32_t packet, uint32_t sdk, uint32_t val)
    {
        if (cpu.rd32(cache) == val) return;
        cpu.wr32(cache, val);
        graphics->try_simple_render_state(cpu, packet, val);
        cpu.wr32(sdk, val);
    };
    write_rs(0x631c1c, 0x40384, 0x214e24, bits2);
    write_rs(0x631c20, 0x40388, 0x214e28, bits1);
    write_rs(0x631c24, 0x40330, 0x214e2c, enable);
    write_rs(0x631c28, 0x40334, 0x214e30, enable);
    write_rs(0x631c2c, 0x40338, 0x214e34, enable);
    return true;
}

uint32_t prepare_material_flags(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                                XboxAudio& audio, std::ostream& log)
{
    const auto material = cpu.r[6];
    const auto flags = cpu.r[0] = cpu.rd32(material + 4);
    cpu.r[7] = cpu.rd32(0x628d14);
    const auto changed = cpu.r[1] = flags ^ cpu.r[7];
    if (changed & 0x8000)
    {
        const uint32_t zwrite = (flags & 0x8000) ? 1u : 0u;
        if (cpu.rd32(0x631be8) != zwrite)
        {
            if (graphics && graphics->try_simple_render_state(cpu, 0x4035c, zwrite))
            {
                cpu.wr32(0x631be8, zwrite);
                cpu.wr32(0x214df0, zwrite);
            }
            else
            {
                x86_compare_flags<1>(cpu, uint8_t(changed >> 8), 0);
                return 0x171eec; // Depth-write change calls the material render-state setter.
            }
        }
    }
    cpu.r[7] = 1;
    if (cpu.rd8(0x628ca4))
    {
        cpu.r[2] = changed;
        if (changed & 0x10000000)
        {
            const uint32_t enabled = !(flags & 0x10000000);
            if (cpu.rd32(0x631c58) != enabled)
            {
                cpu.wr32(0x631c58, enabled);
                cpu.wr32(0x214e60, enabled);
                cpu.wr32(0x214ae8, cpu.rd32(0x214ae8) | 0x2000);
            }
        }
    }
    // Polygon offset is selected by bits 23..26.
    const uint32_t poly_off = (cpu.rd32(material + 4) >> 23) & 15;
    cpu.r[0] = poly_off;
    cpu.r[1] = cpu.rd32(0x631d3c);
    if (cpu.r[1] != poly_off || cpu.rd8(0x6318d0) != 0)
    {
        if (apply_polygon_depth_offset_fast(cpu, graphics, poly_off))
        {
            cpu.wr32(0x631d3c, poly_off);
            cpu.wr8(0x6318d0, 0);
        }
        else
        {
            x86_compare_flags<4>(cpu, cpu.r[1], poly_off);
            if (cpu.zf) x86_compare_flags<1>(cpu, cpu.rd8(0x6318d0), 0);
            return 0x171f7e;
        }
    }
    cpu.r[0] = cpu.rd32(material + 4);
    cpu.wr32(0x628d14, cpu.r[0]);
    if (int32_t(cpu.rd32(material + 0x8c)) > 0)
    {
        const auto factor = cpu.r[0] = cpu.rd32(material + 0x30);
        if (factor != cpu.rd32(0x628cd8))
        {
            if (cpu.rd32(0x631d38) != factor)
            {
                const uint32_t dev = cpu.rd32(0x214f88);
                if (cpu.rd32(dev + 0x784) != 0 || cpu.rd32(dev) < cpu.rd32(dev + 4))
                {
                    cpu.wr32(0x631d38, factor);
                    cpu.push32(factor);
                    cpu.push32(0x171fc0);
                    cpu.eip = 0x204710;
                    const uint32_t next = set_texture_factor(cpu, files, graphics, input, audio, log);
                    if (next != 0x171fc0) return next;
                }
                else
                {
                    x86_compare_flags<4>(cpu, cpu.rd32(0x631d38), factor);
                    return 0x171fb5;
                }
            }
        }
        cpu.r[1] = factor;
        cpu.wr32(0x628cd8, factor);
    }
    cpu.r[0] = cpu.rd32(0x214e8c);
    cpu.wr32(cpu.r[4] + 12, cpu.r[0]);
    if (cpu.r[0])
    {
        cpu.r[0] = cpu.rd32(material + 4);
        cpu.r[1] = cpu.rd32(0x628d14);
        cpu.r[2] = cpu.r[0] ^ cpu.r[1];
        if (cpu.r[2] & 0x20000000)
        {
            x86_compare_flags<4>(cpu, cpu.r[2] & 0x20000000, 0);
            return 0x171feb;
        }
    }
    return 0x172023;
}

struct ShowroomFloorWorldOverride
{
    bool active = false;
    uint32_t world_addr = 0;
    uint8_t saved_world[64]{};
};

static ShowroomFloorWorldOverride g_showroom_floor_world_override;

static float showroom_floor_material_yaw(Cpu& cpu, XboxInput* input, uint32_t material)
{
    if (!material || !input || !input->qol || cpu.rd32(0x51fc60u) >= 3u) return 0.f;
    const float yaw = input->qol->active_turntable_yaw();
    if (std::abs(yaw) < 1e-6f) return 0.f;

    const auto material_in_mesh = [&](uint32_t mesh_ptr) -> bool
    {
        if (!mesh_ptr) return false;
        const uint32_t count = cpu.rd32(mesh_ptr + 0x24u);
        if (count == 0 || count > 256u) return false;
        const uint32_t base = cpu.rd32(mesh_ptr + 0x28u);
        if (!base || material < base) return false;
        const uint32_t diff = material - base;
        return diff < count * 0xe8u && (diff % 0xe8u) == 0;
    };

    // Showroom floor 0x572198 (asset 0x2914): mat[00] (tex0==0) is the stationary outer border ring
    // while mat[01] (tex0!=0, R<=6.25m) is the rotating circular tiled turntable floor.
    if (material_in_mesh(cpu.rd32(0x572198u)) && cpu.rd32(material + 0x94u) != 0)
        return yaw;
    // Showroom contact shadow 0x572188 (asset 0x2912): rotate all materials with the car across
    // both pass 3 and pass 0x13.
    if (material_in_mesh(cpu.rd32(0x572188u)))
        return yaw;
    return 0.f;
}

static void restore_showroom_floor_world(Cpu& cpu, XboxGraphics* graphics, std::ostream& log)
{
    if (!g_showroom_floor_world_override.active) return;
    if (graphics) graphics->consume_commands_inline(cpu, log);
    std::memcpy(cpu.host(g_showroom_floor_world_override.world_addr), g_showroom_floor_world_override.saved_world, 64);
    cpu.wr32(0x214ae8, cpu.rd32(0x214ae8) | cpu.rd32(0x212c50 + 4 * 6));
    g_showroom_floor_world_override.active = false;
    g_showroom_floor_world_override.world_addr = 0;
}

uint32_t begin_material_draw(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                             XboxAudio& audio, std::ostream& log)
{
    restore_showroom_floor_world(cpu, graphics, log);
    const uint32_t deferred_ret_pc = cpu.rd32(cpu.r[4]);
    const bool from_deferred_queue = (deferred_ret_pc == 0x1728fau || deferred_ret_pc == 0x172936u);
    const uint32_t entry_material = cpu.rd32(cpu.r[4] + 4);
    if (!from_deferred_queue)
    {
        const float floor_yaw = showroom_floor_material_yaw(cpu, input, entry_material);
        if (std::abs(floor_yaw) >= 1e-6f)
        {
            if (graphics) graphics->consume_commands_inline(cpu, log);
            const uint32_t dev = cpu.rd32(0x214f88);
            const uint32_t world_addr = dev + 0xc60u + 6u * 64u;
            g_showroom_floor_world_override.active = true;
            g_showroom_floor_world_override.world_addr = world_addr;
            std::memcpy(g_showroom_floor_world_override.saved_world, cpu.host(world_addr), 64);
            XboxQol::rotate_world_matrix_y(cpu, world_addr, floor_yaw);
            cpu.wr32(0x214ae8, cpu.rd32(0x214ae8) | cpu.rd32(0x212c50 + 4 * 6));
        }
    }
    if (graphics)
    {
        if (from_deferred_queue)
        {
            const uint32_t entry_ptr = cpu.r[6];
            if (entry_ptr >= 0x5f5f48u && entry_ptr < 0x5f5f48u + 1500u * 0x74u &&
                (entry_ptr - 0x5f5f48u) % 0x74u == 0)
            {
                const uint32_t slot = (entry_ptr - 0x5f5f48u) / 0x74u;
                graphics->begin_deferred_car_material(cpu, slot, cpu.rd32(cpu.r[4] + 4));
            }
            else
            {
                graphics->end_deferred_car_material();
            }
        }
        else
        {
            graphics->end_deferred_car_material();
        }
    }
    cpu.r[4] -= 8;
    cpu.r[0] = cpu.rd32(0x214dfc);
    cpu.push32(cpu.r[6]);
    const auto material = cpu.r[6] = cpu.rd32(cpu.r[4] + 16);
    cpu.push32(cpu.r[7]);
    cpu.wr32(cpu.r[4] + 12, cpu.r[0]);
    const auto mask = (cpu.r[0] & ~0x01000000u) | ((cpu.rd8(material + 0xe0) & 7) ? 0x01000000u : 0);
    cpu.r[0] = cpu.r[7] = mask;
    if (cpu.rd32(0x631bf4) != mask)
    {
        if (!graphics) return cpu.stop(0x204200, "Xbox material color-write mask without SDL");
        if (graphics->try_color_write_mask(cpu, mask))
        {
            cpu.wr32(0x631bf4, mask);
            cpu.wr32(0x214dfc, mask);
        }
        else
        {
            cpu.r[1] = 0x40358;
            cpu.r[2] = mask;
            cpu.wr32(0x631bf4, mask);
            cpu.push32(0x171df3);
            cpu.eip = 0x204200;
            graphics->consume_commands_inline(cpu, log);
            const auto next = graphics->set_simple_render_state(cpu, log);
            if (next != 0x171df3) return next;
            cpu.wr32(0x214dfc, cpu.r[7]);
        }
    }
    const auto override_mode = cpu.rd8(0x628d19);
    cpu.r[0] = (cpu.r[0] & ~0xffu) | override_mode;
    cpu.push32(cpu.r[3]);
    cpu.r[3] = 0;
    if (override_mode)
    {
        x86_compare_flags<1>(cpu, override_mode, 0);
        return 0x171e50;
    }

    // The title compares packed material words in this order, then checks
    // the lighting flags. A clean material can draw with the resident state.
    struct Field { unsigned offset, cache, reg; };
    constexpr Field fields[]{{0x1c, 0x628cdc, 0}, {0x20, 0x628cc4, 1}, {0x24, 0x628cf0, 2},
                             {0x2c, 0x628cec, 0}, {0x28, 0x628cf8, 1}};
    bool changed = false;
    for (const auto& field : fields)
    {
        const auto value = cpu.r[field.reg] = cpu.rd32(material + field.offset);
        if (value != cpu.rd32(field.cache)) { changed = true; break; }
    }
    if (!changed)
    {
        cpu.r[2] = cpu.rd32(material + 4) ^ cpu.rd32(0x628d14);
        changed = (cpu.r[2] & 14) != 0;
    }
    const auto custom_paint = graphics ? graphics->resolve_custom_car_paint(cpu, material) : sgt::host::ResolvedPaint{};
    if (custom_paint.active)
    {
        changed = true;
    }
    if (changed)
    {
        std::array<uint32_t, 12> saved_material_words{};
        if (custom_paint.active)
        {
            for (uint32_t i = 0; i < 12u; ++i)
            {
                saved_material_words[i] = cpu.rd32(material + 0x34u + i * 4u);
            }
            const auto wr_f32 = [&](uint32_t addr, float v)
            {
                uint32_t bits = 0;
                std::memcpy(&bits, &v, sizeof(bits));
                cpu.wr32(addr, bits);
            };
            wr_f32(material + 0x34u, custom_paint.r);
            wr_f32(material + 0x38u, custom_paint.g);
            wr_f32(material + 0x3cu, custom_paint.b);
            wr_f32(material + 0x44u, custom_paint.amb_r);
            wr_f32(material + 0x48u, custom_paint.amb_g);
            wr_f32(material + 0x4cu, custom_paint.amb_b);
            wr_f32(material + 0x54u, custom_paint.spec_r);
            wr_f32(material + 0x58u, custom_paint.spec_g);
            wr_f32(material + 0x5cu, custom_paint.spec_b);
        }
        cpu.r[0] = material + 0x34;
        cpu.push32(cpu.r[0]);
        cpu.push32(0x171e71);
        cpu.eip = 0x205ab0;
        if (graphics) graphics->consume_commands_inline(cpu, log);
        const auto next = set_material(cpu, files, graphics, input, audio, log);
        if (custom_paint.active)
        {
            for (uint32_t i = 0; i < 12u; ++i)
            {
                cpu.wr32(material + 0x34u + i * 4u, saved_material_words[i]);
            }
        }
        if (next != 0x171e71) return next;
        cpu.r[1] = cpu.rd32(material + 0x1c);
        cpu.wr32(0x628cdc, custom_paint.active ? 0xdeadbeefu : cpu.r[1]);
        cpu.r[2] = cpu.rd32(material + 0x20);
        cpu.wr32(0x628cc4, cpu.r[2]);
        cpu.r[0] = cpu.rd32(material + 0x24);
        cpu.wr32(0x628cf0, cpu.r[0]);
        cpu.r[1] = cpu.rd32(material + 0x2c);
        cpu.wr32(0x628cec, cpu.r[1]);
        cpu.r[2] = cpu.rd32(material + 0x28);
        cpu.wr32(0x628cf8, cpu.r[2]);
        if (cpu.rd8(0x628d19) != 0)
        {
            x86_compare_flags<1>(cpu, cpu.rd8(0x628d19), 0);
            return 0x171ea5;
        }
    }
    cpu.eip = prepare_material_flags(cpu, files, graphics, input, audio, log);
    if (cpu.eip != 0x172023) return cpu.eip;
    if (graphics) graphics->consume_commands_inline(cpu, log);
    const uint32_t finish_pc = finish_material_draw(cpu, files, graphics, input, audio, log);
    if (graphics && from_deferred_queue && finish_pc == deferred_ret_pc)
        graphics->end_deferred_car_material();
    return finish_pc;
}

uint32_t mesh_shading(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);

uint32_t prepare_mesh_record(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                             XboxAudio& audio, std::ostream& log)
{
    for (;;)
    {
        if (cpu.eip == 0x1717c0)
        {
            cpu.r[4] -= 16;
            cpu.push32(cpu.r[5]);
            cpu.push32(cpu.r[7]);
            cpu.r[7] = cpu.rd32(cpu.r[4] + 28);
            cpu.r[1] = cpu.rd32(cpu.r[7] + 0x78);
            cpu.r[5] = 0;
            cpu.r[0] &= ~0xffu;
            cpu.wr8(cpu.r[4] + 11, 0);
            cpu.wr32(cpu.r[4] + 12, 0);
            if (int32_t(cpu.r[1]) <= 0)
            {
                cpu.r[7] = cpu.pop32();
                cpu.r[5] = cpu.pop32();
                return finish_state_frame(cpu, 16, 0);
            }
            cpu.push32(cpu.r[3]);
            cpu.push32(cpu.r[6]);
            cpu.r[3] = 3;
        }
        else
        {
            if (cpu.eip == 0x171ad9)
            {
                const bool second_pass = (cpu.rd8(cpu.r[7] + 0xe0) & 0x10) != 0;
                if (graphics) graphics->record_mesh_pass_request(second_pass);
                if (second_pass)
                {
                    x86_compare_flags<1>(cpu, 0x10u, 0u);
                    return 0x171ae6;
                }
            }
            // The title reads the count again after drawing each 72-byte record.
            cpu.r[0] = cpu.rd32(cpu.r[4] + 20) + 1;
            cpu.r[1] = cpu.rd32(cpu.r[7] + 0x78);
            cpu.r[5] += 0x48;
            cpu.wr32(cpu.r[4] + 20, cpu.r[0]);
            if (int32_t(cpu.r[0]) >= int32_t(cpu.r[1]))
            {
                cpu.r[6] = cpu.pop32();
                cpu.r[3] = cpu.pop32();
                cpu.r[7] = cpu.pop32();
                cpu.r[5] = cpu.pop32();
                return finish_state_frame(cpu, 16, 0);
            }
            cpu.r[0] = (cpu.r[0] & ~0xffu) | cpu.rd8(cpu.r[4] + 19);
        }
        cpu.r[1] = cpu.rd32(cpu.r[7] + 0x7c);
        if (cpu.rd32(cpu.r[1] + cpu.r[5] + 0x28) != 0x112 && cpu.rd8(0x628d19) == 1)
        {
            x86_compare_flags<1>(cpu, 1u, 1u);
            return 0x17180e;
        }
        if (uint8_t(cpu.r[0]) == 1)
        {
            cpu.r[0] = cpu.rd32(0x628d00) << 7;
            if (cpu.rd32(cpu.r[0] + 0x631910) != 1)
            {
                cpu.r[1] = 1;
                cpu.r[2] = cpu.rd32(0x214ae8) | 0x800;
                cpu.wr32(cpu.r[0] + 0x631910, 1);
                cpu.wr32(0x214ae8, cpu.r[2]);
                cpu.wr32(cpu.r[0] + 0x214b20, 1);
            }
        }
        cpu.r[2] = 1;
        cpu.r[0] = cpu.rd32(cpu.r[7] + 0x7c);
        cpu.r[1] = cpu.rd32(cpu.r[0] + cpu.r[5]);
        const auto shade = cpu.r[1] & 0x30;
        cpu.r[1] = (cpu.r[1] & ~0xffu) | shade;
        x86_compare_flags<1>(cpu, shade, 0x10u);
        cpu.push32(shade == 0x10 ? 1u : 2u);
        cpu.push32(0x17197c);
        cpu.eip = 0x16fc80;
        if (graphics) graphics->consume_commands_inline(cpu, log);
        const auto next = mesh_shading(cpu, files, graphics, input, audio, log);
        if (next == 0x2078f0 && graphics && graphics->on_indexed_material)
        {
            cpu.eip = 0x2078f0;
            graphics->on_indexed_material(graphics->on_indexed_material_ctx);
            if (cpu.eip == 0x210010)
            {
                cpu.eip = set_vertex_streams(cpu, files, graphics, input, audio, log);
                if (cpu.eip == 0x20790d)
                    cpu.eip = graphics->draw_indexed_vertices(cpu, log);
            }
            if (cpu.eip == 0x171ad9 || cpu.eip == 0x171d91) continue;
            return cpu.eip;
        }
        return next;
    }
}

uint32_t finish_material_draw(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                              XboxAudio& audio, std::ostream& log)
{
    if (cpu.eip == 0x172023)
    {
        cpu.push32(cpu.r[6]);
        cpu.push32(0x172029);
        cpu.eip = 0x170b80;
        const auto next = set_material_textures(cpu, files, graphics, input, audio, log);
        if (next != 0x172029) return next;
        cpu.eip = next;
    }
    if (cpu.eip == 0x172029)
    {
        cpu.push32(cpu.r[6]);
        cpu.push32(0x17202f);
        cpu.eip = 0x1717c0;
        const auto next = prepare_mesh_record(cpu, files, graphics, input, audio, log);
        if (next != 0x17202f) return next;
        cpu.eip = next;
    }
    if (cpu.eip == 0x17202f)
    {
        cpu.r[0] = cpu.rd32(0x6318d4);
        cpu.r[4] += 8;
        x86_compare_flags<4>(cpu, cpu.r[0], cpu.r[3]);
        if (cpu.r[0] != cpu.r[3])
        {
            cpu.push32(cpu.r[3]);
            cpu.wr32(0x6318d4, cpu.r[3]);
            cpu.push32(0x172047);
            return 0x209cb0;
        }
        cpu.eip = 0x172047;
    }
    if (cpu.eip == 0x172047)
    {
        cpu.r[0] = cpu.rd32(cpu.r[4] + 12);
        const auto old = cpu.rd32(0x631c84);
        cpu.r[3] = cpu.pop32();
        if (old != cpu.r[0])
        {
            cpu.r[1] = cpu.rd32(0x214ae8) | 0x3000;
            cpu.wr32(0x631c84, cpu.r[0]);
            cpu.wr32(0x214ae8, cpu.r[1]);
            cpu.wr32(0x214e8c, cpu.r[0]);
        }
        cpu.r[2] = cpu.rd32(cpu.r[4] + 12);
        const auto mask = cpu.rd32(0x631bf4);
        cpu.r[6] = cpu.r[2];
        if (mask != cpu.r[2])
        {
            if (!graphics) return cpu.stop(0x204200, "Xbox material color-write mask without SDL");
            if (graphics->try_color_write_mask(cpu, cpu.r[2]))
            {
                cpu.wr32(0x631bf4, cpu.r[2]);
                cpu.wr32(0x214dfc, cpu.r[2]);
            }
            else
            {
                x86_compare_flags<4>(cpu, mask, cpu.r[2]);
                cpu.r[1] = 0x40358;
                cpu.wr32(0x631bf4, cpu.r[2]);
                cpu.push32(0x17208e);
                cpu.eip = 0x204200;
                const auto next = graphics->set_simple_render_state(cpu, log);
                if (next != 0x17208e) return next;
                cpu.eip = next;
            }
        }
    }
    if (cpu.eip == 0x17208e) cpu.wr32(0x214dfc, cpu.r[6]);
    restore_showroom_floor_world(cpu, graphics, log);
    cpu.r[7] = cpu.pop32();
    cpu.r[0] = (cpu.r[0] & ~0xffu) | 1;
    cpu.r[6] = cpu.pop32();
    return finish_state_frame(cpu, 8, 0);
}

uint32_t mesh_shading(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                      XboxAudio& audio, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox mesh shading without SDL");
    const auto selection = cpu.r[0] = cpu.rd32(cpu.r[4] + 4);
    cpu.push32(cpu.r[6]);
    if (selection == 1 || selection == 2)
    {
        const auto shade = cpu.r[6] = 0x1cff + selection;
        const auto previous = cpu.rd32(0x631bf0);
        x86_compare_flags<4>(cpu, previous, shade);
        if (previous != shade)
        {
            cpu.r[1] = 0x4037c;
            cpu.r[2] = shade;
            cpu.wr32(0x631bf0, shade);
            cpu.push32(0x16fcb5);
            cpu.eip = 0x204200;
            const auto next = graphics->set_simple_render_state(cpu, log);
            if (next != 0x16fcb5) return next;
            cpu.wr32(0x214df8, cpu.r[6]);
        }
    }
    else x86_compare_flags<4>(cpu, selection, 2u);
    cpu.r[0] = (cpu.r[0] & ~0xffu) | 1;
    cpu.r[6] = cpu.pop32();
    const auto caller = cpu.pop32();
    if (caller != 0x17197c) return caller;

    // The material mesh loop selects face culling, primitive topology and the
    // vertex state consecutively. Resume at the original continuation on a stall.
    const auto material = cpu.r[7], offset = cpu.r[5];
    cpu.r[2] = cpu.rd32(material + 0x7c);
    const auto faces = cpu.r[0] = cpu.rd32(cpu.r[2] + offset) & 12;
    cpu.r[4] += 4;
    cpu.push32(faces == 12 ? cpu.r[3] : faces == 8 ? 2u : 0u);
    cpu.push32(0x1719a0);
    cpu.eip = 0x16fdf0;
    const auto next = mesh_culling(cpu, files, graphics, input, audio, log);
    if (next != 0x1719a0) return next;

    cpu.r[4] += 4;
    const auto mesh_flags = cpu.rd32(cpu.rd32(material + 0x7c) + offset);
    const auto type = mesh_flags & cpu.r[3];
    const auto topology = type == 2 ? 5u : type ? 7u : 6u;
    cpu.wr32(0x628ce8, topology);
    cpu.wr32(0x628ce4, topology);
    cpu.r[2] = cpu.rd32(material + 0x7c);
    cpu.wr32(0x498b28, cpu.rd32(cpu.r[2] + offset));
    cpu.r[1] = cpu.rd32(material + 0x7c);
    cpu.r[0] = cpu.rd32(cpu.r[1] + offset + 8);
    if (!cpu.r[0])
    {
        x86_compare_flags<4>(cpu, 0u, 0u);
        return 0x171d91;
    }
    cpu.r[0] = cpu.rd32(cpu.r[4] + 0x14);
    cpu.r[1] = material;
    cpu.push32(0x1719f2);
    cpu.eip = 0x170b20;
    const auto after_state = mesh_vertex_state(cpu, files, graphics, input, audio, log);
    if (after_state != 0x1719f8) return after_state;
    cpu.eip = after_state;
    return prepare_material_mesh_draw(cpu, files, graphics, input, audio, log);
}

template<uint32_t cache, uint32_t packet, uint32_t resume, uint32_t sdk_state>
uint32_t set_cached_render_flag(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    cpu.r[0] = cpu.rd32(cache);
    const auto value = cpu.rd8(cpu.r[4] + 4);
    if (cpu.r[0] == value)
    {
        cpu.r[0] = (cpu.r[0] & ~0xffu) | 1u;
        return cpu.pop32();
    }
    if (graphics && graphics->try_simple_render_state(cpu, packet, value))
    {
        cpu.wr32(cache, value);
        cpu.wr32(sdk_state, value);
        cpu.r[0] = (cpu.r[0] & ~0xffu) | 1u;
        return cpu.pop32();
    }
    cpu.push32(cpu.r[6]);
    cpu.r[6] = value;
    x86_compare_flags<4>(cpu, cpu.r[0], value);
    if (!cpu.zf)
    {
        cpu.r[2] = value;
        cpu.r[1] = packet;
        cpu.wr32(cache, value);
        cpu.push32(resume);
        cpu.eip = 0x204200;
        if (!graphics) return cpu.stop(cpu.eip, "Xbox render state without SDL");
        graphics->consume_commands(cpu, log);
        const auto next = graphics->set_simple_render_state(cpu, log);
        if (next != resume) return next;
        cpu.wr32(sdk_state, cpu.r[6]);
    }
    cpu.r[0] = (cpu.r[0] & ~0xffu) | 1;
    cpu.r[6] = cpu.pop32();
    const auto caller = cpu.pop32();
    if (graphics) graphics->consume_commands_inline(cpu, log);
    return caller;
}

inline float sega_rcp_nr(float x)
{
    const float r = _mm_cvtss_f32(_mm_rcp_ss(_mm_set_ss(x)));
    return (r + r) - x * r * r;
}

inline uint32_t sega_atan_impl(Cpu& cpu, float x)
{
    const float one = cpu.rdf32(0x29ac34);
    const float neg_one = cpu.rdf32(0x29ac10);
    const float f2 = (std::fabs(x) > one) ? (one / x) : x;
    const float f3 = f2 * f2;
    const auto* a = reinterpret_cast<const float*>(cpu.host(0x29a8d0));
    const auto* d = reinterpret_cast<const float*>(cpu.host(0x29a900));
    float v = (a[0] * f3) * d[0] + d[1];
    v = sega_rcp_nr(v) * (a[1] * f3) + d[2];
    v = sega_rcp_nr(v) * (a[2] * f3) + d[3];
    v = sega_rcp_nr(v) * (a[3] * f3) + d[4];
    v = sega_rcp_nr(v) * (a[4] * f3) + d[5];
    v = sega_rcp_nr(v) * (a[5] * f3) + d[6];
    v = sega_rcp_nr(v) * (a[6] * f3) + d[7];
    v = sega_rcp_nr(v) * (a[7] * f3) + d[8];
    v = sega_rcp_nr(v) * (a[8] * f3) + d[9];
    v = sega_rcp_nr(v) * (a[9] * f3) + d[10];
    v = sega_rcp_nr(v) * (a[10] * f3) + d[11];
    v = sega_rcp_nr(v) * (a[11] * f3) + d[12];
    v = sega_rcp_nr(v) * f3 + d[13];
    const float rad = f2 * sega_rcp_nr(v);
    double angle = cpu.fround(static_cast<double>(rad) + static_cast<double>(cpu.rdf32(0x29ac30)));
    angle = cpu.fround(angle * cpu.rdf64(0x29ac28));
    angle = cpu.fround(angle * cpu.rdf64(0x29ac20));
    angle = cpu.fround(angle + cpu.rdf64(0x29ac18));
    const uint32_t ecx = std::isfinite(angle)
        ? (static_cast<uint32_t>(static_cast<int32_t>(static_cast<int64_t>(angle))) & 0xffffu)
        : 0u;
    if (x > one) return (0x4000u - ecx) & 0xffffu;
    if (x < neg_one) return (0xffffc000u - ecx) & 0xffffu;
    return ecx;
}

inline float sega_sin_impl(Cpu& cpu, uint32_t a)
{
    a &= 0xffffu;
    if (a < 0x4000u) return cpu.rdf32(0x2d33a0u + a * 4u);
    if (a < 0x8000u) return cpu.rdf32(0x2f33a0u - a * 4u);
    if (a < 0xc000u) return -cpu.rdf32(0x2b33a0u + a * 4u);
    return -cpu.rdf32(0x3133a0u - a * 4u);
}

uint32_t sega_sin(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    cpu.fpush(sega_sin_impl(cpu, cpu.rd32(cpu.r[4] + 4)));
    return cpu.pop32();
}

uint32_t sega_cos(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    uint32_t a = cpu.rd32(cpu.r[4] + 4) & 0xffffu;
    if (a > 0x8000u) a = 0x10000u - a;
    cpu.fpush(sega_sin_impl(cpu, 0x4000u - a));
    return cpu.pop32();
}

uint32_t sega_atan(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const float x = cpu.rdf32(cpu.r[4] + 4);
    cpu.r[0] = sega_atan_impl(cpu, x);
    return cpu.pop32();
}

uint32_t sega_atan2(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const float y = cpu.rdf32(cpu.r[4] + 4);
    const float x = cpu.rdf32(cpu.r[4] + 8);
    uint32_t res;
    if (x < y)
    {
        if (x < -y)
            res = (x == 0.0f) ? 0x8000u : ((sega_atan_impl(cpu, y / x) - 0x8000u) & 0xffffu);
        else
            res = (y == 0.0f) ? 0x4000u : ((0x4000u - sega_atan_impl(cpu, x / y)) & 0xffffu);
    }
    else if (x < -y)
    {
        res = (y == 0.0f) ? 0xc000u : ((0xffffc000u - sega_atan_impl(cpu, x / y)) & 0xffffu);
    }
    else
    {
        res = (x == 0.0f) ? 0u : sega_atan_impl(cpu, y / x);
    }
    cpu.r[0] = res;
    return cpu.pop32();
}

inline uint32_t sega_asin_impl(Cpu& cpu, float x)
{
    const float one = cpu.rdf32(0x29ac34);
    if (std::fabs(x) <= one)
    {
        const float r = static_cast<float>(std::sqrt(cpu.fround(
            static_cast<double>(one) - cpu.fround(static_cast<double>(x) * static_cast<double>(x)))));
        if (r != 0.0f) return sega_atan_impl(cpu, x / r);
        return (x > 0.0f) ? 0x4000u : 0xc000u;
    }
    return (x > 0.0f) ? 0x4000u : 0xffffc000u;
}

uint32_t sega_asin(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    cpu.r[0] = sega_asin_impl(cpu, cpu.rdf32(cpu.r[4] + 4));
    return cpu.pop32();
}

uint32_t sega_acos(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const float x = cpu.rdf32(cpu.r[4] + 4);
    const float one = cpu.rdf32(0x29ac34);
    if (std::fabs(x) <= one)
        cpu.r[0] = (0x4000u - sega_asin_impl(cpu, x)) & 0xffffu;
    else
        cpu.r[0] = (x > 0.0f) ? 0u : 0x8000u;
    return cpu.pop32();
}

uint32_t sega_transform_vec4(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t idx = cpu.rd32(cpu.r[4] + 4);
    const uint32_t off = ((idx >> 2) & 3u) * 16u;
    const auto* m = reinterpret_cast<const float*>(cpu.host(0x4aa7a0));
    auto* v = reinterpret_cast<float*>(cpu.host(0x4aa8a0 + off));
    const __m128 vec = _mm_loadu_ps(v);
    const __m128 r0 = _mm_mul_ps(_mm_loadu_ps(m), _mm_shuffle_ps(vec, vec, 0x00));
    const __m128 r1 = _mm_mul_ps(_mm_loadu_ps(m + 4), _mm_shuffle_ps(vec, vec, 0x55));
    const __m128 r2 = _mm_mul_ps(_mm_loadu_ps(m + 8), _mm_shuffle_ps(vec, vec, 0xaa));
    const __m128 r3 = _mm_mul_ps(_mm_loadu_ps(m + 12), _mm_shuffle_ps(vec, vec, 0xff));
    _mm_storeu_ps(v, _mm_add_ps(_mm_add_ps(r0, r1), _mm_add_ps(r2, r3)));
    return cpu.pop32();
}

uint32_t sega_rotate_x(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const float s = cpu.rdf32(cpu.r[4] + 4), c = cpu.rdf32(cpu.r[4] + 8);
    auto* m = reinterpret_cast<float*>(cpu.host(0x4aa7a0));
    auto* scratch = reinterpret_cast<float*>(cpu.host(0x4aa8a0));
    const __m128 m1 = _mm_loadu_ps(m + 4), m2 = _mm_loadu_ps(m + 8);
    const __m128 vs = _mm_set1_ps(s), vc = _mm_set1_ps(c), vns = _mm_set1_ps(0.0f - s);
    const __m128 r0 = _mm_add_ps(_mm_mul_ps(m1, vc), _mm_mul_ps(m2, vs));
    const __m128 r1 = _mm_add_ps(_mm_mul_ps(m1, vns), _mm_mul_ps(m2, vc));
    _mm_storeu_ps(scratch, r0);
    _mm_storeu_ps(scratch + 4, r1);
    _mm_storeu_ps(m + 4, r0);
    _mm_storeu_ps(m + 8, r1);
    return cpu.pop32();
}

uint32_t sega_rotate_y(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const float s = cpu.rdf32(cpu.r[4] + 4), c = cpu.rdf32(cpu.r[4] + 8);
    auto* m = reinterpret_cast<float*>(cpu.host(0x4aa7a0));
    auto* scratch = reinterpret_cast<float*>(cpu.host(0x4aa8a0));
    const __m128 m0 = _mm_loadu_ps(m), m2 = _mm_loadu_ps(m + 8);
    const __m128 vs = _mm_set1_ps(s), vc = _mm_set1_ps(c), vns = _mm_set1_ps(0.0f - s);
    const __m128 r0 = _mm_add_ps(_mm_mul_ps(m0, vc), _mm_mul_ps(m2, vns));
    const __m128 r1 = _mm_add_ps(_mm_mul_ps(m0, vs), _mm_mul_ps(m2, vc));
    _mm_storeu_ps(scratch, r0);
    _mm_storeu_ps(scratch + 4, r1);
    _mm_storeu_ps(m, r0);
    _mm_storeu_ps(m + 8, r1);
    return cpu.pop32();
}

uint32_t sega_rotate_z(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const float s = cpu.rdf32(cpu.r[4] + 4), c = cpu.rdf32(cpu.r[4] + 8);
    auto* m = reinterpret_cast<float*>(cpu.host(0x4aa7a0));
    auto* scratch = reinterpret_cast<float*>(cpu.host(0x4aa8a0));
    const __m128 m0 = _mm_loadu_ps(m), m1 = _mm_loadu_ps(m + 4);
    const __m128 vs = _mm_set1_ps(s), vc = _mm_set1_ps(c), vns = _mm_set1_ps(0.0f - s);
    const __m128 r0 = _mm_add_ps(_mm_mul_ps(m0, vc), _mm_mul_ps(m1, vs));
    const __m128 r1 = _mm_add_ps(_mm_mul_ps(m0, vns), _mm_mul_ps(m1, vc));
    _mm_storeu_ps(scratch, r0);
    _mm_storeu_ps(scratch + 4, r1);
    _mm_storeu_ps(m, r0);
    _mm_storeu_ps(m + 4, r1);
    return cpu.pop32();
}

uint32_t sega_translate(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const float x = cpu.rdf32(cpu.r[4] + 4), y = cpu.rdf32(cpu.r[4] + 8), z = cpu.rdf32(cpu.r[4] + 12);
    const float w = cpu.rdf32(0x29ac34);
    auto* m = reinterpret_cast<float*>(cpu.host(0x4aa7a0));
    auto* scratch = reinterpret_cast<float*>(cpu.host(0x4aa8b0));
    const __m128 r0 = _mm_mul_ps(_mm_loadu_ps(m), _mm_set1_ps(x));
    const __m128 r1 = _mm_mul_ps(_mm_loadu_ps(m + 4), _mm_set1_ps(y));
    const __m128 r2 = _mm_mul_ps(_mm_loadu_ps(m + 8), _mm_set1_ps(z));
    const __m128 r3 = _mm_mul_ps(_mm_loadu_ps(m + 12), _mm_set1_ps(w));
    const __m128 res = _mm_add_ps(_mm_add_ps(r0, r1), _mm_add_ps(r2, r3));
    _mm_storeu_ps(scratch, res);
    _mm_storeu_ps(m + 12, res);
    return cpu.pop32();
}

uint32_t bind_2d_texture(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input, XboxAudio& audio, std::ostream& log)
{
    const int32_t stage = static_cast<int32_t>(cpu.rd32(0x628c98));
    const uint32_t tex = cpu.rd32(cpu.r[4] + 4);
    if (stage < 0 || !tex)
    {
        cpu.r[0] &= ~0xffu;
        return cpu.pop32();
    }
    const uint32_t flags = cpu.rd32(tex + 0xc);
    const bool mip = ((flags & 2) == 0) && ((flags & 1) != 0);
    const uint32_t handle = cpu.rd32(tex + (mip ? 0x114u : 0x38u));
    const uint32_t cache_addr = 0x631d80u + uint32_t(stage) * 4u;
    if (cpu.rd32(cache_addr) != handle)
    {
        cpu.push32(cpu.r[6]);
        cpu.r[6] = 0;
        cpu.wr32(cache_addr, handle);
        cpu.push32(handle);
        cpu.push32(uint32_t(stage));
        const uint32_t ret_addr = mip ? 0x173693u : 0x1736d9u;
        cpu.push32(ret_addr);
        cpu.eip = 0x206750;
        const auto next = bind_texture(cpu, files, graphics, input, audio, log);
        if (next != ret_addr) return next;
        cpu.r[6] = cpu.pop32();
    }
    const uint32_t st = cpu.rd32(0x628c98);
    const uint32_t off = st << 7;
    const uint32_t mip_filter = mip ? 2u : 0u;
    if (cpu.rd32(off + 0x6318f4u) != mip_filter)
    {
        cpu.wr32(off + 0x6318f4u, mip_filter);
        cpu.wr32(off + 0x214b04u, mip_filter);
        cpu.wr32(0x214ae8u, cpu.rd32(0x214ae8u) | (1u << (st & 31u)));
    }
    cpu.r[0] = (cpu.r[0] & ~0xffu) | 1u;
    return cpu.pop32();
}

uint32_t init_xpr_font(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    return sgt::greek::init_font_hook(cpu, graphics, log);
}

uint32_t crt_strncmp(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t n = cpu.rd32(cpu.r[4] + 12);
    if (!n)
    {
        cpu.r[0] = 0;
        return cpu.pop32();
    }
    const auto* s1 = reinterpret_cast<const unsigned char*>(cpu.host(cpu.rd32(cpu.r[4] + 4)));
    const auto* s2 = reinterpret_cast<const unsigned char*>(cpu.host(cpu.rd32(cpu.r[4] + 8)));
    for (uint32_t i = 0; i < n; ++i)
    {
        const unsigned char a = s1[i], b = s2[i];
        if (a != b)
        {
            cpu.r[0] = a < b ? 0xffffffffu : 1u;
            return cpu.pop32();
        }
        if (a == 0) break;
    }
    cpu.r[0] = 0;
    return cpu.pop32();
}

uint32_t sega_store_matrix(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    uint32_t dst = cpu.rd32(cpu.r[4] + 4);
    if (!dst) dst = cpu.rd32(0xa54ea8);
    std::memcpy(cpu.host(dst), cpu.host(0x4aa7a0), 64);
    cpu.r[0] = dst;
    return cpu.pop32();
}

uint32_t sega_load_matrix(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    uint32_t src = cpu.rd32(cpu.r[4] + 4);
    if (!src) src = cpu.rd32(0xa54ea8);
    std::memcpy(cpu.host(0x4aa7a0), cpu.host(src), 64);
    cpu.r[0] = src;
    return cpu.pop32();
}

inline bool sega_pop_matrix_impl(Cpu& cpu, int32_t n)
{
    if (n < 1) n = 1;
    const int32_t cur = static_cast<int16_t>(cpu.rd16(0xa54ea0));
    const int32_t cap = static_cast<int16_t>(cpu.rd16(0xa54ea2));
    const int32_t dec = (n > cur) ? cur : n;
    const int32_t ptr_dec = (cap < cur) ? ((cap - cur) + dec) : dec;
    cpu.wr16(0xa54ea0, static_cast<uint16_t>(cur - dec));
    cpu.wr32(0xa54ea8, cpu.rd32(0xa54ea8) - static_cast<uint32_t>(ptr_dec) * 0x40u);
    return n <= cur;
}

uint32_t sega_pop_matrix(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const int32_t n = static_cast<int32_t>(cpu.rd32(cpu.r[4] + 4));
    cpu.r[0] = sega_pop_matrix_impl(cpu, n) ? 1u : 0u;
    return cpu.pop32();
}

uint32_t sega_pop_load_matrix(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const int32_t n = static_cast<int32_t>(cpu.rd32(cpu.r[4] + 4));
    const bool ok = sega_pop_matrix_impl(cpu, n);
    std::memcpy(cpu.host(0x4aa7a0), cpu.host(cpu.rd32(0xa54ea8)), 64);
    cpu.r[0] = ok ? 1u : 0u;
    return cpu.pop32();
}

uint32_t sega_push_matrix(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t src = cpu.rd32(cpu.r[4] + 4);
    const uint32_t top = cpu.rd32(0xa54ea8);
    std::memcpy(cpu.host(top), cpu.host(0x4aa7a0), 64);
    if (src) std::memcpy(cpu.host(0x4aa7a0), cpu.host(src), 64);
    const int16_t cur = static_cast<int16_t>(static_cast<int16_t>(cpu.rd16(0xa54ea0)) + 1);
    const int16_t cap = static_cast<int16_t>(cpu.rd16(0xa54ea2));
    cpu.wr16(0xa54ea0, static_cast<uint16_t>(cur));
    if (cur < cap)
    {
        cpu.wr32(0xa54ea8, top + 0x40u);
        cpu.r[0] = 1;
    }
    else
    {
        cpu.r[0] = 0;
    }
    return cpu.pop32();
}

uint32_t sega_course_raycast(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t sp = cpu.r[4];
    const uint32_t mesh = cpu.rd32(sp + 4);
    const float x0 = cpu.rdf32(sp + 8), y0 = cpu.rdf32(sp + 12), z0 = cpu.rdf32(sp + 16);
    const float x1 = cpu.rdf32(sp + 20), y1 = cpu.rdf32(sp + 24), z1 = cpu.rdf32(sp + 28);
    const float min_x = x1 < x0 ? x1 : x0, max_x = x1 < x0 ? x0 : x1;
    const float min_y = y1 < y0 ? y1 : y0, max_y = y1 < y0 ? y0 : y1;
    const float min_z = z1 < z0 ? z1 : z0, max_z = z1 < z0 ? z0 : z1;
    int32_t hit = 0;
    float best_dist2 = 0.0f;
    cpu.wr32(0x5ec7e4, 0);
    const int32_t count = static_cast<int32_t>(cpu.rd32(mesh + 0x8c));
    if (count > 0)
    {
        const uint32_t parts_addr = cpu.rd32(mesh + 0x90);
        const auto* parts_base = cpu.host(parts_addr);
        const float nscale = cpu.rdf32(0x2b7b2c);
        const float one = cpu.rdf32(0x29ac34);
        const bool two_sided = cpu.rd32(0x5ec888) != 0;
        for (int32_t p = 0; p < count; ++p)
        {
            const uint8_t* part = parts_base + size_t(p) * 0xa8;
            const auto* box = reinterpret_cast<const float*>(part + 0x80);
            if (min_y <= box[1] && box[4] <= max_y && min_x <= box[0] &&
                min_z <= box[2] && box[3] <= max_x && box[5] <= max_z)
            {
                int32_t idx_count = 0;
                std::memcpy(&idx_count, part + 0xa0, 4);
                const int32_t tri_count = idx_count / 3;
                if (tri_count > 0)
                {
                    uint32_t vtx_addr = 0, idx_addr = 0;
                    std::memcpy(&vtx_addr, part + 0x9c, 4);
                    std::memcpy(&idx_addr, part + 0xa4, 4);
                    const uint8_t* vtx_base = cpu.host(vtx_addr);
                    const auto* indices = reinterpret_cast<const uint16_t*>(cpu.host(idx_addr));
                    for (int32_t t = 0; t < tri_count; ++t)
                    {
                        const uint16_t i0 = indices[t * 3 + 0];
                        const uint16_t i1 = indices[t * 3 + 1];
                        const uint16_t i2 = indices[t * 3 + 2];
                        const uint8_t* v0b = vtx_base + size_t(i0) * 0x14;
                        const auto* v0 = reinterpret_cast<const float*>(v0b);
                        const auto* n0 = reinterpret_cast<const int16_t*>(v0b + 12);
                        const float nx = float(n0[0]) * nscale;
                        const float ny = float(n0[1]) * nscale;
                        const float nz = float(n0[2]) * nscale;
                        const float d = -(v0[0] * nx + v0[2] * nz + v0[1] * ny);
                        const float d1 = nx * x1 + ny * y1 + nz * z1 + d;
                        float t0, t1;
                        if (d1 <= 0.0f)
                        {
                            const float d0 = nx * x0 + ny * y0 + nz * z0 + d;
                            if (!(d0 > 0.0f)) continue;
                            t1 = -d1;
                            t0 = d0;
                        }
                        else if (two_sided)
                        {
                            const float d0 = nx * x0 + ny * y0 + nz * z0 + d;
                            if (!(d0 < 0.0f)) continue;
                            t1 = d1;
                            t0 = -d0;
                        }
                        else continue;
                        const float inv = one / (t0 + t1);
                        const float ix = (t1 * x0 + t0 * x1) * inv;
                        const float iy = (t1 * y0 + t0 * y1) * inv;
                        const float iz = (t1 * z0 + t0 * z1) * inv;
                        const auto* v1 = reinterpret_cast<const float*>(vtx_base + size_t(i1) * 0x14);
                        const auto* v2 = reinterpret_cast<const float*>(vtx_base + size_t(i2) * 0x14);
                        const float ax = std::fabs(nx), ay = std::fabs(ny), az = std::fabs(nz);
                        bool inside = false;
                        if (ax >= ay && ax >= az)
                        {
                            inside =
                                (((v1[2] - v0[2]) * (v0[1] - iy) - (v0[2] - iz) * (v1[1] - v0[1])) * nx >= 0.0f) &&
                                (((v1[1] - iy) * (v2[2] - v1[2]) - (v1[2] - iz) * (v2[1] - v1[1])) * nx >= 0.0f) &&
                                (((v0[2] - v2[2]) * (v2[1] - iy) - (v2[2] - iz) * (v0[1] - v2[1])) * nx >= 0.0f);
                        }
                        else if (ay >= ax && ay >= az)
                        {
                            inside =
                                (((v0[2] - iz) * (v1[0] - v0[0]) - (v0[0] - ix) * (v1[2] - v0[2])) * ny >= 0.0f) &&
                                (((v1[2] - iz) * (v2[0] - v1[0]) - (v1[0] - ix) * (v2[2] - v1[2])) * ny >= 0.0f) &&
                                (((v0[0] - v2[0]) * (v2[2] - iz) - (v0[2] - v2[2]) * (v2[0] - ix)) * ny >= 0.0f);
                        }
                        else
                        {
                            inside =
                                (((v0[0] - ix) * (v1[1] - v0[1]) - (v0[1] - iy) * (v1[0] - v0[0])) * nz >= 0.0f) &&
                                (((v2[1] - v1[1]) * (v1[0] - ix) - (v2[0] - v1[0]) * (v1[1] - iy)) * nz >= 0.0f) &&
                                (((v2[0] - ix) * (v0[1] - v2[1]) - (v0[0] - v2[0]) * (v2[1] - iy)) * nz >= 0.0f);
                        }
                        if (!inside) continue;
                        const float dist2 = (x0 - ix) * (x0 - ix) + (y0 - iy) * (y0 - iy) + (z0 - iz) * (z0 - iz);
                        if (!hit || dist2 < best_dist2)
                        {
                            hit = 1;
                            best_dist2 = dist2;
                            cpu.wr32(0x5ec7f0, idx_addr + uint32_t(t) * 6u);
                            cpu.wrf32(0x5ec7e0, iz);
                            cpu.wrf32(0x5ec7e8, dist2);
                            cpu.wrf32(0x5ec7ec, d);
                            cpu.wrf32(0x5ec7f4, nx);
                            cpu.wrf32(0x5ec7f8, iy);
                            cpu.wrf32(0x5ec7fc, ny);
                            cpu.wrf32(0x5ec880, ix);
                            cpu.wrf32(0x5ec884, nz);
                            auto* dst_name = reinterpret_cast<char*>(cpu.host(0x5ec800));
                            const auto* src_name = reinterpret_cast<const char*>(part);
                            for (size_t k = 0; k < 0x80; ++k)
                            {
                                dst_name[k] = src_name[k];
                                if (src_name[k] == '\0') break;
                            }
                        }
                    }
                }
            }
            cpu.wr32(0x5ec7e4, static_cast<uint32_t>(hit));
        }
    }
    cpu.r[0] = hit != 0 ? 1u : 0u;
    return cpu.pop32();
}

uint32_t sega_radix_sort(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t param = cpu.rd32(cpu.r[4] + 4);
    const int32_t count = static_cast<int32_t>(cpu.rd32(0x6206f8));
    if (count > 0)
    {
        uint32_t src_addr = cpu.rd32(0x6288f8);
        uint32_t dst_addr = cpu.rd32(0x6288fc);
        if (param != 0)
        {
            src_addr = param;
            dst_addr = param + 0x400u;
        }
        auto* src = reinterpret_cast<uint32_t*>(cpu.host(src_addr));
        auto* dst = reinterpret_cast<uint32_t*>(cpu.host(dst_addr));
        uint8_t* mem = cpu.host(0);
        for (int b = 0; b < 256; ++b)
        {
            uint32_t node = src[b];
            src[b] = 0;
            while (node)
            {
                uint32_t next;
                std::memcpy(&next, mem + node + 0x70, 4);
                const uint32_t bucket = mem[node + 1];
                std::memcpy(mem + node + 0x70, &dst[bucket], 4);
                dst[bucket] = node;
                node = next;
            }
        }
        for (int b = 255; b >= 0; --b)
        {
            uint32_t node = dst[b];
            dst[b] = 0;
            while (node)
            {
                uint32_t next;
                std::memcpy(&next, mem + node + 0x70, 4);
                const uint32_t bucket = mem[node + 2];
                std::memcpy(mem + node + 0x70, &src[bucket], 4);
                src[bucket] = node;
                node = next;
            }
        }
        for (int b = 0; b < 256; ++b)
        {
            uint32_t node = src[b];
            src[b] = 0;
            while (node)
            {
                uint32_t key, next;
                std::memcpy(&key, mem + node, 4);
                std::memcpy(&next, mem + node + 0x70, 4);
                const uint32_t bucket = (key + 0x80000000u) >> 24;
                std::memcpy(mem + node + 0x70, &dst[bucket], 4);
                dst[bucket] = node;
                node = next;
            }
        }
    }
    cpu.r[0] = 1;
    return cpu.pop32();
}

static void transform_course_sphere_impl(Cpu& cpu, float* pt)
{
    const uint32_t device = cpu.rd32(0x214f88);
    const auto* view = reinterpret_cast<const float*>(cpu.host(device + 0xc60));
    const auto* cur = reinterpret_cast<const float*>(cpu.host(0x4aa7a0));
    const __m128 vx = _mm_set1_ps(pt[0]);
    const __m128 vy = _mm_set1_ps(pt[1]);
    const __m128 vz = _mm_set1_ps(pt[2]);
    const __m128 p1 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(vx, _mm_loadu_ps(cur)), _mm_mul_ps(vy, _mm_loadu_ps(cur + 4))),
                                 _mm_add_ps(_mm_mul_ps(vz, _mm_loadu_ps(cur + 8)), _mm_loadu_ps(cur + 12)));
    const __m128 p2 = _mm_add_ps(
        _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(p1, p1, 0x00), _mm_loadu_ps(view)),
                   _mm_mul_ps(_mm_shuffle_ps(p1, p1, 0x55), _mm_loadu_ps(view + 4))),
        _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(p1, p1, 0xaa), _mm_loadu_ps(view + 8)),
                   _mm_mul_ps(_mm_shuffle_ps(p1, p1, 0xff), _mm_loadu_ps(view + 12))));
    alignas(16) float out[4];
    _mm_store_ps(out, p2);
    auto* scratch = reinterpret_cast<float*>(cpu.host(0x4aa8b0));
    scratch[0] = out[0];
    scratch[1] = out[1];
    scratch[2] = -out[2];
    scratch[3] = out[3];
    pt[0] = out[0];
    pt[1] = out[1];
    pt[2] = out[2];
}

uint32_t sega_transform_course_sphere(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t pt_addr = cpu.rd32(cpu.r[4] + 4);
    transform_course_sphere_impl(cpu, reinterpret_cast<float*>(cpu.host(pt_addr)));
    return cpu.pop32();
}

static bool test_camera_sphere_frustum_impl(Cpu& cpu, const float* pt, float r)
{
    const uint32_t ecx = cpu.rd32(0x6206fc);
    if (ecx == 0xffffffffu || cpu.rd32(0x620700) == 0xffffffffu) return false;
    if (0.0f > pt[2] + r) return false;
    const uint32_t off = ecx << 6;
    const float p00 = cpu.rdf32(0x5ee240 + off);
    const float p20 = cpu.rdf32(0x5ee260 + off);
    const float one = cpu.rdf32(0x29ac34);
    const float mone = cpu.rdf32(0x29ac10);
    const float zero = cpu.rdf32(0x29ac3c);
    const float p00_sq = p00 * p00;

    const float a = one - p20;
    const float len1 = std::sqrt(a * a + p00_sq);
    const float pz1 = pt[2] + (a / len1) * r;
    const float px1 = pt[0] + ((mone / len1) * p00) * r;
    if (0.0f > (pz1 - p00) * a - (px1 - a) * p00) return false;

    const float b = p20 + one;
    const float nb = 0.0f - b;
    const float len2 = std::sqrt(b * b + p00_sq);
    const float inv2 = one / len2;
    const float pz2 = pt[2] + (b * inv2) * r;
    const float px2 = pt[0] + (inv2 * p00) * r;
    if ((pz2 - p00) * nb - (px2 - nb) * p00 > zero) return false;

    const float p21 = cpu.rdf32(0x5ee264 + off);
    const float p11 = cpu.rdf32(0x5ee254 + off);
    const float c = one - p21;
    const float len3 = std::sqrt(c * c + p00_sq);
    const float pz3 = pt[2] + (a / len3) * r;
    const float py3 = pt[1] + ((mone / len3) * p00) * r;
    if (0.0f > (pz3 - p11) * c - (py3 - c) * p11) return false;

    const float d = p21 + one;
    const float nd = 0.0f - d;
    const float len4 = std::sqrt(d * d + p00_sq);
    const float inv4 = one / len4;
    const float pz4 = pt[2] + (d * inv4) * r;
    const float py4 = pt[1] + (inv4 * p00) * r;
    if ((pz4 - p11) * nd - (py4 - nd) * p11 > 0.0f) return false;

    return true;
}

uint32_t sega_test_camera_sphere_frustum(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t pt_addr = cpu.rd32(cpu.r[4] + 4);
    const float r = cpu.rdf32(cpu.r[4] + 8);
    const bool visible = test_camera_sphere_frustum_impl(cpu, reinterpret_cast<const float*>(cpu.host(pt_addr)), r);
    cpu.r[0] = (cpu.r[0] & ~0xffu) | (visible ? 1u : 0u);
    return cpu.pop32();
}

uint32_t sega_test_course_sphere(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t ecx = cpu.rd32(0x6206fc);
    if (ecx == 0xffffffffu || cpu.rd32(0x620700) == 0xffffffffu)
    {
        cpu.r[0] &= ~0xffu;
        return cpu.pop32();
    }
    const uint32_t sp = cpu.r[4];
    float pt[3] = {cpu.rdf32(sp + 4), cpu.rdf32(sp + 8), cpu.rdf32(sp + 12)};
    const float r = cpu.rdf32(sp + 16);
    const uint32_t out_proj = cpu.rd32(sp + 20);
    transform_course_sphere_impl(cpu, pt);
    const uint32_t cam = cpu.rd32(0x6206fc);
    const float p11 = cpu.rdf32(0x5ee254 + (cam << 6));
    cpu.wrf32(0x5e7f68, pt[2]);
    if (cpu.rdf32(0x2a6be8) > pt[2])
        cpu.wrf32(out_proj, r * cpu.rdf32(0x2c0b40));
    else
        cpu.wrf32(out_proj, (p11 / pt[2]) * r);
    const bool visible = test_camera_sphere_frustum_impl(cpu, pt, r);
    cpu.r[0] = (cpu.r[0] & ~0xffu) | (visible ? 1u : 0u);
    return cpu.pop32();
}

uint32_t sega_invert_matrix4x4(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t arg = cpu.rd32(cpu.r[4] + 4);
    const bool use_current = (arg == 0);
    const uint32_t dst_addr = use_current ? cpu.rd32(0xa54ea8) : arg;
    auto* dst = reinterpret_cast<float*>(cpu.host(dst_addr));
    if (use_current) std::memcpy(dst, cpu.host(0x4aa7a0), 64);
    double m[16];
    for (int i = 0; i < 16; ++i) m[i] = dst[i];
    double inv[16];
    inv[0] = m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15] + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
    inv[4] = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15] - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
    inv[8] = m[4]*m[9]*m[15] - m[4]*m[11]*m[13] - m[8]*m[5]*m[15] + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
    inv[12] = -m[4]*m[9]*m[14] + m[4]*m[10]*m[13] + m[8]*m[5]*m[14] - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];
    inv[1] = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15] - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
    inv[5] = m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15] + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
    inv[9] = -m[0]*m[9]*m[15] + m[0]*m[11]*m[13] + m[8]*m[1]*m[15] - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
    inv[13] = m[0]*m[9]*m[14] - m[0]*m[10]*m[13] - m[8]*m[1]*m[14] + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];
    inv[2] = m[1]*m[6]*m[15] - m[1]*m[7]*m[14] - m[5]*m[2]*m[15] + m[5]*m[3]*m[14] + m[13]*m[2]*m[7] - m[13]*m[3]*m[6];
    inv[6] = -m[0]*m[6]*m[15] + m[0]*m[7]*m[14] + m[4]*m[2]*m[15] - m[4]*m[3]*m[14] - m[12]*m[2]*m[7] + m[12]*m[3]*m[6];
    inv[10] = m[0]*m[5]*m[15] - m[0]*m[7]*m[13] - m[4]*m[1]*m[15] + m[4]*m[3]*m[13] + m[12]*m[1]*m[7] - m[12]*m[3]*m[5];
    inv[14] = -m[0]*m[5]*m[14] + m[0]*m[6]*m[13] + m[4]*m[1]*m[14] - m[4]*m[2]*m[13] - m[12]*m[1]*m[6] + m[12]*m[2]*m[5];
    inv[3] = -m[1]*m[6]*m[11] + m[1]*m[7]*m[10] + m[5]*m[2]*m[11] - m[5]*m[3]*m[10] - m[9]*m[2]*m[7] + m[9]*m[3]*m[6];
    inv[7] = m[0]*m[6]*m[11] - m[0]*m[7]*m[10] - m[4]*m[2]*m[11] + m[4]*m[3]*m[10] + m[8]*m[2]*m[7] - m[8]*m[3]*m[6];
    inv[11] = -m[0]*m[5]*m[11] + m[0]*m[7]*m[9] + m[4]*m[1]*m[11] - m[4]*m[3]*m[9] - m[8]*m[1]*m[7] + m[8]*m[3]*m[5];
    inv[15] = m[0]*m[5]*m[10] - m[0]*m[6]*m[9] - m[4]*m[1]*m[10] + m[4]*m[2]*m[9] + m[8]*m[1]*m[6] - m[8]*m[2]*m[5];
    const double det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
    if (det != 0.0)
    {
        const double rdet = 1.0 / det;
        for (int i = 0; i < 16; ++i) dst[i] = float(inv[i] * rdet);
        if (use_current) std::memcpy(cpu.host(0x4aa7a0), dst, 64);
    }
    cpu.fpush(float(det));
    return cpu.pop32();
}

static uint32_t reset_material_cache_direct(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                                            XboxAudio& audio, std::ostream& log, uint32_t material)
{
    cpu.wr32(0x628cf4, 0xffffffffu);
    cpu.wr32(0x628cf8, 0xffffffffu);
    const uint32_t factor = cpu.rd32(material + 0x30);
    if (cpu.rd32(0x631d38) != factor)
    {
        cpu.wr32(0x631d38, factor);
        cpu.push32(factor);
        cpu.push32(0x1725dd);
        cpu.eip = 0x204710;
        if (graphics) graphics->consume_commands_inline(cpu, log);
        const auto next = set_texture_factor(cpu, files, graphics, input, audio, log);
        if (next != 0x1725dd) return next;
    }
    cpu.wr32(0x628cd8, cpu.rd32(material + 0x30));
    cpu.wr32(0x628d14, ~cpu.rd32(material + 4));
    const int32_t tex_count = int32_t(cpu.rd32(material + 0x8c));
    cpu.wr32(0x628cc8, 0xffffffffu);
    cpu.wr32(0x628cb4, 0);
    if (tex_count > 0) cpu.wr32(0x628d04, ~cpu.rd32(material + 0x94));
    cpu.wr32(0x628ccc, 0xffffffffu);
    cpu.wr32(0x628cb8, 0);
    if (tex_count > 1) cpu.wr32(0x628d08, ~cpu.rd32(material + 0xa8));
    cpu.wr32(0x628cd0, 0xffffffffu);
    cpu.wr32(0x628cbc, 0);
    if (tex_count > 2) cpu.wr32(0x628d0c, ~cpu.rd32(material + 0xbc));
    cpu.wr32(0x628cd4, 0xffffffffu);
    cpu.wr32(0x628cc0, 0);
    if (tex_count > 3) cpu.wr32(0x628d10, ~cpu.rd32(material + 0xd0));
    if (int32_t(cpu.rd32(material + 0x78)) > 0)
        cpu.wr32(0x498b28, ~cpu.rd32(cpu.rd32(material + 0x7c)));
    return 0;
}

uint32_t sega_reset_material_cache(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                                   XboxAudio& audio, std::ostream& log)
{
    cpu.push32(cpu.r[6]);
    const uint32_t material = cpu.r[6] = cpu.rd32(cpu.r[4] + 8);
    cpu.push32(cpu.r[7]);
    cpu.r[7] = 0xffffffffu;
    const uint32_t bail = reset_material_cache_direct(cpu, files, graphics, input, audio, log, material);
    if (bail) return bail;
    cpu.r[7] = cpu.pop32();
    cpu.r[0] = (cpu.r[0] & ~0xffu) | 1u;
    cpu.r[6] = cpu.pop32();
    return cpu.pop32();
}

uint32_t transparent_material_draw(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                                   XboxAudio& audio, std::ostream& log)
{
    const uint32_t material = cpu.rd32(cpu.r[4] + 4);
    const uint32_t sort_mode = cpu.rd32(0x498c30);
    if (sort_mode != 0)
    {
        const int32_t count = int32_t(cpu.rd32(0x6206f8));
        if (input && input->qol)
        {
            if (count == 0) input->qol->clear_goods_deferred_materials();
            if (input->qol->is_goods_cull_override_active())
                input->qol->record_goods_deferred_material(material);
        }
        if (count >= 0x5dc)
        {
            cpu.r[0] &= ~0xffu;
            return cpu.pop32();
        }
        if (graphics) graphics->record_deferred_car_mesh(cpu, uint32_t(count), material);
        const float floor_yaw = showroom_floor_material_yaw(cpu, input, material);
        const bool rotate_deferred_floor = std::abs(floor_yaw) >= 1e-6f;
        bool pushed_world = false;
        if (cpu.rd32(0x5f5f40) == 0 || rotate_deferred_floor)
        {
            const int32_t mcount = int32_t(cpu.rd32(0x5f5f44));
            if (mcount >= 0x1f4)
            {
                cpu.r[0] &= ~0xffu;
                return cpu.pop32();
            }
            cpu.wr32(0x5f5f40, rotate_deferred_floor ? 0u : 1u);
            cpu.wr32(0x5f5f44, uint32_t(mcount + 1));
            const uint32_t dev = cpu.rd32(0x214f88);
            const uint32_t dst_world = 0x5ee240u + uint32_t(mcount) * 0x40u;
            std::memcpy(cpu.host(dst_world), cpu.host(dev + 0xde0u), 64);
            if (rotate_deferred_floor)
                XboxQol::rotate_world_matrix_y(cpu, dst_world, floor_yaw);
            pushed_world = true;
        }
        const uint32_t entry = 0x5f5f48u + uint32_t(count) * 0x74u;
        cpu.wr32(0x6206f8, uint32_t(count + 1));
        const uint32_t world_ptr = 0x5ee200u + cpu.rd32(0x5f5f44) * 0x40u;
        const uint32_t view_ptr = 0x5ee240u + cpu.rd32(0x620700) * 0x40u;
        const uint32_t proj_ptr = 0x5ee240u + cpu.rd32(0x6206fc) * 0x40u;
        cpu.wr32(entry + 0x04, world_ptr);
        cpu.wr32(entry + 0x08, view_ptr);
        cpu.wr32(entry + 0x0c, proj_ptr);
        cpu.wr32(entry + 0x6c, 0u);
        cpu.wr32(entry + 0x30, material);
        cpu.wr32(entry + 0x20, 0u);
        if (cpu.rd8(0x628d19) == 1)
        {
            cpu.wr8(entry + 0x24, 1u);
            cpu.wr32(entry + 0x28, cpu.rd32(0x628ce0));
            cpu.wr32(entry + 0x2c, cpu.rd32(0x628cfc));
        }
        else
        {
            cpu.wr8(entry + 0x24, 0u);
        }
        std::memcpy(cpu.host(entry + 0x10), cpu.host(0x6280e8), 16);
        cpu.wr32(entry + 0x70, 0u);

        const auto* w = reinterpret_cast<const float*>(cpu.host(world_ptr));
        const auto* v = reinterpret_cast<const float*>(cpu.host(view_ptr));
        float z = 0.f;
        if (sort_mode == 2 && cpu.rdf32(material + 0x14) > cpu.rdf32(0x29ac3c))
        {
            const float r0 = ((w[2] * v[10] + w[1] * v[6]) + w[3] * v[14]) + v[2] * w[0];
            const float r1 = ((w[6] * v[10] + w[5] * v[6]) + w[7] * v[14]) + w[4] * v[2];
            const float r2 = ((w[10] * v[10] + w[9] * v[6]) + w[11] * v[14]) + w[8] * v[2];
            const float r3 = ((w[14] * v[10] + w[13] * v[6]) + w[15] * v[14]) + w[12] * v[2];
            z = ((cpu.rdf32(material + 0x10) * r2 + cpu.rdf32(material + 0x0c) * r1) + cpu.rdf32(material + 0x08) * r0) + r3;
        }
        else if (sort_mode == 2 || pushed_world)
        {
            z = (((w[15] * v[14] + w[14] * v[10]) + w[13] * v[6]) + w[12] * v[2]);
        }
        else
        {
            z = cpu.rdf32(cpu.rd32(0x628d30));
        }
        z = (cpu.rdf32(material + 0x18) + cpu.rdf32(0x628d20)) + z;
        cpu.wrf32(entry, z);
        uint32_t zbits = 0;
        std::memcpy(&zbits, &z, sizeof(zbits));
        const uint32_t bucket_addr = cpu.rd32(0x6288f8) + (zbits & 0xffu) * 4u;
        cpu.wr32(entry + 0x70, cpu.rd32(bucket_addr));
        cpu.wr32(0x628d30, entry);
        cpu.wr32(bucket_addr, entry);
        cpu.r[0] = (cpu.r[0] & ~0xffu) | 1u;
        return cpu.pop32();
    }

    // Immediate transparent draw path (DAT_00498c30 == 0).
    // Establish the exact stack frame of 0x172220 (PUSH EBX; PUSH ESI) so any rare
    // bailout resumes cleanly at 0x172231 or 0x1722b3.
    cpu.push32(cpu.r[3]);
    cpu.r[3] = 0;
    cpu.push32(cpu.r[6]);
    if (!graphics || !graphics->can_fast_simple_states(cpu, 8))
    {
        cpu.r[0] = 0;
        x86_compare_flags<4>(cpu, 0u, 0u);
        return 0x172231;
    }
    const auto write_rs = [&](uint32_t cache, uint32_t packet, uint32_t sdk, uint32_t val)
    {
        if (cpu.rd32(cache) == val) return;
        cpu.wr32(cache, val);
        graphics->try_simple_render_state(cpu, packet, val);
        cpu.wr32(sdk, val);
    };
    write_rs(0x631bd4, 0x40304, 0x214ddc, 1u);
    write_rs(0x631bd8, 0x40300, 0x214de0, 1u);
    write_rs(0x631bdc, 0x40340, 0x214de4, 1u);
    write_rs(0x631bd0, 0x4033c, 0x214dd8, 0x206u);
    const uint32_t mat_flags = cpu.rd32(material + 4);
    if (cpu.rd32(0x628d14) != mat_flags)
    {
        const uint32_t bflags = cpu.rd8(0x628d19) ? cpu.rd32(0x628cfc) : mat_flags;
        constexpr uint32_t factors[2][6] = {{0, 1, 0x302, 0x303, 0x300, 0x301},
                                            {0, 1, 0x302, 0x303, 0x306, 0x307}};
        const uint32_t src_sel = (bflags >> 7) & 15;
        if (src_sel <= 5) write_rs(0x631be0, 0x40344, 0x214de8, factors[1][src_sel]);
        const uint32_t dst_sel = (bflags >> 11) & 15;
        if (dst_sel <= 5) write_rs(0x631be4, 0x40348, 0x214dec, factors[0][dst_sel]);
    }
    cpu.r[6] = material;
    cpu.push32(material);
    cpu.push32(0x1722b3);
    cpu.eip = 0x171db0;
    const uint32_t next = begin_material_draw(cpu, files, graphics, input, audio, log);
    if (next != 0x1722b3) return next;
    cpu.r[4] += 4;
    cpu.r[6] = cpu.pop32();
    cpu.r[0] = (cpu.r[0] & ~0xffu) | 1u;
    cpu.r[3] = cpu.pop32();
    return cpu.pop32();
}

uint32_t sega_draw_material_list(Cpu& cpu, XboxFiles& files, XboxGraphics* graphics, XboxInput* input,
                                 XboxAudio& audio, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox material list without SDL");
    const auto ring_tight = [&]() -> bool
    {
        const uint32_t dev = cpu.rd32(0x214f88);
        return cpu.rd32(dev) + 256u >= cpu.rd32(dev + 4);
    };
    const auto set_rs_if_changed = [&](uint32_t title_cache, uint32_t reg, uint32_t sdk_cache, uint32_t val, uint32_t ret_pc) -> uint32_t
    {
        if (cpu.rd32(title_cache) == val) return 0;
        if (graphics->try_simple_render_state(cpu, reg, val))
        {
            cpu.wr32(title_cache, val);
            cpu.wr32(sdk_cache, val);
            return 0;
        }
        cpu.r[1] = reg;
        cpu.r[2] = val;
        cpu.wr32(title_cache, val);
        cpu.push32(ret_pc);
        cpu.eip = 0x204200;
        graphics->consume_commands_inline(cpu, log);
        const auto next = graphics->set_simple_render_state(cpu, log);
        if (next != ret_pc) return next;
        cpu.wr32(sdk_cache, val);
        return 0;
    };

    // Establish the exact stack frame of 0x172b50 so any rare bailout to guest x86
    // (0x171eec, 0x172220, ring wrap, etc.) resumes cleanly inside 0x172b50.
    cpu.r[4] -= 8;
    cpu.push32(cpu.r[3]);
    cpu.push32(cpu.r[5]);
    cpu.push32(cpu.r[6]);
    cpu.push32(cpu.r[7]);
    const uint32_t frame_esp = cpu.r[4];
    const uint32_t mesh_ptr = cpu.rd32(frame_esp + 0x1c);
    cpu.wr32(0x628ce8, cpu.rd32(0x628ce4));
    cpu.wr32(0x5f5f40, 0);
    bool first_material = (cpu.rd32(0x498b28) == 0xffffffffu);
    uint32_t saved_mask = cpu.rd32(frame_esp + 0x10);
    if (cpu.rd8(0x5eafa0) != 0)
    {
        saved_mask = cpu.rd32(0x214dfc);
        cpu.wr32(frame_esp + 0x10, saved_mask);
        const uint32_t masked = saved_mask & 0xfeffffffu;
        if (cpu.rd32(0x631bf4) != masked)
        {
            if (ring_tight())
            {
                cpu.r[3] = (cpu.r[3] & ~0xffu) | (first_material ? 1u : 0u);
                cpu.r[5] = 0;
                cpu.r[6] = masked;
                cpu.r[2] = masked;
                cpu.r[1] = 0x40358;
                cpu.wr32(0x631bf4, masked);
                cpu.push32(0x172bad);
                cpu.eip = 0x204200;
                return 0x204200;
            }
            const auto bail = set_rs_if_changed(0x631bf4, 0x40358, 0x214dfc, masked, 0x172bad);
            if (bail) return bail;
        }
    }
    const int32_t count = int32_t(cpu.rd32(mesh_ptr + 0x24));
    cpu.wr32(frame_esp + 0x14, 0);
    for (int32_t i = 0; i < count; ++i)
    {
        cpu.wr32(frame_esp + 0x14, uint32_t(i));
        const uint32_t mat_offset = uint32_t(i) * 0xe8u;
        if (ring_tight())
        {
            cpu.r[3] = (cpu.r[3] & ~0xffu) | (first_material ? 1u : 0u);
            cpu.r[5] = mat_offset;
            cpu.r[7] = mesh_ptr;
            return 0x172bd0;
        }
        const uint32_t material = cpu.rd32(mesh_ptr + 0x28) + mat_offset;
        const bool override_mode = (cpu.rd8(0x628d19) != 0);
        const uint32_t mat_flags = cpu.rd32(material + 4);
        if (override_mode || (mat_flags & 0x40u))
        {
            if (first_material && cpu.rd32(0x498c30) == 0)
            {
                const auto bail = reset_material_cache_direct(cpu, files, graphics, input, audio, log, material);
                if (bail) return bail;
                first_material = false;
            }
            cpu.r[3] = (cpu.r[3] & ~0xffu) | (first_material ? 1u : 0u);
            cpu.r[5] = mat_offset;
            cpu.r[6] = material;
            cpu.r[7] = mesh_ptr;
            cpu.push32(material);
            cpu.push32(0x172d30);
            cpu.eip = 0x172220;
            const uint32_t next = transparent_material_draw(cpu, files, graphics, input, audio, log);
            if (next != 0x172d30) return next;
            cpu.r[4] += 4;
            continue;
        }
        if (first_material)
        {
            const auto bail = reset_material_cache_direct(cpu, files, graphics, input, audio, log, material);
            if (bail) return bail;
            first_material = false;
        }
        const uint32_t changed = mat_flags ^ cpu.rd32(0x628d14);
        if (changed & 0x410040u)
        {
            if (mat_flags & 0x400000u)
            {
                if (auto bail = set_rs_if_changed(0x631bd4, 0x40304, 0x214ddc, 1u, 0x16f5e1)) return bail;
                if (auto bail = set_rs_if_changed(0x631be0, 0x40344, 0x214de8, 0u, 0x172c48)) return bail;
                if (auto bail = set_rs_if_changed(0x631be4, 0x40348, 0x214dec, 1u, 0x172c71)) return bail;
            }
            else if (!(mat_flags & 0x10000u))
            {
                if (auto bail = set_rs_if_changed(0x631bd4, 0x40304, 0x214ddc, 0u, 0x16f5e1)) return bail;
                if (auto bail = set_rs_if_changed(0x631bd8, 0x40300, 0x214de0, 0u, 0x16f611)) return bail;
            }
            else
            {
                if (auto bail = set_rs_if_changed(0x631bd4, 0x40304, 0x214ddc, 0u, 0x16f5e1)) return bail;
                if (auto bail = set_rs_if_changed(0x631bd8, 0x40300, 0x214de0, 1u, 0x16f611)) return bail;
                if (auto bail = set_rs_if_changed(0x631bdc, 0x40340, 0x214de4, 1u, 0x172cda)) return bail;
                if (auto bail = set_rs_if_changed(0x631bd0, 0x4033c, 0x214dd8, 0x206u, 0x172d00)) return bail;
            }
        }
        // Populate registers matching 0x172d06: PUSH ESI; CALL 0x171db0 so any
        // interior bailout from begin_material_draw returns seamlessly to 0x172d0c.
        cpu.r[3] = (cpu.r[3] & ~0xffu) | (first_material ? 1u : 0u);
        cpu.r[5] = mat_offset;
        cpu.r[6] = material;
        cpu.r[7] = mesh_ptr;
        cpu.push32(material);
        cpu.push32(0x172d0c);
        cpu.eip = 0x171db0;
        const uint32_t next = begin_material_draw(cpu, files, graphics, input, audio, log);
        if (next != 0x172d0c) return next;
        cpu.r[4] += 4; // pop material arg
    }
    cpu.wr32(0x498b2c, cpu.rd32(0x498b28));
    cpu.wr32(0x498b28, 0xffffffffu);
    if (cpu.rd8(0x5eafa0) != 0)
    {
        if (cpu.rd32(0x631bf4) != saved_mask)
        {
            if (ring_tight())
            {
                cpu.r[2] = saved_mask;
                cpu.r[6] = saved_mask;
                return 0x172d6e;
            }
            if (auto bail = set_rs_if_changed(0x631bf4, 0x40358, 0x214dfc, saved_mask, 0x172d88)) return bail;
        }
    }
    cpu.r[7] = cpu.pop32();
    cpu.r[6] = cpu.pop32();
    cpu.r[5] = cpu.pop32();
    cpu.r[0] = (cpu.r[0] & ~0xffu) | 1u;
    cpu.r[3] = cpu.pop32();
    cpu.r[4] += 8;
    return cpu.pop32();
}

uint32_t d3dx_vec3_transform(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t sp = cpu.r[4];
    const uint32_t out_addr = cpu.rd32(sp + 4);
    const auto* v = reinterpret_cast<const float*>(cpu.host(cpu.rd32(sp + 8)));
    const auto* m = reinterpret_cast<const float*>(cpu.host(cpu.rd32(sp + 12)));
    const __m128 r = _mm_add_ps(
        _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(v[0]), _mm_loadu_ps(m)), _mm_loadu_ps(m + 12)),
                   _mm_mul_ps(_mm_set1_ps(v[1]), _mm_loadu_ps(m + 4))),
        _mm_mul_ps(_mm_set1_ps(v[2]), _mm_loadu_ps(m + 8)));
    _mm_storeu_ps(reinterpret_cast<float*>(cpu.host(out_addr)), r);
    cpu.r[0] = out_addr;
    const auto caller = cpu.pop32();
    cpu.r[4] += 12;
    return caller;
}

uint32_t d3dx_matrix_multiply(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t sp = cpu.r[4];
    const uint32_t out_addr = cpu.rd32(sp + 4);
    const auto* a = reinterpret_cast<const float*>(cpu.host(cpu.rd32(sp + 8)));
    const auto* b = reinterpret_cast<const float*>(cpu.host(cpu.rd32(sp + 12)));
    const __m128 b0 = _mm_loadu_ps(b), b1 = _mm_loadu_ps(b + 4), b2 = _mm_loadu_ps(b + 8), b3 = _mm_loadu_ps(b + 12);
    __m128 rows[4];
    for (int i = 0; i < 4; ++i)
    {
        const __m128 r = _mm_loadu_ps(a + i * 4);
        rows[i] = _mm_add_ps(
            _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(r, r, 0x00), b0), _mm_mul_ps(_mm_shuffle_ps(r, r, 0x55), b1)),
            _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(r, r, 0xaa), b2), _mm_mul_ps(_mm_shuffle_ps(r, r, 0xff), b3)));
    }
    auto* dst = reinterpret_cast<float*>(cpu.host(out_addr));
    for (int i = 0; i < 4; ++i) _mm_storeu_ps(dst + i * 4, rows[i]);
    cpu.r[0] = out_addr;
    const auto caller = cpu.pop32();
    cpu.r[4] += 12;
    return caller;
}

uint32_t simple_render_state(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox render state without SDL");
    if (cpu.eip == 0x1720a0 || cpu.eip == 0x172160) return graphics->set_material_blend(cpu, log);
    return graphics->set_simple_render_state(cpu, log);
}

uint32_t draw_arrays(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox array draw without SDL");
    return cpu.eip == 0x207794 ? graphics->draw_user_vertices(cpu, log) : graphics->draw_vertices(cpu, log);
}

uint32_t end_primitive(Cpu& cpu, XboxFiles&, XboxGraphics* graphics, XboxInput*, XboxAudio&, std::ostream& log)
{
    if (!graphics) return cpu.stop(cpu.eip, "Xbox immediate draw without SDL");
    return graphics->end_primitive(cpu, log);
}

constexpr PlatformFunction functions[] = {
    {0x00012000, sega_atan},
    {0x000122e0, sega_atan2},
    {0x000125d0, sega_sin},
    {0x00012800, sega_asin},
    {0x000128b0, sega_cos},
    {0x00012ab0, sega_acos},
    {0x00012f30, sega_transform_vec4},
    {0x00012fb0, sega_store_matrix},
    {0x000130b0, sega_load_matrix},
    {0x000134a0, sega_pop_matrix},
    {0x00013500, sega_pop_load_matrix},
    {0x00013520, sega_push_matrix},
    {0x000136d0, sega_rotate_x},
    {0x00013810, sega_rotate_y},
    {0x000138a0, sega_rotate_z},
    {0x00013b00, sega_translate},
    {0x00013e70, sega_invert_matrix4x4},
    {0x0016c860, sega_transform_course_sphere},
    {0x0016c8c0, sega_test_camera_sphere_frustum},
    {0x0016cb40, sega_test_course_sphere},
    {0x0016de30, sega_course_raycast},
    {0x0016f5c0, set_cached_render_flag<0x631bd4, 0x40304, 0x16f5e1, 0x214ddc>},
    {0x0016f5f0, set_cached_render_flag<0x631bd8, 0x40300, 0x16f611, 0x214de0>},
    {0x0016f620, set_cached_render_flag<0x631be8, 0x4035c, 0x16f641, 0x214df0>},
    {0x0016fc80, mesh_shading},
    {0x0016fcc0, mesh_vertex_state},
    {0x0016fdf0, mesh_culling},
    {0x001709a0, sega_radix_sort},
    {0x00170b20, mesh_vertex_state},
    {0x00170b80, set_material_textures},
    {0x00170eb0, set_material_textures},
    {0x0017116f, set_material_textures},
    {0x001711bc, set_material_textures},
    {0x0017128c, set_material_textures},
    {0x001713cc, set_material_textures},
    {0x00171504, set_material_textures},
    {0x00171517, set_material_textures},
    {0x00171742, set_material_textures},
    {0x00171777, set_material_textures},
    {0x001717c0, prepare_mesh_record},
    {0x001719f8, prepare_material_mesh_draw},
    {0x00171a58, prepare_material_mesh_draw},
    {0x00171ad9, prepare_mesh_record},
    {0x00171d91, prepare_mesh_record},
    {0x00171db0, begin_material_draw},
    {0x00172023, finish_material_draw},
    {0x00172029, finish_material_draw},
    {0x0017202f, finish_material_draw},
    {0x00172047, finish_material_draw},
    {0x0017208e, finish_material_draw},
    {0x001720a0, simple_render_state},
    {0x00172160, simple_render_state},
    {0x00172220, transparent_material_draw},
    {0x001725b0, sega_reset_material_cache},
    {0x00172b50, sega_draw_material_list},
    {0x00173650, bind_2d_texture},
    {0x00178f60, init_xpr_font},
    {0x00186d8d, mount_utility_drive},
    {0x0018ce12, initialize_kernel_code_segment},
    {0x0018f854, d3dx_vec3_transform},
    {0x0018f920, d3dx_matrix_multiply},
    {0x001f04a0, crt_strncmp},
    {0x00204200, simple_render_state},
    {0x002043c0, update_viewport_projection},
    {0x00204620, mesh_culling},
    {0x00204710, set_texture_factor},
    {0x002047e0, set_dxt1_noise},
    {0x00204ac0, set_texture_coordinates},
    {0x00204e20, viewport_transform_packet},
    {0x00205140, set_multisample_target},
    {0x00205920, set_device_transform},
    {0x00205ab0, set_material},
    {0x00205af0, get_visibility_result},
    {0x00205dc0, bind_surface_resources},
    {0x00205ea0, write_surface_bindings},
    {0x002060d0, set_target_viewport},
    {0x00206750, bind_texture},
    {0x00206900, bind_mesh_indices},
    {0x002071e0, lock_vertex_buffer},
    {0x00207794, draw_arrays},
    {0x00207876, draw_arrays},
    {0x002078f0, draw_indexed_vertices},
    {0x0020790d, draw_indexed_vertices},
    {0x00207923, draw_indexed_vertices},
    {0x00207aae, draw_indexed_vertices},
    {0x00207c43, end_primitive},
    {0x00207c80, describe_fixed_vertices},
    {0x002083f0, bind_mesh_stream},
    {0x002087f0, set_vertex_shader},
    {0x00208c9d, finish_surface_lock},
    {0x0020ab20, create_graphics_device},
    {0x0020b1f0, write_transform_packet},
    {0x0020b560, kick_off},
    {0x0020b680, write_fence},
    {0x0020b694, write_fence},
    {0x0020b74a, read_gpu_completion},
    {0x0020b877, read_gpu_completion},
    {0x0020ba50, wait_for_gpu},
    {0x0020bb90, multiply_transform},
    {0x0020bc90, specular_coefficients},
    {0x0020bcd0, specular_coefficients},
    {0x0020bd02, specular_coefficients},
    {0x0020bd16, specular_coefficients},
    {0x0020be40, inverse_transform},
    {0x0020e4b6, configure_tile},
    {0x0020e6a4, configure_tile},
    {0x0020e930, color_material_sources},
    {0x0020eec0, write_texture_states},
    {0x0020f290, write_texture_states},
    {0x0020f2e0, write_texture_states},
    {0x0020f650, write_light_colors},
    {0x0020f740, emit_material_colors},
    {0x0020f900, write_specular_parameters},
    {0x0020f934, write_specular_parameters},
    {0x0020f963, write_specular_parameters},
    {0x0020f9c2, write_specular_parameters},
    {0x0020f9f1, write_specular_parameters},
    {0x0020fa40, write_dirty_light_banks},
    {0x0020fa58, write_dirty_light_banks},
    {0x0020fac9, write_dirty_light_banks},
    {0x0020faed, write_dirty_light_banks},
    {0x0020fb06, write_dirty_light_banks},
    {0x0020fb32, write_dirty_light_banks},
    {0x0020fd5b, write_dirty_light_banks},
    {0x0020ff90, flush_device_state},
    {0x0020ffa9, flush_device_state},
    {0x0020ffb5, flush_device_state},
    {0x0020ffc2, flush_device_state},
    {0x0020ffce, flush_device_state},
    {0x0020ffd9, flush_device_state},
    {0x0020ffe4, flush_device_state},
    {0x0020fff3, flush_device_state},
    {0x0020ffff, flush_device_state},
    {0x00210010, set_vertex_streams},
    {0x00210038, set_vertex_streams},
    {0x0021007f, set_vertex_streams},
    {0x00226c57, effect_data},
    {0x00226d28, download_audio_effects},
    {0x00226dc1, effect_data},
    {0x00226e6a, effect_data},
    {0x0022745f, set_mixbin_headroom},
    {0x00227947, initialize_audio},
    {0x00227bca, audio_stream},
    {0x00227c48, audio_stream},
    {0x002282d3, audio_stream},
    {0x002283a5, audio_stream},
    {0x0022869c, audio_stream},
    {0x0022872b, audio_stream},
    {0x0022ac66, audio_buffer},
    {0x0022acd9, audio_buffer},
    {0x0022ad1b, audio_buffer},
    {0x0022b125, audio_buffer},
    {0x0022b1f3, audio_buffer},
    {0x0022b383, audio_buffer},
    {0x0022b39d, audio_buffer},
    {0x0022b4ed, audio_buffer},
    {0x0028e1db, network_entropy},
    {0x0029273e, controller_service},
    {0x00292743, controller_service},
    {0x00292765, controller_service},
    {0x002927d2, controller_service},
    {0x00292828, controller_service},
    {0x00292834, controller_service},
    {0x00292a0c, controller_service},
    {0x00292a7f, controller_service},
};
static_assert([] {
    for (size_t i = 1; i < std::size(functions); ++i)
        if (functions[i - 1].address >= functions[i].address) return false;
    return true;
}());
constexpr auto first_block = functions[0].address >> 8;
constexpr auto last_block = functions[std::size(functions) - 1].address >> 8;
static_assert(std::size(functions) <= UINT8_MAX);
constexpr auto service_blocks = [] {
    std::array<uint8_t, last_block - first_block + 1> blocks{};
    uint8_t used = 0;
    for (const auto& function : functions)
    {
        auto& block = blocks[(function.address >> 8) - first_block];
        if (!block) block = ++used;
    }
    return blocks;
}();
constexpr auto service_slots = [] {
    // Block zero is empty. Other blocks store one-based function indices.
    std::array<std::array<uint8_t, 256>, service_blocks.back() + 1> slots{};
    for (size_t i = 0; i < std::size(functions); ++i)
    {
        const auto address = functions[i].address;
        slots[service_blocks[(address >> 8) - first_block]][address & 255] = uint8_t(i + 1);
    }
    return slots;
}();
const auto service_handlers = [] {
    std::array<XboxPlatformService, std::size(functions) + 1> handlers{};
#ifdef _WIN32
    const bool translated_specular = GetEnvironmentVariableW(L"SGT_TRANSLATED_SPECULAR", nullptr, 0) != 0;
#else
    const bool translated_specular = std::getenv("SGT_TRANSLATED_SPECULAR") != nullptr;
#endif
    for (size_t i = 0; i < std::size(functions); ++i)
    {
        const auto handler = functions[i].invoke;
        if (translated_specular && (handler == specular_coefficients || handler == write_specular_parameters)) continue;
        handlers[i + 1] = handler;
    }
    return handlers;
}();
}

XboxPlatformService xbox_platform_service(uint32_t address)
{
    const auto block = (address >> 8) - first_block;
    if (block >= service_blocks.size()) return nullptr;
    const auto slot = service_slots[service_blocks[block]][address & 255];
    return service_handlers[slot];
}

void for_each_xbox_platform_service(void (*callback)(uint32_t address, XboxPlatformService service, void* context), void* context)
{
    for (size_t i = 0; i < std::size(functions); ++i)
    {
        if (service_handlers[i + 1]) callback(functions[i].address, service_handlers[i + 1], context);
    }
}
