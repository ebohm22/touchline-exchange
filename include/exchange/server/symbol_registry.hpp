#pragma once

#include <filesystem>
#include <stdexcept>
#include <string>

#include "exchange/server/order_router.hpp"

namespace exchange::server {

// Loading a registry is a startup-time concern: a missing/malformed file
// means the process can't route anything sensibly. This is a hard failure,
// not a per-request Rejected.
class SymbolRegistryLoadError : public std::runtime_error {
public:
    explicit SymbolRegistryLoadError(const std::string& message) : std::runtime_error(message) {}
};

// Reads and validates a SymbolRegistry from a JSON file (config/symbols.json
// by default). Throws SymbolRegistryLoadError on: file
// missing/unreadable, malformed JSON, missing/non-array "symbols", an empty
// list, or duplicate names. No hardcoded size anywhere -- scales to however
// many symbols the file lists.
SymbolRegistry load_symbol_registry(const std::filesystem::path& path);

}  // namespace exchange::server
