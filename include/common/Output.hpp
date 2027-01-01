#pragma once

#include "common/FormatBuffer.hpp"
#include "common/Utilities.hpp"

#include "slang/text/Json.h"
#include "slang/util/OS.h"
#include "slang/util/String.h"

#include <optional>
#include <string>

#include <fmt/format.h>

namespace slang::netlist {

/// The formats tabular output can be rendered in.
enum class OutputFormat { Table, Json };

/// Select the output format named by a `--format` option, defaulting to a
/// table when none is given. Prints an error to stderr and returns nothing if
/// the name is not recognised.
inline auto selectOutputFormat(std::optional<std::string> const &name)
    -> std::optional<OutputFormat> {
  if (!name || *name == "table") {
    return OutputFormat::Table;
  }
  if (*name == "json") {
    return OutputFormat::Json;
  }
  fmt::print(stderr,
             "error: unknown --format value '{}'; expected 'table' or 'json'\n",
             *name);
  return std::nullopt;
}

/// Rows of string cells under a header, renderable as a table or as JSON.
struct TableRows {
  Utilities::Row header;
  Utilities::Table rows;

  /// Render as an aligned text table.
  void report(FormatBuffer &buffer) const {
    Utilities::formatTable(buffer, header, rows);
  }

  /// Render as a JSON array with one object per row, keyed by the lower-cased
  /// column headers.
  void report(JsonWriter &writer) const {
    auto keys = header;
    for (auto &key : keys) {
      strToLower(key);
    }
    writer.startArray();
    for (auto const &row : rows) {
      writer.startObject();
      for (size_t i = 0; i < keys.size() && i < row.size(); ++i) {
        writer.writeProperty(keys[i]);
        writer.writeValue(row[i]);
      }
      writer.endObject();
    }
    writer.endArray();
  }
};

/// Render @p source in @p format. The source provides `report(FormatBuffer&)`
/// for tables and `report(JsonWriter&)` for JSON.
template <typename Source>
auto renderOutput(OutputFormat format, Source const &source) -> std::string {
  if (format == OutputFormat::Json) {
    JsonWriter writer;
    writer.setPrettyPrint(true);
    source.report(writer);
    return fmt::format("{}\n", writer.view());
  }
  FormatBuffer buffer;
  source.report(buffer);
  return buffer.str();
}

/// Render @p source in @p format and write it to the file at @p path, or to
/// stdout if no path is given or the path is `-`.
template <typename Source>
void writeOutput(std::optional<std::string> const &path, OutputFormat format,
                 Source const &source) {
  OS::writeFile(path.value_or("-"), renderOutput(format, source));
}

} // namespace slang::netlist
