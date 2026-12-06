#pragma once
#include <atomic>
#include <iosfwd>
#include <string>
#include <cstdint>
#include <filesystem>
#include <vector>

void reset_xbox_clock();
void pause_xbox_clock();
void resume_xbox_clock();
uint64_t xbox_elapsed_ns();
int64_t xbox_uptime_100ns();
int64_t xbox_deadline_100ns(int64_t interval);
std::string sha256(const std::vector<uint8_t>& data);
enum class XboxEntry { startup, champion_final_check };
enum class RaceCheat { inactive, ready, finish, win };
class XboxGraphics;
class XboxInput;
void run_xbox(const std::filesystem::path& iso, std::ostream& log, const std::atomic_bool& quit,
              XboxEntry entry, bool widescreen, XboxGraphics* graphics = nullptr, XboxInput* input = nullptr,
              bool skip_intro = false, const std::atomic_int* race_difficulty = nullptr,
              const std::atomic_int* race_extra_laps = nullptr, std::atomic<RaceCheat>* race_cheat = nullptr,
              const std::string& system_link_peer = {}, unsigned console_language = 1);
