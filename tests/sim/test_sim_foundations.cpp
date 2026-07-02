// Phase 7 foundations: the seed tree (one master seed, well-separated
// deterministic sub-streams -- plan 3.4) and the simulated clock (the
// fast-forwardable time source every time-dependent component reads -- 2.4).

#include <catch2/catch_test_macros.hpp>

#include "exchange/sim/random.hpp"
#include "exchange/sim/simulated_clock.hpp"

using namespace exchange::sim;

TEST_CASE("seed tree derives identical sub-seeds from the same master", "[sim][random]") {
    SeedTree a(42);
    SeedTree b(42);
    CHECK(a.world() == b.world());
    CHECK(a.bot(0) == b.bot(0));
    CHECK(a.bot(19) == b.bot(19));
}

TEST_CASE("seed tree separates the world stream from every bot stream", "[sim][random]") {
    SeedTree tree(42);
    CHECK(tree.world() != tree.bot(0));
    CHECK(tree.bot(0) != tree.bot(1));
    // The master itself is never handed out as a sub-seed.
    CHECK(tree.world() != tree.master());
    CHECK(tree.bot(0) != tree.master());
}

TEST_CASE("different master seeds give different sub-seeds", "[sim][random]") {
    CHECK(SeedTree(1).world() != SeedTree(2).world());
    CHECK(SeedTree(1).bot(3) != SeedTree(2).bot(3));
}

TEST_CASE("simulated clock starts at its seed time and advances forward", "[sim][clock]") {
    SimulatedClock clock(1'000);
    CHECK(clock.now() == 1'000);
    clock.advance_to(5'000);
    CHECK(clock.now() == 5'000);
    clock.advance_by(30);
    CHECK(clock.now() == 5'030);
}

TEST_CASE("simulated clock never goes backwards", "[sim][clock]") {
    SimulatedClock clock(2'000);
    clock.advance_to(500);
    CHECK(clock.now() == 2'000);
}

TEST_CASE("clock fn() adapter reads the live clock", "[sim][clock]") {
    SimulatedClock clock(0);
    auto now = clock.fn();
    CHECK(now() == 0);
    clock.advance_to(77);
    CHECK(now() == 77);
}
