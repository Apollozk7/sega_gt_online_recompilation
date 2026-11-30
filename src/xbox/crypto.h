#pragma once
#include "cpu.h"
#include <filesystem>

void load_xbox_disk_key(const std::filesystem::path& directory, uint8_t* key);
bool xbox_crypto_import(Cpu& cpu, uint32_t ordinal);
