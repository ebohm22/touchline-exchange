// symbol_registry loader specification. Loading is a startup-time concern: a
// missing or malformed registry is a hard failure (process can't route
// anything sensibly), not a per-request Rejected.

#include <fstream>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "exchange/server/symbol_registry.hpp"

using namespace exchange::server;

namespace {

// Writes `contents` to a temp file under the Catch2-provided test tmp dir
// equivalent -- we just use a fixed name in the build directory, unique per
// test via the test name embedded in the filename.
std::string write_temp_file(const std::string& name, const std::string& contents) {
    std::string path = "test_symbol_registry_" + name + ".json";
    std::ofstream out(path);
    out << contents;
    out.close();
    return path;
}

}  // namespace

TEST_CASE("01 loads a well-formed registry", "[symbol-registry]") {
    auto path = write_temp_file("valid", R"({"symbols":["ALPHA","BETA","GAMMA"]})");
    SymbolRegistry registry = load_symbol_registry(path);
    REQUIRE(registry.symbols == std::vector<std::string>{"ALPHA", "BETA", "GAMMA"});
}

TEST_CASE("02 scales cleanly to a large symbol list, no hardcoded size", "[symbol-registry]") {
    std::string json = R"({"symbols":[)";
    for (int i = 0; i < 20; ++i) {
        if (i > 0) json += ",";
        json += "\"SYM" + std::to_string(i) + "\"";
    }
    json += "]}";
    auto path = write_temp_file("twenty", json);

    SymbolRegistry registry = load_symbol_registry(path);
    REQUIRE(registry.symbols.size() == 20);
}

TEST_CASE("03 missing file is a hard failure", "[symbol-registry]") {
    REQUIRE_THROWS_AS(load_symbol_registry("this_file_does_not_exist.json"), SymbolRegistryLoadError);
}

TEST_CASE("04 malformed JSON is a hard failure", "[symbol-registry]") {
    auto path = write_temp_file("malformed", "not json at all");
    REQUIRE_THROWS_AS(load_symbol_registry(path), SymbolRegistryLoadError);
}

TEST_CASE("05 missing 'symbols' key is a hard failure", "[symbol-registry]") {
    auto path = write_temp_file("missing_key", R"({"tickers":["ALPHA"]})");
    REQUIRE_THROWS_AS(load_symbol_registry(path), SymbolRegistryLoadError);
}

TEST_CASE("06 'symbols' as a non-array is a hard failure", "[symbol-registry]") {
    auto path = write_temp_file("not_array", R"({"symbols":"ALPHA"})");
    REQUIRE_THROWS_AS(load_symbol_registry(path), SymbolRegistryLoadError);
}

TEST_CASE("07 an empty symbol list is a hard failure", "[symbol-registry]") {
    auto path = write_temp_file("empty", R"({"symbols":[]})");
    REQUIRE_THROWS_AS(load_symbol_registry(path), SymbolRegistryLoadError);
}

TEST_CASE("08 duplicate symbol names are a hard failure", "[symbol-registry]") {
    auto path = write_temp_file("dup", R"({"symbols":["ALPHA","ALPHA"]})");
    REQUIRE_THROWS_AS(load_symbol_registry(path), SymbolRegistryLoadError);
}
