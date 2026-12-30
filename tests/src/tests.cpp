#include "unit-tests.hpp"
#include "storage_admission.hpp"

namespace dcn::tests
{    
}

int main(int argc, char* argv[])
{
    testing::InitGoogleTest(&argc, argv);
    // Tests create entities back to back on hosts with arbitrary free space.
    auto & storage_limits = dcn::loader::localStorageAdmission().limits;
    storage_limits.interval = {};
    storage_limits.free_bytes = 0;
    return RUN_ALL_TESTS();
}