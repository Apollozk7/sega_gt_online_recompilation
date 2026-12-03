#include "xbox/files.h"
#include "app/package_paths.h"
#include <algorithm>
#include <cstring>
#include <cwctype>
#include <format>
#include <fstream>
#ifndef _WIN32
#include <cerrno>
#include <ctime>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
namespace host = sgt::host;

namespace
{
fs::path backup_root(const fs::path& slot)
{
    return host::cache_directory() / "userdata" / "career-backups" / slot.filename();
}

std::vector<fs::path> generations(const fs::path& root)
{
    std::vector<fs::path> result;
    if (!fs::is_directory(root)) return result;
    for (const auto& entry : fs::directory_iterator(root))
    {
        const auto name = entry.path().filename().wstring();
        if (entry.is_directory() && name.size() == 16 && name.find_first_not_of(L"0123456789abcdef") == name.npos)
            result.push_back(entry.path());
    }
    std::sort(result.begin(), result.end(), std::greater<>());
    return result;
}

size_t payload_size(const std::wstring& name)
{
    if (name == L"gdata0.dat") return host::xbox_career_payload_size;
    if (name == L"idata0.dat") return 24;
    if (name == L"tdata0.dat") return 32;
    if (name == L"adata0.dat") return 142;
    if (name.size() == 10 && name.starts_with(L"pht0") && name[4] >= L'0' && name[4] <= L'1' &&
        name[5] >= L'0' && name[5] <= L'9' && name.ends_with(L".dat")) return 0x20000;
    return 0;
}
}

void XboxFiles::set_backup_keys(const uint8_t* title, const uint8_t* disk)
{
    std::copy_n(title, 16, backup_keys.title.begin());
    std::copy_n(disk, 16, backup_keys.hard_drive.begin());
}

std::string XboxFiles::storage_screen(Cpu& c, bool enabled, bool pressed)
{
    const auto selector = c.r[1], phase = c.rd32(selector + 0x18);
    backup_enabled = enabled;
    if (last_storage_phase != phase && (phase < 66 || phase > 76)) protected_slot.clear();
    last_storage_phase = phase;
    std::string hint;
    if (!enabled || phase < 35 || phase > 42 || c.rd32(selector + 0x38) || !c.rd32(selector + 0x3c))
    {
        backup_view = 0;
        browsed_slot.clear();
        backup_choices.clear();
    }
    else if (phase == 35 && c.rd32(selector + 0x78) < c.rd32(selector + 0x80))
    {
        // 0xa43c0 saves the physical index for each card. 0xa0850 resolves
        // that index to its original Xbox directory, including a trailing slash.
        const auto index = c.rd16(selector + 0xc8 + 2 * c.rd32(selector + 0x78));
        const auto entry = c.rd32(selector + 0x308c + 0x48 + 4 * index);
        if (entry)
        {
            const char* path = reinterpret_cast<const char*>(c.host(entry + 0x100));
            fs::path slot(std::string(path, strnlen(path, 260)));
            if (!slot.has_filename()) slot = slot.parent_path();
            if (slot.filename() != browsed_slot)
            {
                browsed_slot = slot.filename();
                backup_choices = generations(backup_root(browsed_slot));
                backup_view = 0;
            }
            if (pressed && !backup_button_down)
                backup_view = (backup_view + 1) % (1 + static_cast<unsigned>(backup_choices.size()));
            if (!backup_choices.empty())
                hint = (backup_view ? "Backup " + std::to_string(backup_view) + " of " +
                    std::to_string(backup_choices.size()) : "Current save") + "   I / Y / Triangle: change";
        }
    }
    backup_button_down = pressed;
    return hint;
}

