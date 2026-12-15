#include <catch2/catch_test_macros.hpp>

#include "slic3r/GUI/JusPrin/Support/ErrorReport.hpp"

#include <exception>
#include <new>
#include <stdexcept>

using namespace Slic3r::GUI::JusPrin;

namespace {

// What a top handler's catch block sees.
template<class Thrown> bool seen_as_out_of_memory(Thrown thrown)
{
    try {
        throw thrown;
    } catch (...) {
        return out_of_memory();
    }
}

} // namespace

// JUSPRIN-APP-2S, 2T and 2V: a 5-million-triangle model on a 4 GB PC. Windows
// refused memory three times, and each time the person was told "Something
// went wrong on our side" while the app carried on.
TEST_CASE("Running out of memory is told apart from the app's own failures", "[ErrorReport]")
{
    CHECK(seen_as_out_of_memory(std::bad_alloc()));
    CHECK(seen_as_out_of_memory(std::bad_array_new_length()));
    CHECK_FALSE(seen_as_out_of_memory(std::runtime_error("bad allocation")));
    CHECK_FALSE(seen_as_out_of_memory(42));
    // Outside a catch block, as for a page's own report, there is no failure.
    CHECK_FALSE(out_of_memory());
}
