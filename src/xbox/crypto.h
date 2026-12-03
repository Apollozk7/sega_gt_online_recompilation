#pragma once
#include "cpu.h"
#include <cstddef>
#include <cstdint>
#include <filesystem>

void load_xbox_disk_key(const std::filesystem::path& directory, uint8_t* key);
bool xbox_crypto_import(Cpu& cpu, uint32_t ordinal);
void xbox_hmac_sha1(const uint8_t* key, size_t key_len, const uint8_t* first, size_t first_len,
                    const uint8_t* second, size_t second_len, uint8_t out[20]);
