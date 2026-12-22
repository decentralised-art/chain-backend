#pragma once

#include "common.hpp"

namespace dcn::contracts
{
void initQuality(Context&);
void addSources(Context&, J& result);
J sampleProxy(Context&, const std::string& target, int64_t height, const J& hash);
void saveProxy(Context&, const J& sample);
J readQuality(Context&, const std::string& root, const std::string& direction, int64_t first, int64_t last);
} // namespace dcn::contracts
