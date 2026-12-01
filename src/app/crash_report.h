#pragma once

#include <string>

namespace sgt::host
{

inline constexpr const wchar_t* k_issues_url =
    L"https://github.com/PanosK92/sega_gt_online_recompilation/issues";
inline constexpr const wchar_t* k_new_issue_url =
    L"https://github.com/PanosK92/sega_gt_online_recompilation/issues/new";

void install_crash_report();
void set_crash_dialog_enabled(bool enabled);
bool is_crash_dialog_enabled();
void write_crash_report(const std::string& text);
std::string last_throw_stack();

// Record only non-sensitive milestones, never credentials or whole command lines.
void crash_context(const char* message);

} // namespace sgt::host
