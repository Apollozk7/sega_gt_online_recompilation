#include "app/package_paths.h"
#include "recompilation_launcher.h"
#include <stdexcept>

namespace sgt::host
{
namespace fs = std::filesystem;

const fs::path& cache_directory()
{
    static const auto path = recompilation_launcher::package() / L"cache";
    return path;
}

const char* cache_utf8()
{
    static const std::string path = recompilation_launcher::utf8(cache_directory().wstring()) + "/";
    return path.c_str();
}

void check_cache_tree(const fs::path& root)
{
    auto check = [](const fs::path& path)
    {
        const auto attributes = GetFileAttributesW(path.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
            throw std::runtime_error("Redirected cache entry: " + recompilation_launcher::utf8(path.wstring()));
    };
    check(root);
    if (fs::is_directory(root))
        for (const auto& entry : fs::recursive_directory_iterator(root))
            check(entry.path());
}

void migrate_package()
{
    const auto root = recompilation_launcher::package();
    const auto cache = cache_directory();
    check_cache_tree(cache);
    for (const auto* name : {L"assets", L"licenses", L"models", L"runtime", L"shaders", L"tools",
                             L"userdata", L"saves", L"settings.ini", L"controls.txt", L"crash.txt",
                             L"SDL3.dll", L"nvngx_dlss.dll", L"libxess.dll", L"onnxruntime.dll",
                             L"amd_fidelityfx_upscaler_dx12.dll", L"amd_fidelityfx_dx12.dll",
                             L"amd_fidelityfx_vk.dll"})
    {
        const auto source = root / name;
        if (!fs::exists(source))
            continue;
        check_cache_tree(source);
        const auto target = cache / name;
        if (fs::exists(target))
            throw std::runtime_error("Both legacy and cached copies exist: " + recompilation_launcher::utf8(source.wstring()));
        fs::create_directories(cache);
        fs::rename(source, target);
    }
}
}
