#include "exchange/server/symbol_registry.hpp"

#include <fstream>
#include <sstream>
#include <unordered_set>

#include <nlohmann/json.hpp>

namespace exchange::server {

SymbolRegistry load_symbol_registry(const std::filesystem::path& path) {
    std::ifstream file(path);
    if (!file.is_open()) {
        throw SymbolRegistryLoadError("cannot open symbol registry file: " + path.string());
    }

    std::ostringstream buffer;
    buffer << file.rdbuf();

    nlohmann::json j = nlohmann::json::parse(buffer.str(), nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object()) {
        throw SymbolRegistryLoadError("malformed JSON in symbol registry file: " + path.string());
    }
    if (!j.contains("symbols") || !j["symbols"].is_array()) {
        throw SymbolRegistryLoadError("symbol registry missing a 'symbols' array: " + path.string());
    }

    SymbolRegistry registry;
    std::unordered_set<std::string> seen;
    for (const auto& entry : j.at("symbols")) {
        if (!entry.is_string()) {
            throw SymbolRegistryLoadError("symbol registry contains a non-string entry: " + path.string());
        }
        std::string symbol = entry.get<std::string>();
        if (!seen.insert(symbol).second) {
            throw SymbolRegistryLoadError("duplicate symbol '" + symbol + "' in registry: " + path.string());
        }
        registry.symbols.push_back(std::move(symbol));
    }

    if (registry.symbols.empty()) {
        throw SymbolRegistryLoadError("symbol registry is empty: " + path.string());
    }

    return registry;
}

}  // namespace exchange::server
