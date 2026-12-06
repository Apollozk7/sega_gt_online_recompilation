#define NOMINMAX
#include "xbox/native_services_internal.h"
#include "x86_ops.h"
#include "render/xbox_graphics.h"
#include "input/xbox_input.h"
#include "qol/xbox_qol.h"
#include "qol/greek_localization.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <immintrin.h>

namespace xbox_services
{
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

} // namespace xbox_services
