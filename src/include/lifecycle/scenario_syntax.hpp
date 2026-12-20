//===----------------------------------------------------------------------===//
//                         anofox-scenario
//
// lifecycle/scenario_syntax.hpp
//
// Tier 3 & Tier 4 backing table functions:
//   - scenario_table(table_name, scenario)
//   - scenario_compare(scenarios, query_sql)
//   - scenario_eval(scenario, query_sql)
//   - scenario_what_if(dml_sql, query_sql, [compare := false])
//===----------------------------------------------------------------------===//

#pragma once

namespace duckdb {

class ExtensionLoader;

namespace ScenarioSyntax {
void RegisterFunctions(ExtensionLoader &loader);
} // namespace ScenarioSyntax

} // namespace duckdb
