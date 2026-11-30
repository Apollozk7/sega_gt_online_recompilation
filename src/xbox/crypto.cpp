#include "xbox/crypto.h"
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <vector>

void load_xbox_disk_key(const std::filesystem::path& directory, uint8_t* key)
{
    std::filesystem::create_directories(directory);
    const auto path = directory / "hdd-key.bin";
    if (!std::filesystem::exists(path))
    {
        if (BCryptGenRandom(nullptr, key, 16, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
            throw std::runtime_error("Cannot generate virtual Xbox HDD key");
        const auto stage = directory / "hdd-key.writing";
        // The package session mutex serializes disk users. Only publish a
        // complete key; an interrupted first boot can recreate the stage.
        std::ofstream out(stage, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(key), 16);
        out.close();
        if (!out || !MoveFileExW(stage.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH))
        {
            std::error_code ec;
            std::filesystem::remove(stage, ec);
            throw std::runtime_error("Cannot publish virtual Xbox HDD key");
        }
    }
    std::ifstream in(path, std::ios::binary);
    if (!in.read(reinterpret_cast<char*>(key), 16) || in.peek() != std::char_traits<char>::eof())
        throw std::runtime_error("Invalid virtual Xbox HDD key");
}

namespace
{
uint8_t* crypto_buffer(Cpu& cpu, uint32_t address, uint32_t bytes, bool output = false)
{
    const uint64_t end = uint64_t(address) + bytes;
    uint64_t offset = address;
    while (offset < end && end <= (uint64_t{1} << 32))
    {
        MEMORY_BASIC_INFORMATION info{};
        auto* ptr = cpu.host(static_cast<uint32_t>(offset));
        if (!VirtualQuery(ptr, &info, sizeof(info)) || info.State != MEM_COMMIT ||
            (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
            (output && !(info.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)))) break;
        offset += info.RegionSize - (uintptr_t(ptr) - uintptr_t(info.BaseAddress));
    }
    if (offset < end)
    {
        std::ostringstream message;
        message << "Xbox cryptography buffer at 0x" << std::hex << address << " is unmapped, caller 0x"
                << cpu.rd32(cpu.r[4]);
        throw std::runtime_error(message.str());
    }
    return cpu.host(address);
}

void xbox_hmac(Cpu& cpu)
{
    const auto sp = cpu.r[4];
    // Xbox uses the first SHA-1 block of key material even for oversized keys.
    const auto key_size = (std::min)(cpu.rd32(sp + 8), 64u);
    auto* key = crypto_buffer(cpu, cpu.rd32(sp + 4), key_size);
    auto* digest = crypto_buffer(cpu, cpu.rd32(sp + 28), 20, true);
    auto* first = crypto_buffer(cpu, cpu.rd32(sp + 12), cpu.rd32(sp + 16));
    auto* second = crypto_buffer(cpu, cpu.rd32(sp + 20), cpu.rd32(sp + 24));
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptCreateHash(BCRYPT_HMAC_SHA1_ALG_HANDLE, &hash, nullptr, 0,
                         key, key_size, 0) < 0)
        throw std::runtime_error("Cannot initialize Xbox HMAC-SHA1");
    NTSTATUS status = 0;
    if (cpu.rd32(sp + 16)) status = BCryptHashData(hash, first, cpu.rd32(sp + 16), 0);
    if (status >= 0 && cpu.rd32(sp + 24)) status = BCryptHashData(hash, second, cpu.rd32(sp + 24), 0);
    if (status >= 0)
        status = BCryptFinishHash(hash, digest, 20, 0);
    BCryptDestroyHash(hash);
    if (status < 0) throw std::runtime_error("Cannot finish Xbox HMAC-SHA1");
    cpu.eip = cpu.pop32();
    cpu.r[4] += 28;
}

// Windows A_SHA keeps the partial block first and counts bytes high word
// first. The guest context can be copied by the title between updates.
struct WindowsSha
{
    uint8_t block[64];
    uint32_t state[5], high, low;
};
static_assert(sizeof(WindowsSha) == 92);

// DES PC-1 and PC-2, in the standard most-significant-bit-first numbering.
constexpr unsigned des_pc1[] = {
    57,49,41,33,25,17,9,1,58,50,42,34,26,18,10,2,59,51,43,35,27,19,11,3,60,52,44,36,
    63,55,47,39,31,23,15,7,62,54,46,38,30,22,14,6,61,53,45,37,29,21,13,5,28,20,12,4
};
constexpr unsigned des_pc2[] = {
    14,17,11,24,1,5,3,28,15,6,21,10,23,19,12,4,26,8,16,7,27,20,13,2,
    41,52,31,37,47,55,30,40,51,45,33,48,44,49,39,56,34,53,46,42,50,36,29,32
};
constexpr auto des_layout()
{
    std::array<std::array<unsigned, 48>, 16> source{};
    unsigned rotation = 0;
    for (unsigned round = 0; round < 16; ++round)
    {
        rotation += round == 0 || round == 1 || round == 8 || round == 15 ? 1 : 2;
        for (unsigned i = 0; i < 48; ++i)
        {
            const unsigned bit = des_pc2[i] - 1;
            source[round][i] = des_pc1[(bit / 28) * 28 + (bit + rotation) % 28] - 1;
        }
    }
    return source;
}
constexpr auto des_source_bits = des_layout();

constexpr unsigned des_table_bit(unsigned bit)
{
    // The Xbox stores alternate S-box inputs in two little-endian words.
    const unsigned group = bit / 6, second = group & 1;
    return second * 32 + ((8 * (group / 2) + 2 + 4 * second + bit % 6) % 32);
}

void xbox_des_table(Cpu& cpu)
{
    const auto sp = cpu.r[4], keys = cpu.rd32(sp + 4) ? 3u : 1u;
    auto* output = crypto_buffer(cpu, cpu.rd32(sp + 8), 128 * keys, true);
    std::array<uint8_t, 24> key{};
    std::memcpy(key.data(), crypto_buffer(cpu, cpu.rd32(sp + 12), 8 * keys), 8 * keys);
    for (unsigned k = 0; k < keys; ++k)
        for (unsigned round = 0; round < 16; ++round)
        {
            uint64_t packed = 0;
            for (unsigned i = 0; i < 48; ++i)
            {
                const auto source = des_source_bits[round][i];
                const unsigned bit = key[8 * k + source / 8] >> (7 - source % 8) & 1;
                packed |= uint64_t(bit) << des_table_bit(i);
            }
            std::memcpy(output + 128 * k + 8 * round, &packed, sizeof(packed));
        }
    cpu.eip = cpu.pop32();
    cpu.r[4] += 12;
}

// The XNet key exchange supplies little-endian limbs, including a full-width
// random exponent. Keep the result independent of guest input/output aliasing.
using Limbs = std::vector<uint32_t>;

void add_mod(Limbs& result, const Limbs& addend, const Limbs& modulus, Limbs& reduced)
{
    uint64_t carry = 0, borrow = 0;
    for (size_t i = 0; i < result.size(); ++i)
    {
        const uint64_t sum = uint64_t(result[i]) + addend[i] + carry;
        result[i] = uint32_t(sum);
        carry = sum >> 32;
        const uint64_t difference = uint64_t(result[i]) - modulus[i] - borrow;
        reduced[i] = uint32_t(difference);
        borrow = difference >> 63;
    }
    const uint32_t mask = 0u - uint32_t(carry || !borrow);
    for (size_t i = 0; i < result.size(); ++i)
        result[i] = (reduced[i] & mask) | (result[i] & ~mask);
}

void multiply_mod(Limbs& result, const Limbs& factor, const Limbs& bits, const Limbs& modulus,
                  Limbs& partial, Limbs& reduced)
{
    std::fill(result.begin(), result.end(), 0);
    for (auto word = bits.rbegin(); word != bits.rend(); ++word)
        for (int bit = 31; bit >= 0; --bit)
        {
            add_mod(result, result, modulus, reduced);
            partial = result;
            add_mod(partial, factor, modulus, reduced);
            const uint32_t mask = 0u - ((*word >> bit) & 1u);
            for (size_t i = 0; i < result.size(); ++i)
                result[i] = (partial[i] & mask) | (result[i] & ~mask);
        }
}

void xbox_mod_exp(Cpu& cpu)
{
    const auto sp = cpu.r[4], count = cpu.rd32(sp + 20);
    if (count > UINT32_MAX / 4) throw std::runtime_error("Invalid Xbox modular exponent width");
    const auto bytes = count * 4;
    auto read = [&](uint32_t offset) {
        auto* data = crypto_buffer(cpu, cpu.rd32(sp + offset), bytes);
        Limbs limbs(count);
        if (bytes) std::memcpy(limbs.data(), data, bytes);
        return limbs;
    };
    auto* output = crypto_buffer(cpu, cpu.rd32(sp + 4), bytes, true);
    const auto base = read(8), exponent = read(12), modulus = read(16);
    const bool valid = std::any_of(modulus.begin(), modulus.end(), [](uint32_t v) { return v != 0; });
    if (valid)
    {
        Limbs result(count), square(count), product(count), partial(count), reduced(count), factor(count);
        result[0] = modulus[0] != 1 || std::any_of(modulus.begin() + 1, modulus.end(), [](uint32_t v) { return v != 0; });
        multiply_mod(factor, result, base, modulus, partial, reduced);
        for (auto word = exponent.rbegin(); word != exponent.rend(); ++word)
            for (int bit = 31; bit >= 0; --bit)
            {
                multiply_mod(square, result, result, modulus, partial, reduced);
                multiply_mod(product, square, factor, modulus, partial, reduced);
                const uint32_t mask = 0u - ((*word >> bit) & 1u);
                for (size_t i = 0; i < count; ++i)
                    result[i] = (product[i] & mask) | (square[i] & ~mask);
            }
        std::memcpy(output, result.data(), bytes);
    }
    cpu.r[0] = valid;
    cpu.eip = cpu.pop32();
    cpu.r[4] += 20;
}

void xbox_des_cbc(Cpu& cpu)
{
    const auto sp = cpu.r[4], keys = cpu.rd32(sp + 4) ? 3u : 1u, size = cpu.rd32(sp + 8);
    const auto operation = cpu.rd32(sp + 24);
    if ((size & 7) || operation > 1) throw std::runtime_error("Unsupported Xbox DES CBC operation or block length");
    auto* output = crypto_buffer(cpu, cpu.rd32(sp + 12), size, true);
    auto* input = crypto_buffer(cpu, cpu.rd32(sp + 16), size);
    const auto* table = crypto_buffer(cpu, cpu.rd32(sp + 20), keys * 128);
    auto* feedback = crypto_buffer(cpu, cpu.rd32(sp + 28), 8, true);
    // CNG accepts key bytes. Recover their 56 effective bits from the guest
    // schedule, so copied key tables work without host pointers or handles.
    std::array<uint8_t, 24> key{};
    for (unsigned k = 0; k < keys; ++k)
    {
        for (unsigned round = 0; round < 2; ++round)
            for (unsigned i = 0; i < 48; ++i)
            {
                const auto pos = des_table_bit(i), source = des_source_bits[round][i];
                const auto bit = table[128 * k + 8 * round + pos / 8] >> (pos % 8) & 1;
                key[k * 8 + source / 8] |= uint8_t(bit << (7 - source % 8));
            }
        for (unsigned i = 8 * k; i < 8 * k + 8; ++i) key[i] |= parity(key[i]);
    }
    if (size)
    {
        BCRYPT_KEY_HANDLE handle = nullptr;
        const auto algorithm = keys == 3 ? BCRYPT_3DES_CBC_ALG_HANDLE : BCRYPT_DES_CBC_ALG_HANDLE;
        if (BCryptGenerateSymmetricKey(algorithm, &handle, nullptr, 0, key.data(), keys * 8, 0) < 0)
            throw std::runtime_error("Cannot initialize Xbox DES CBC");
        ULONG written = 0;
        uint8_t iv[8], last_input[8];
        std::memcpy(iv, feedback, 8);
        std::memcpy(last_input, input + size - 8, 8);
        const auto crypt = operation ? BCryptEncrypt : BCryptDecrypt;
        const auto status = crypt(handle, input, size, nullptr, iv, 8, output, size, &written, 0);
        BCryptDestroyKey(handle);
        if (status < 0 || written != size) throw std::runtime_error("Xbox DES CBC transform failed");
        std::memcpy(feedback, operation ? output + size - 8 : last_input, 8);
    }
    cpu.eip = cpu.pop32();
    cpu.r[4] += 28;
}

void xbox_sha(Cpu& cpu, uint32_t ordinal)
{
    using Init = void (WINAPI*)(WindowsSha*);
    using Update = void (WINAPI*)(WindowsSha*, const uint8_t*, uint32_t);
    using Final = void (WINAPI*)(WindowsSha*, uint8_t*);
    static auto module = GetModuleHandleW(L"ntdll.dll");
    static auto init = reinterpret_cast<Init>(GetProcAddress(module, "A_SHAInit"));
    static auto update = reinterpret_cast<Update>(GetProcAddress(module, "A_SHAUpdate"));
    static auto final = reinterpret_cast<Final>(GetProcAddress(module, "A_SHAFinal"));
    if (!init || !update || !final) throw std::runtime_error("Windows SHA-1 unavailable");
    const auto sp = cpu.r[4], ctx = cpu.rd32(sp + 4) + 24;
    WindowsSha sha{};
    if (ordinal == 335) init(&sha);
    else
    {
        std::memcpy(sha.state, cpu.host(ctx), sizeof(sha.state));
        const auto bytes = cpu.rd64(ctx + 20) >> 3;
        sha.high = uint32_t(bytes >> 32);
        sha.low = uint32_t(bytes);
        std::memcpy(sha.block, cpu.host(ctx + 28), sizeof(sha.block));
    }
    std::array<uint8_t, 20> digest{};
    if (ordinal == 336)
        update(&sha, cpu.host(cpu.rd32(sp + 8)), cpu.rd32(sp + 12));
    if (ordinal == 337) final(&sha, digest.data());
    std::memcpy(cpu.host(ctx), sha.state, sizeof(sha.state));
    cpu.wr64(ctx + 20, ((uint64_t(sha.high) << 32) | sha.low) << 3);
    std::memcpy(cpu.host(ctx + 28), sha.block, sizeof(sha.block));
    if (ordinal == 337) std::memcpy(cpu.host(cpu.rd32(sp + 8)), digest.data(), digest.size());
    cpu.eip = cpu.pop32();
    cpu.r[4] += ordinal == 335 ? 4 : ordinal == 336 ? 12 : 8;
}

void xbox_rc4(Cpu& cpu, bool initialize)
{
    const auto sp = cpu.r[4], count = cpu.rd32(sp + 8);
    auto* state = cpu.host(cpu.rd32(sp + 4));
    auto* bytes = cpu.host(cpu.rd32(sp + 12));
    if (initialize)
    {
        if (!count) throw std::runtime_error("Empty Xbox RC4 key");
        for (unsigned i = 0; i < 256; ++i) state[i] = uint8_t(i);
        uint8_t j = 0;
        for (unsigned i = 0; i < 256; ++i)
        {
            j = uint8_t(j + state[i] + bytes[i % count]);
            std::swap(state[i], state[j]);
        }
        state[256] = state[257] = 0;
    }
    else
    {
        uint8_t x = state[256], y = state[257];
        for (uint32_t i = 0; i < count; ++i)
        {
            ++x;
            y += state[x];
            std::swap(state[x], state[y]);
            bytes[i] ^= state[uint8_t(state[x] + state[y])];
        }
        state[256] = x;
        state[257] = y;
    }
    cpu.eip = cpu.pop32();
    cpu.r[4] += 12;
}
}

bool xbox_crypto_import(Cpu& cpu, uint32_t ordinal)
{
    switch (ordinal)
    {
    case 335: case 336: case 337: xbox_sha(cpu, ordinal); break;
    case 338: case 339: xbox_rc4(cpu, ordinal == 338); break;
    case 340: xbox_hmac(cpu); break;
    case 345: xbox_mod_exp(cpu); break;
    case 347: xbox_des_table(cpu); break;
    case 349: xbox_des_cbc(cpu); break;
    case 346: // XcDESKeyParity sets odd parity in the low bit of each key byte.
    {
        const auto address = cpu.rd32(cpu.r[4] + 4), count = cpu.rd32(cpu.r[4] + 8);
        for (uint32_t i = 0; i < count; ++i)
        {
            const auto data = uint8_t(cpu.rd8(address + i) & 0xfe);
            cpu.wr8(address + i, data | parity(data));
        }
        cpu.eip = cpu.pop32();
        cpu.r[4] += 8;
        break;
    }
    default: return false;
    }
    return true;
}
