#pragma once
#include "cpu.h"

class XboxFiles;
class XboxGraphics;
class XboxInput;
class XboxAudio;
#include <iosfwd>
using XboxPlatformService = uint32_t (*)(Cpu&, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&);
XboxPlatformService xbox_platform_service(uint32_t address);
void for_each_xbox_platform_service(void (*callback)(uint32_t address, XboxPlatformService service, void* context), void* context);
