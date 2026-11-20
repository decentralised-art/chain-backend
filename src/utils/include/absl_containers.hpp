#pragma once

// Abseil's hash containers and hashing; project code includes this rather than the abseil
// headers. In optimized builds MSVC reports unreachable code (C4702) inside abseil's hash
// table templates, under the warning state of the lines that define them, so the warning is
// off for these headers alone and stays on for project code.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4702)
#endif
#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <absl/hash/hash.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
