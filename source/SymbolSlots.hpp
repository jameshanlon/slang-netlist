#pragma once

#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/util/FlatMap.h"
#include "slang/util/SmallVector.h"

#include <cstdint>
#include <optional>

namespace slang::netlist {

/// Map value symbols to dense slot numbers for a single-threaded user, such
/// as one data flow analysis, which keeps a vector of driver maps per state
/// indexed by slot.
class SymbolSlots {
  flat_hash_map<const ast::ValueSymbol *, uint32_t> slots;
  SmallVector<const ast::ValueSymbol *> symbols;

public:
  /// Get the slot of @p symbol, if it has one.
  auto find(ast::ValueSymbol const &symbol) const -> std::optional<uint32_t> {
    if (auto it = slots.find(&symbol); it != slots.end()) {
      return it->second;
    }
    return std::nullopt;
  }

  /// Get the slot of @p symbol, assigning the next free one if needed.
  auto getOrAdd(ast::ValueSymbol const &symbol) -> uint32_t {
    auto [it, inserted] =
        slots.try_emplace(&symbol, static_cast<uint32_t>(symbols.size()));
    if (inserted) {
      symbols.push_back(&symbol);
    }
    return it->second;
  }

  /// Get the symbol in @p slot.
  auto getSymbol(uint32_t slot) const -> ast::ValueSymbol const & {
    return *symbols[slot];
  }
};

} // namespace slang::netlist