void XboxFiles::protect_career(const fs::path& slot)
{
    if (slot == protected_slot) return;
    protected_slot = slot;
    if (!fs::is_regular_file(slot / "gdata0.dat")) return;
    const auto root = backup_root(slot);
    host::check_cache_tree(slot);
    host::check_cache_tree(root);
    fs::create_directories(root);
    // Serialize publishers if two instances share the same portable cache.
#ifdef _WIN32
    // Windows releases the lock and removes the lock file on process exit.
    const auto lock = CreateFileW((root / L"snapshot.lock").c_str(), GENERIC_WRITE | DELETE,
        0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (lock == INVALID_HANDLE_VALUE)
    {
        if (GetLastError() == ERROR_SHARING_VIOLATION) return;
        throw std::runtime_error("Cannot lock the career backup directory");
    }
    File locked(lock, CloseHandle);
#else
    const int lock_fd = open((root / "snapshot.lock").c_str(), O_RDWR | O_CREAT, 0644);
    if (lock_fd < 0)
        throw std::runtime_error("Cannot lock the career backup directory");
    struct FdGuard { int fd; ~FdGuard() { if (fd >= 0) ::close(fd); } } locked{lock_fd};
    if (flock(lock_fd, LOCK_EX | LOCK_NB) != 0)
    {
        if (errno == EWOULDBLOCK) return;
        throw std::runtime_error("Cannot lock the career backup directory");
    }
#endif
    const auto previous = generations(root);
    // Publish the complete generation with one same-volume rename. A failed
    // or interrupted copy never enters the list offered in Load Game.
    const auto pending = root / "pending";
    fs::remove_all(pending);
    fs::create_directory(pending);
    struct Cleanup { fs::path path; ~Cleanup() { std::error_code ec; fs::remove_all(path, ec); } } cleanup{pending};
    auto copy_record = [&](const std::wstring& name)
    {
        std::vector<uint8_t> payload;
        std::string error;
        const auto mode = name == L"gdata0.dat" ? host::XboxSignatureMode::console_bound : host::XboxSignatureMode::roamable;
        if (!fs::is_regular_file(slot / name)) return false;
        fs::copy_file(slot / name, pending / name);
        return host::load_xbox_save(pending / name, payload_size(name), backup_keys, mode,
                                   host::XboxSaveLength::entire_file, payload, error);
    };
    for (auto name : {L"gdata0.dat", L"idata0.dat", L"tdata0.dat", L"adata0.dat"})
        if (!copy_record(name)) return;
    for (unsigned i = 0; i < 20; ++i)
        if (!copy_record(std::format(L"pht{:03}.dat", i))) return;
#ifdef _WIN32
    FILETIME time;
    GetSystemTimeAsFileTime(&time);
    const uint64_t stamp = (uint64_t(time.dwHighDateTime) << 32) | time.dwLowDateTime;
#else
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    const uint64_t stamp = 116444736000000000ull + uint64_t(ts.tv_sec) * 10000000ull + uint64_t(ts.tv_nsec) / 100ull;
#endif
    const auto id = previous.empty() ? stamp : (std::max)(stamp, uint64_t(std::stoull(previous.front().filename().wstring(), nullptr, 16) + 1));
    fs::rename(pending, root / std::format("{:016x}", id));
    for (size_t i = 2; i < previous.size(); ++i) fs::remove_all(previous[i]);
}

uint32_t XboxFiles::career_path(std::wstring& native, uint32_t access, fs::path& temporary)
{
#ifdef _WIN32
    if (!native.starts_with(L"\\??\\")) return 0;
    const fs::path path(native.substr(4));
#else
    const fs::path path(native);
#endif
    auto name = path.filename().wstring();
    std::transform(name.begin(), name.end(), name.begin(), [](wchar_t c) { return wchar_t(std::towlower(c)); });
    if (!payload_size(name)) return 0;
    const auto slot = path.parent_path();
    const auto title = host::cache_directory() / "userdata" / "xbox" / "partition1" / "UDATA" / "53450021";
    auto ieq = [](const std::wstring& a, const std::wstring& b)
    {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i)
            if (std::towlower(a[i]) != std::towlower(b[i])) return false;
        return true;
    };
    if (!ieq(slot.parent_path().wstring(), title.wstring())) return 0;
    constexpr uint32_t k_write_mask = 0x40000000u | 0x00000002u | 0x00000004u; // GENERIC_WRITE | FILE_WRITE_DATA | FILE_APPEND_DATA
    if (access & k_write_mask)
    {
        if (backup_enabled) protect_career(slot);
    }
    else if (backup_view && ieq(slot.filename().wstring(), browsed_slot.wstring()))
    {
        const auto& revisions = backup_choices;
        if (backup_view > revisions.size()) return 0xc0000034;
        auto source = revisions[backup_view - 1] / name;
        if (name == L"gdata0.dat")
        {
            // An ordinary overwrite advances the signed system generation.
            // Authenticate both sides before adapting the selected recovery copy
            // to the current profile. The original loader still verifies it.
            std::vector<uint8_t> career, system, timestamp;
            std::string error;
            const auto bound = host::XboxSignatureMode::console_bound;
            const auto whole = host::XboxSaveLength::entire_file;
            const auto system_path = title.parent_path().parent_path() / "TDATA" / "53450021" / "sgt2002x.dat";
            if (!host::load_xbox_save(source, host::xbox_career_payload_size, backup_keys, bound, whole, career, error) ||
                !host::load_xbox_save(system_path, host::xbox_system_payload_size, backup_keys, bound,
                                      host::XboxSaveLength::payload, system, error) ||
                !host::load_xbox_save(source.parent_path() / "tdata0.dat", 32, backup_keys,
                                      host::XboxSignatureMode::roamable, whole, timestamp, error)) return 0xc000003e;
            std::array<uint8_t, 16> profile;
            uint16_t generation;
            if (!host::xbox_career_profile(career, system, profile, generation) ||
                std::strncmp(reinterpret_cast<const char*>(profile.data()),
                             reinterpret_cast<const char*>(timestamp.data() + 12), 16)) return 0xc000003e;
            if (!host::xbox_career_generation_matches(career, system))
            {
                career[0x3b860] = uint8_t(generation);
                career[0x3b861] = uint8_t(generation >> 8);
#ifdef _WIN32
                wchar_t temp_path[MAX_PATH];
                if (!GetTempFileNameW(source.parent_path().c_str(), L"sgt", 0, temp_path)) return 0xc0000185;
                temporary = temp_path;
                try { host::save_xbox_save(temporary, career, backup_keys, bound); }
                catch (...) { DeleteFileW(temp_path); throw; }
#else
                std::string tmpl = (source.parent_path() / "sgtXXXXXX").string();
                std::vector<char> buf(tmpl.begin(), tmpl.end());
                buf.push_back('\0');
                const int fd = mkstemp(buf.data());
                if (fd < 0) return 0xc0000185;
                close(fd);
                temporary = std::string(buf.data());
                try { host::save_xbox_save(temporary, career, backup_keys, bound); }
                catch (...) { std::error_code ec; fs::remove(temporary, ec); throw; }
#endif
                source = temporary;
            }
        }
#ifdef _WIN32
        native = L"\\??\\" + source.wstring();
#else
        native = source.wstring();
#endif
    }
    return 0;
}
