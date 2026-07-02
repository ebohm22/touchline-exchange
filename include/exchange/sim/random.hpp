#pragma once

#include <cstdint>

// Phase 7 reproducibility discipline: ONE master seed per season run, every
// component's randomness derived from it deterministically. No component may
// seed from system entropy -- that would silently break "rerun the same season
// and compare" (the whole point of the simulator as a tuning instrument).
namespace exchange::sim {

// splitmix64 (Steele/Lea/Flood) -- the standard 64-bit finalizer. Used only to
// derive well-separated sub-seeds from a master seed; the actual random streams
// are std::mt19937_64 instances seeded with these values.
constexpr std::uint64_t splitmix64(std::uint64_t x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

// The seed tree: master -> {world, bot 0, bot 1, ...}. Streams are fixed by
// role, so adding bots never perturbs the world's stream (a 5-bot season and a
// 20-bot season share the same underlying fixture/result generation for the
// same master seed).
class SeedTree {
public:
    explicit SeedTree(std::uint64_t master) : master_(master) {}

    std::uint64_t master() const { return master_; }
    std::uint64_t world() const { return derive(0); }
    std::uint64_t bot(std::size_t index) const { return derive(1 + static_cast<std::uint64_t>(index)); }

private:
    std::uint64_t derive(std::uint64_t stream) const { return splitmix64(master_ ^ splitmix64(stream)); }

    std::uint64_t master_;
};

}  // namespace exchange::sim
