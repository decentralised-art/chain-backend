#include "unit-tests.hpp"
#include <spdlog/sinks/sink.h>

namespace dcn::tests
{
}

int main(int argc, char* argv[])
{
    testing::InitGoogleTest(&argc, argv);
    // Per-record diagnostics would dominate large catalog runs.
    for(const auto & sink : spdlog::default_logger()->sinks()) sink->set_level(spdlog::level::warn);
    return RUN_ALL_TESTS();
}
