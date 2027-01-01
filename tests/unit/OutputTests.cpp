#include "Test.hpp"

#include "common/Output.hpp"

namespace {

auto const sampleRows = netlist::TableRows{
    .header = {"Name", "Edge Kind"},
    .rows = {{"m.a", "posedge"}, {"m.long_name", "none"}},
};

} // namespace

TEST_CASE("Rows render as an aligned table", "[Output]") {
  auto text = netlist::renderOutput(netlist::OutputFormat::Table, sampleRows);
  CHECK(text == "Name         Edge Kind\n"
                "m.a          posedge  \n"
                "m.long_name  none     \n");
}

TEST_CASE("Rows render as JSON keyed by lower-cased headers", "[Output]") {
  auto text = netlist::renderOutput(netlist::OutputFormat::Json, sampleRows);
  CHECK(text == R"([
  {
    "name": "m.a",
    "edge kind": "posedge"
  },
  {
    "name": "m.long_name",
    "edge kind": "none"
  }
]
)");
}

TEST_CASE("Empty rows render as a header or an empty array", "[Output]") {
  auto const empty = netlist::TableRows{.header = {"Name"}, .rows = {}};
  CHECK(netlist::renderOutput(netlist::OutputFormat::Table, empty) == "Name\n");
  auto json = netlist::renderOutput(netlist::OutputFormat::Json, empty);
  CHECK(json.starts_with("["));
  CHECK(json.find('{') == std::string::npos);
}

TEST_CASE("Output format names are parsed", "[Output]") {
  CHECK(netlist::selectOutputFormat(std::nullopt) ==
        netlist::OutputFormat::Table);
  CHECK(netlist::selectOutputFormat("table") == netlist::OutputFormat::Table);
  CHECK(netlist::selectOutputFormat("json") == netlist::OutputFormat::Json);
  CHECK_FALSE(netlist::selectOutputFormat("yaml").has_value());
}
