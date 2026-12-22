#pragma once
#include <string>
#include <vector>
namespace dcn::native
{
std::string runIsolated(const std::vector<std::string>& argv, const std::string& input);
}
