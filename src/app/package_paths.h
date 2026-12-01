#pragma once
#include <filesystem>
#include <string>

namespace sgt::host
{
const std::filesystem::path& cache_directory();
const char* cache_utf8();
bool is_redirected_entry(const std::filesystem::path& path);
void check_cache_tree(const std::filesystem::path& root);
void migrate_package();
}
