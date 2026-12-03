#include "xbox/crypto.h"
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#else
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <unistd.h>
#endif
#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace
{
// Windows A_SHA keeps the partial block first and counts bytes high word
// first. The guest context can be copied by the title between updates.
struct WindowsSha
{
    uint8_t block[64];
    uint32_t state[5], high, low;
};
static_assert(sizeof(WindowsSha) == 92);

#ifndef _WIN32
uint32_t rotl32(uint32_t x, unsigned n)
{
    return (x << n) | (x >> (32 - n));
}

void sha1_init(WindowsSha& sha)
{
    std::memset(sha.block, 0, sizeof(sha.block));
    sha.state[0] = 0x67452301u;
    sha.state[1] = 0xefcdab89u;
    sha.state[2] = 0x98badcfeu;
    sha.state[3] = 0x10325476u;
    sha.state[4] = 0xc3d2e1f0u;
    sha.high = 0;
    sha.low = 0;
}

void sha1_transform(uint32_t state[5], const uint8_t blk[64])
{
    uint32_t w[80];
    for (int i = 0; i < 16; ++i)
        w[i] = (uint32_t(blk[i * 4]) << 24) | (uint32_t(blk[i * 4 + 1]) << 16) |
               (uint32_t(blk[i * 4 + 2]) << 8) | uint32_t(blk[i * 4 + 3]);
    for (int i = 16; i < 80; ++i)
        w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
    for (int i = 0; i < 80; ++i)
    {
        uint32_t f = 0, k = 0;
        if (i < 20)
        {
            f = (b & c) | ((~b) & d);
            k = 0x5a827999u;
        }
        else if (i < 40)
        {
            f = b ^ c ^ d;
            k = 0x6ed9eba1u;
        }
        else if (i < 60)
        {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8f1bbcdcu;
        }
        else
        {
            f = b ^ c ^ d;
            k = 0xca62c1d6u;
        }
        const uint32_t temp = rotl32(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = rotl32(b, 30);
        b = a;
        a = temp;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
}

void sha1_update(WindowsSha& sha, const uint8_t* data, uint32_t len)
{
    uint64_t total = (uint64_t(sha.high) << 32) | sha.low;
    size_t idx = size_t(total & 63u);
    total += len;
    sha.high = uint32_t(total >> 32);
    sha.low = uint32_t(total);
    size_t pos = 0;
    if (idx > 0)
    {
        const size_t take = std::min<size_t>(64 - idx, len);
        std::memcpy(sha.block + idx, data, take);
        idx += take;
        pos += take;
        if (idx == 64)
        {
            sha1_transform(sha.state, sha.block);
            idx = 0;
        }
    }
    while (pos + 64 <= len)
    {
        sha1_transform(sha.state, data + pos);
        pos += 64;
    }
    if (pos < len)
        std::memcpy(sha.block, data + pos, len - pos);
}

void sha1_final(WindowsSha& sha, uint8_t out[20])
{
    const uint64_t total = (uint64_t(sha.high) << 32) | sha.low;
    const uint64_t bits = total << 3;
    uint8_t pad = 0x80;
    sha1_update(sha, &pad, 1);
    uint8_t zero = 0;
    while ((((uint64_t(sha.high) << 32) | sha.low) & 63u) != 56u)
        sha1_update(sha, &zero, 1);
    uint8_t len_be[8];
    for (int i = 0; i < 8; ++i)
        len_be[i] = uint8_t(bits >> (56 - i * 8));
    sha1_update(sha, len_be, 8);
    for (int i = 0; i < 5; ++i)
    {
        out[i * 4 + 0] = uint8_t(sha.state[i] >> 24);
        out[i * 4 + 1] = uint8_t(sha.state[i] >> 16);
        out[i * 4 + 2] = uint8_t(sha.state[i] >> 8);
        out[i * 4 + 3] = uint8_t(sha.state[i]);
    }
}

// Standard FIPS 46-3 DES block cipher for Linux (used by Xbox XNet DES/3DES CBC).
constexpr uint8_t des_ip[64] = {
    58,50,42,34,26,18,10,2,60,52,44,36,28,20,12,4,
    62,54,46,38,30,22,14,6,64,56,48,40,32,24,16,8,
    57,49,41,33,25,17,9,1,59,51,43,35,27,19,11,3,
    61,53,45,37,29,21,13,5,63,55,47,39,31,23,15,7};
constexpr uint8_t des_fp[64] = {
    40,8,48,16,56,24,64,32,39,7,47,15,55,23,63,31,
    38,6,46,14,54,22,62,30,37,5,45,13,53,21,61,29,
    36,4,44,12,52,20,60,28,35,3,43,11,51,19,59,27,
    34,2,42,10,50,18,58,26,33,1,41,9,49,17,57,25};
constexpr uint8_t des_e[48] = {
    32,1,2,3,4,5,4,5,6,7,8,9,8,9,10,11,
    12,13,12,13,14,15,16,17,16,17,18,19,20,21,20,21,
    22,23,24,25,24,25,26,27,28,29,28,29,30,31,32,1};
constexpr uint8_t des_p[32] = {
    16,7,20,21,29,12,28,17,1,15,23,26,5,18,31,10,
    2,8,24,14,32,27,3,9,19,13,30,6,22,11,4,25};
constexpr uint8_t des_sbox[8][64] = {
    {14,4,13,1,2,15,11,8,3,10,6,12,5,9,0,7, 0,15,7,4,14,2,13,1,10,6,12,11,9,5,3,8,
     4,1,14,8,13,6,2,11,15,12,9,7,3,10,5,0, 15,12,8,2,4,9,1,7,5,11,3,14,10,0,6,13},
    {15,1,8,14,6,11,3,4,9,7,2,13,12,0,5,10, 3,13,4,7,15,2,8,14,12,0,1,10,6,9,11,5,
     0,14,7,11,10,4,13,1,5,8,12,6,9,3,2,15, 13,8,10,1,3,15,4,2,11,6,7,12,0,5,14,9},
    {10,0,9,14,6,3,15,5,1,13,12,7,11,4,2,8, 13,7,0,9,3,4,6,10,2,8,5,14,12,11,15,1,
     13,6,4,9,8,15,3,0,11,1,2,12,5,10,14,7, 1,10,13,0,6,9,8,7,4,15,14,3,11,5,2,12},
    {7,13,14,3,0,6,9,10,1,2,8,5,11,12,4,15, 13,8,11,5,6,15,0,3,4,7,2,12,1,10,14,9,
     10,6,9,0,12,11,7,13,15,1,3,14,5,2,8,4, 3,15,0,6,10,1,13,8,9,4,5,11,12,7,2,14},
    {2,12,4,1,7,10,11,6,8,5,3,15,13,0,14,9, 14,11,2,12,4,7,13,1,5,0,15,10,3,9,8,6,
     4,2,1,11,10,13,7,8,15,9,12,5,6,3,0,14, 11,8,12,7,1,14,2,13,6,15,0,9,10,4,5,3},
    {12,1,10,15,9,2,6,8,0,13,3,4,14,7,5,11, 10,15,4,2,7,12,9,5,6,1,13,14,0,11,3,8,
     9,14,15,5,2,8,12,3,7,0,4,10,1,13,11,6, 4,3,2,12,9,5,15,10,11,14,1,7,6,0,8,13},
    {4,11,2,14,15,0,8,13,3,12,9,7,5,10,6,1, 13,0,11,7,4,9,1,10,14,3,5,12,2,15,8,6,
     1,4,11,13,12,3,7,14,10,15,6,8,0,5,9,2, 6,11,13,8,1,4,10,7,9,5,0,15,14,2,3,12},
    {13,2,8,4,6,15,11,1,10,9,3,14,5,0,12,7, 1,15,13,8,10,3,7,4,12,5,6,11,0,14,9,2,
     7,11,4,1,9,12,14,2,0,6,10,13,15,3,5,8, 2,1,14,7,4,10,8,13,15,12,9,0,3,5,6,11}};

uint64_t des_permute(uint64_t in, const uint8_t* tbl, int out_bits, int in_bits)
{
    uint64_t out = 0;
    for (int i = 0; i < out_bits; ++i)
    {
        const uint64_t bit = (in >> (in_bits - tbl[i])) & 1ull;
        out = (out << 1) | bit;
    }
    return out;
}

uint64_t des_block_raw(uint64_t block, const std::array<uint64_t, 16>& subkeys, bool decrypt)
{
    const uint64_t ip = des_permute(block, des_ip, 64, 64);
    uint32_t l = uint32_t(ip >> 32);
    uint32_t r = uint32_t(ip);
    for (int round = 0; round < 16; ++round)
    {
        const uint64_t k = subkeys[decrypt ? (15 - round) : round];
        const uint64_t expanded = des_permute(r, des_e, 48, 32) ^ k;
        uint32_t s_out = 0;
        for (int s = 0; s < 8; ++s)
        {
            const unsigned chunk = unsigned((expanded >> (42 - s * 6)) & 0x3fu);
            const unsigned row = ((chunk & 0x20u) >> 4) | (chunk & 1u);
            const unsigned col = (chunk >> 1) & 0xfu;
            s_out = (s_out << 4) | des_sbox[s][row * 16 + col];
        }
        const uint32_t f = uint32_t(des_permute(s_out, des_p, 32, 32));
        const uint32_t next_r = l ^ f;
        l = r;
        r = next_r;
    }
    const uint64_t pre = (uint64_t(r) << 32) | l;
    return des_permute(pre, des_fp, 64, 64);
}
#endif
} // namespace

void xbox_hmac_sha1(const uint8_t* key, size_t key_len, const uint8_t* first, size_t first_len,
                    const uint8_t* second, size_t second_len, uint8_t out[20])
{
#ifdef _WIN32
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptCreateHash(BCRYPT_HMAC_SHA1_ALG_HANDLE, &hash, nullptr, 0,
                         const_cast<PUCHAR>(key), ULONG(key_len), 0) < 0)
        throw std::runtime_error("Cannot initialize Xbox HMAC-SHA1");
    NTSTATUS status = 0;
    if (first_len) status = BCryptHashData(hash, const_cast<PUCHAR>(first), ULONG(first_len), 0);
    if (status >= 0 && second_len) status = BCryptHashData(hash, const_cast<PUCHAR>(second), ULONG(second_len), 0);
    if (status >= 0)
        status = BCryptFinishHash(hash, out, 20, 0);
    BCryptDestroyHash(hash);
    if (status < 0) throw std::runtime_error("Cannot finish Xbox HMAC-SHA1");
#else
    uint8_t kblock[64]{};
    if (key_len > 64)
    {
        WindowsSha ks{};
        sha1_init(ks);
        sha1_update(ks, key, uint32_t(key_len));
        sha1_final(ks, kblock);
    }
    else if (key_len > 0)
    {
        std::memcpy(kblock, key, key_len);
    }
    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; ++i)
    {
        ipad[i] = kblock[i] ^ 0x36u;
        opad[i] = kblock[i] ^ 0x5cu;
    }
    WindowsSha inner{};
    sha1_init(inner);
    sha1_update(inner, ipad, 64);
    if (first_len) sha1_update(inner, first, uint32_t(first_len));
    if (second_len) sha1_update(inner, second, uint32_t(second_len));
    uint8_t inner_digest[20];
    sha1_final(inner, inner_digest);

    WindowsSha outer{};
    sha1_init(outer);
    sha1_update(outer, opad, 64);
    sha1_update(outer, inner_digest, 20);
    sha1_final(outer, out);
#endif
}

