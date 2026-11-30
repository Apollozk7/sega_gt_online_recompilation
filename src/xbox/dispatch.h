#pragma once
#include "cpu.h"
#include <iosfwd>
#include <vector>

uint32_t run_page(const std::vector<PageFunction>& pages, Cpu& cpu);
void verify_official_results(Cpu& image, const std::vector<PageFunction>& pages, uint32_t stack_top, std::ostream& log);
