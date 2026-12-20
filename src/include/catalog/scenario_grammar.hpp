//===----------------------------------------------------------------------===//
//                         anofox-scenario
//
// catalog/scenario_grammar.hpp
//
// DuckDB 2.0 PEG GrammarExtension and DialectExtension ("scenario")
// registering the 4-tier scenario SQL syntax. Compiles to a clean no-op
// when ANOFOX_SCENARIO_HAS_PEG_GRAMMAR == 0 (DuckDB 1.5.6).
//===----------------------------------------------------------------------===//

#pragma once

namespace duckdb {

class ExtensionLoader;

namespace ScenarioGrammar {

void Register(ExtensionLoader &loader);

} // namespace ScenarioGrammar

} // namespace duckdb