void load_xbox_disk_key(const std::filesystem::path& directory, uint8_t* key)
{
    std::filesystem::create_directories(directory);
    const auto path = directory / "hdd-key.bin";
    if (!std::filesystem::exists(path))
    {
#ifdef _WIN32
        if (BCryptGenRandom(nullptr, key, 16, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
            throw std::runtime_error("Cannot generate virtual Xbox HDD key");
#else
        size_t got = 0;
        while (got < 16)
        {
            const ssize_t n = getrandom(key + got, 16 - got, 0);
            if (n < 0)
            {
                if (errno == EINTR) continue;
                throw std::runtime_error("Cannot generate virtual Xbox HDD key");
            }
            got += size_t(n);
        }
#endif
        const auto stage = directory / "hdd-key.writing";
        // The package session mutex serializes disk users. Only publish a
        // complete key; an interrupted first boot can recreate the stage.
        std::ofstream out(stage, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(key), 16);
        out.close();
#ifdef _WIN32
        const bool published = out && MoveFileExW(stage.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH);
#else
        bool published = false;
        if (out)
        {
            const int fd = open(stage.c_str(), O_RDONLY);
            if (fd >= 0)
            {
                fsync(fd);
                close(fd);
            }
            published = (std::rename(stage.c_str(), path.c_str()) == 0);
        }
#endif
        if (!published)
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
    if (end > (uint64_t{1} << 32))
    {
        std::ostringstream message;
        message << "Xbox cryptography buffer at 0x" << std::hex << address << " is unmapped, caller 0x"
                << cpu.rd32(cpu.r[4]);
        throw std::runtime_error(message.str());
    }
#ifdef _WIN32
    uint64_t offset = address;
    while (offset < end)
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
#else
    (void)output;
#endif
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
    xbox_hmac_sha1(key, key_size, first, cpu.rd32(sp + 16), second, cpu.rd32(sp + 24), digest);
    cpu.eip = cpu.pop32();
    cpu.r[4] += 28;
}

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
    // Recover the 56 effective bits per key from the guest schedule, so copied
    // key tables work without host pointers or handles.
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
#ifdef _WIN32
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
#else
        std::array<std::array<uint64_t, 16>, 3> subkeys{};
        for (unsigned k = 0; k < keys; ++k)
        {
            for (unsigned round = 0; round < 16; ++round)
            {
                uint64_t sk = 0;
                for (unsigned i = 0; i < 48; ++i)
                {
                    const auto source = des_source_bits[round][i];
                    const uint64_t bit = (key[8 * k + source / 8] >> (7 - source % 8)) & 1u;
                    sk = (sk << 1) | bit;
                }
                subkeys[k][round] = sk;
            }
        }
        auto load_be64 = [](const uint8_t* p)
        {
            uint64_t v = 0;
            for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];
            return v;
        };
        auto store_be64 = [](uint8_t* p, uint64_t v)
        {
            for (int i = 7; i >= 0; --i) { p[i] = uint8_t(v); v >>= 8; }
        };
        uint64_t iv = load_be64(feedback);
        for (uint32_t off = 0; off < size; off += 8)
        {
            const uint64_t in_blk = load_be64(input + off);
            uint64_t out_blk = 0;
            if (operation == 1) // encrypt
            {
                uint64_t x = in_blk ^ iv;
                if (keys == 3)
                {
                    x = des_block_raw(x, subkeys[0], false);
                    x = des_block_raw(x, subkeys[1], true);
                    x = des_block_raw(x, subkeys[2], false);
                }
                else
                {
                    x = des_block_raw(x, subkeys[0], false);
                }
                out_blk = x;
                iv = out_blk;
            }
            else // decrypt
            {
                uint64_t x = in_blk;
                if (keys == 3)
                {
                    x = des_block_raw(x, subkeys[2], true);
                    x = des_block_raw(x, subkeys[1], false);
                    x = des_block_raw(x, subkeys[0], true);
                }
                else
                {
                    x = des_block_raw(x, subkeys[0], true);
                }
                out_blk = x ^ iv;
                iv = in_blk;
            }
            store_be64(output + off, out_blk);
        }
        store_be64(feedback, iv);
#endif
    }
    cpu.eip = cpu.pop32();
    cpu.r[4] += 28;
}

void xbox_sha(Cpu& cpu, uint32_t ordinal)
{
    const auto sp = cpu.r[4], ctx = cpu.rd32(sp + 4) + 24;
    WindowsSha sha{};
#ifdef _WIN32
    using Init = void (WINAPI*)(WindowsSha*);
    using Update = void (WINAPI*)(WindowsSha*, const uint8_t*, uint32_t);
    using Final = void (WINAPI*)(WindowsSha*, uint8_t*);
    static auto module = GetModuleHandleW(L"ntdll.dll");
    static auto init = reinterpret_cast<Init>(GetProcAddress(module, "A_SHAInit"));
    static auto update = reinterpret_cast<Update>(GetProcAddress(module, "A_SHAUpdate"));
    static auto final = reinterpret_cast<Final>(GetProcAddress(module, "A_SHAFinal"));
    if (!init || !update || !final) throw std::runtime_error("Windows SHA-1 unavailable");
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
#else
    if (ordinal == 335) sha1_init(sha);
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
        sha1_update(sha, cpu.host(cpu.rd32(sp + 8)), cpu.rd32(sp + 12));
    if (ordinal == 337) sha1_final(sha, digest.data());
#endif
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
