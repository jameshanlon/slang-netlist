#include "NodeFactory.hpp"

#include "BitAlignment.hpp"
#include "NetlistBuilder.hpp"

namespace slang::netlist {

auto NodeFactory::createAssignment(ast::Expression const &expr)
    -> NetlistNode & {
  auto node = std::make_unique<Assignment>(
      builder.toTextLocation(expr.sourceRange.start()));
  return builder.graph.addNode(std::move(node));
}

auto NodeFactory::createConditional(ast::Statement const &stmt)
    -> NetlistNode & {
  auto node = std::make_unique<Conditional>(
      builder.toTextLocation(stmt.sourceRange.start()));
  return builder.graph.addNode(std::move(node));
}

auto NodeFactory::createCase(ast::CaseStatement const &stmt) -> NetlistNode & {
  auto node =
      std::make_unique<Case>(builder.toTextLocation(stmt.sourceRange.start()));
  return builder.graph.addNode(std::move(node));
}

auto NodeFactory::createConstant(ConstantValue value, uint64_t width,
                                 TextLocation location) -> NetlistNode & {
  auto node = std::make_unique<Constant>(std::move(value), width, location);
  return builder.graph.addNode(std::move(node));
}

auto NodeFactory::createSegmentConstant(SegmentAccess const &access,
                                        uint64_t width,
                                        TextLocation fallbackLoc)
    -> NetlistNode & {
  SLANG_ASSERT(access.kind == SegmentAccess::Kind::Constant);
  auto loc = access.expr != nullptr
                 ? builder.toTextLocation(access.expr->sourceRange.start())
                 : fallbackLoc;
  return createConstant(access.value, width, loc);
}

auto NodeFactory::createOperation(OperationKind op, uint64_t width,
                                  bool isSigned, TextLocation location)
    -> NetlistNode & {
  auto node = std::make_unique<Operation>(op, width, isSigned, location);
  return builder.graph.addNode(std::move(node));
}

auto NodeFactory::createPort(ast::PortSymbol const &symbol,
                             DriverBitRange bounds) -> NetlistNode & {
  SLANG_ASSERT(symbol.internalSymbol != nullptr);
  auto const *ref = builder.toSymbolRef(*symbol.internalSymbol);
  auto &node = builder.graph.addNode(
      std::make_unique<Port>(ref->name, ref->hierarchicalPath, ref->location,
                             symbol.direction, bounds));
  builder.barrier.addVariableNode(symbol, bounds, node);
  return node;
}

auto NodeFactory::createVariable(ast::VariableSymbol const &symbol,
                                 DriverBitRange bounds) -> NetlistNode & {
  auto const *ref = builder.toSymbolRef(symbol);
  auto &node = builder.graph.addNode(std::make_unique<Variable>(
      ref->name, ref->hierarchicalPath, ref->location, bounds));
  builder.barrier.addVariableNode(symbol, bounds, node);
  return node;
}

auto NodeFactory::createState(ast::ValueSymbol const &symbol,
                              DriverBitRange bounds) -> NetlistNode & {
  auto const *symRef = builder.toSymbolRef(symbol);
  auto node = std::make_unique<State>(symRef->name, symRef->hierarchicalPath,
                                      symRef->location, bounds);
  auto &ref = builder.graph.addNode(std::move(node));
  builder.barrier.addVariableNode(symbol, bounds, ref);
  return ref;
}

} // namespace slang::netlist
