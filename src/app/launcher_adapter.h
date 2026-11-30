#pragma once
#include "app/graphics_settings.h"
#include <vector>

namespace sgt::host
{
int run_launcher();
void save_wheel_settings(const WheelSettings&);
PcSettings launch_settings(const std::vector<std::string>& overrides);
int verify_launcher();
int clear_release_assets();
} // namespace sgt::host
