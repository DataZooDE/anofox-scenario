//===----------------------------------------------------------------------===//
//                         anofox-scenario
//
// lifecycle/scenario_syntax.cpp
//
// Tier 3 & Tier 4 backing table functions:
//   - scenario_table(table_name, scenario)
//   - scenario_compare(scenarios, query_sql)
//   - scenario_eval(scenario, query_sql)
//   - scenario_what_if(dml_sql, query_sql, [compare := false])
//===----------------------------------------------------------------------===//

#include "lifecycle/scenario_syntax.hpp"

#include "catalog/scenario_catalog.hpp"
#include "catalog/scenario_compat.hpp"
#include "catalog/scenario_delta.hpp"
#include "catalog/scenario_macros.hpp"
#include "catalog/scenario_registry.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/default_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/recursive_cte_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/statement/delete_statement.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/expressionlistref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/pivotref.hpp"
#include "duckdb/parser/tableref/showref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/planner/binder.hpp"
#include "lifecycle/scenario_diff.hpp"

namespace duckdb {

namespace {

string Q(const string &identifier) {
	return SQLIdentifier::ToString(identifier);
}

string QL(const string &value) {
	return "'" + StringUtil::Replace(value, "'", "''") + "'";
}

bool LooksLikeFilePath(const string &name) {
	if (name.find('/') != string::npos || name.find('\\') != string::npos) {
		return true;
	}
	auto lower = StringUtil::Lower(name);
	static const char *const EXTENSIONS[] = {".parquet", ".csv", ".tsv", ".json", ".jsonl", ".ndjson", ".xlsx"};
	for (const auto *ext : EXTENSIONS) {
		if (StringUtil::EndsWith(lower, ext)) {
			return true;
		}
	}
	return false;
}

string EncodeNamePart(const string &part) {
	if (part.find('.') == string::npos && (part.empty() || part[0] != '"')) {
		return part;
	}
	return "\"" + StringUtil::Replace(part, "\"", "\"\"") + "\"";
}

string EncodeExplicitSchemaTable(const string &schema_name, const string &table_name) {
	if (schema_name.empty()) {
		return EncodeNamePart(table_name);
	}
	return EncodeNamePart(schema_name) + "." + EncodeNamePart(table_name);
}

//! Quote-aware split of 'table', 'schema.table', or 'catalog.schema.table'.
void ParseTableNameParts(const string &raw, string &catalog_out, string &schema_out, string &table_out) {
	if (raw.empty()) {
		throw InvalidInputException("Table name cannot be empty");
	}
	vector<string> parts;
	idx_t pos = 0;
	while (pos < raw.size()) {
		string part;
		if (raw[pos] == '"') {
			pos++;
			bool closed = false;
			while (pos < raw.size()) {
				if (raw[pos] == '"') {
					if (pos + 1 < raw.size() && raw[pos + 1] == '"') {
						part.push_back('"');
						pos += 2;
						continue;
					}
					pos++;
					closed = true;
					break;
				}
				part.push_back(raw[pos++]);
			}
			if (!closed) {
				throw InvalidInputException("Invalid quoted table name '%s'", raw);
			}
		} else {
			while (pos < raw.size() && raw[pos] != '.') {
				part.push_back(raw[pos++]);
			}
		}
		if (part.empty()) {
			throw InvalidInputException("Invalid table name '%s'", raw);
		}
		parts.push_back(std::move(part));
		if (pos < raw.size()) {
			if (raw[pos] != '.') {
				throw InvalidInputException("Invalid table name '%s'", raw);
			}
			pos++;
			if (pos == raw.size()) {
				throw InvalidInputException("Invalid table name '%s'", raw);
			}
		}
	}
	if (parts.size() == 1) {
		catalog_out.clear();
		schema_out.clear();
		table_out = parts[0];
	} else if (parts.size() == 2) {
		catalog_out.clear();
		schema_out = parts[0];
		table_out = parts[1];
	} else if (parts.size() == 3) {
		catalog_out = parts[0];
		schema_out = parts[1];
		table_out = parts[2];
	} else {
		throw InvalidInputException("Invalid table name '%s': expected at most 3 qualified parts", raw);
	}
}

bool IsInCteScope(const vector<case_insensitive_set_t> &cte_stack, const string &name) {
	for (auto it = cte_stack.rbegin(); it != cte_stack.rend(); ++it) {
		if (it->count(name) > 0) {
			return true;
		}
	}
	return false;
}

using BaseTableRewriteFn = std::function<void(unique_ptr<TableRef> &ref, const vector<case_insensitive_set_t> &cte_stack)>;

struct RewrittenTableAlias {
	string orig_cat;
	string orig_sch;
	string orig_tbl;
	string eff_alias;
};

void NormalizeRewrittenColumnRefs(ParsedExpression &expr, const vector<RewrittenTableAlias> &rewritten) {
	if (rewritten.empty()) {
		return;
	}
	if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto &col_ref = expr.Cast<ColumnRefExpression>();
		auto &cols = scenario_compat::ColumnNamesMutable(col_ref);
		if (cols.size() == 3) {
			auto q0 = dc::Str(cols[0]);
			auto q1 = dc::Str(cols[1]);
			for (auto &rt : rewritten) {
				if (StringUtil::CIEquals(q0, rt.orig_sch) && StringUtil::CIEquals(q1, rt.orig_tbl)) {
					auto leaf = std::move(cols[2]);
					cols.clear();
					cols.push_back(dc::Ident(rt.eff_alias));
					cols.push_back(std::move(leaf));
					break;
				}
			}
		} else if (cols.size() == 4) {
			auto q0 = dc::Str(cols[0]);
			auto q1 = dc::Str(cols[1]);
			auto q2 = dc::Str(cols[2]);
			for (auto &rt : rewritten) {
				if ((rt.orig_cat.empty() || StringUtil::CIEquals(q0, rt.orig_cat)) &&
				    StringUtil::CIEquals(q1, rt.orig_sch) && StringUtil::CIEquals(q2, rt.orig_tbl)) {
					auto leaf = std::move(cols[3]);
					cols.clear();
					cols.push_back(dc::Ident(rt.eff_alias));
					cols.push_back(std::move(leaf));
					break;
				}
			}
		}
		return;
	}
	if (expr.GetExpressionClass() == ExpressionClass::STAR) {
		auto &star = expr.Cast<StarExpression>();
		auto rel = scenario_compat::StarRelationName(star);
		if (!rel.empty()) {
			for (auto &rt : rewritten) {
				if (StringUtil::CIEquals(rel, rt.orig_sch + "." + rt.orig_tbl) ||
				    (!rt.orig_cat.empty() &&
				     StringUtil::CIEquals(rel, rt.orig_cat + "." + rt.orig_sch + "." + rt.orig_tbl))) {
					scenario_compat::SetStarRelationName(star, rt.eff_alias);
					break;
				}
			}
		}
		return;
	}
	if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
		// Correlated subqueries inherit outer scope rewritten aliases
		auto &subq_expr = expr.Cast<SubqueryExpression>();
		auto &subq = scenario_compat::SubqueryMutable(subq_expr);
		if (subq && subq->node) {
			ParsedExpressionIterator::EnumerateQueryNodeChildren(
			    *subq->node,
			    [&](unique_ptr<ParsedExpression> &child) {
				    if (child) {
					    NormalizeRewrittenColumnRefs(*child, rewritten);
				    }
			    },
			    [](TableRef &) {});
		}
		return;
	}
	ParsedExpressionIterator::EnumerateChildren(expr, [&](ParsedExpression &child) {
		NormalizeRewrittenColumnRefs(child, rewritten);
	});
}

void RewriteQueryNodeAliases(SelectNode &sel, const vector<RewrittenTableAlias> &rewritten) {
	if (rewritten.empty()) {
		return;
	}
	if (sel.from_table && sel.from_table->type == TableReferenceType::JOIN) {
		std::function<void(TableRef &)> walk_join = [&](TableRef &tref) {
			if (tref.type == TableReferenceType::JOIN) {
				auto &j = tref.Cast<JoinRef>();
				if (j.left) {
					walk_join(*j.left);
				}
				if (j.right) {
					walk_join(*j.right);
				}
				if (j.condition) {
					NormalizeRewrittenColumnRefs(*j.condition, rewritten);
				}
			}
		};
		walk_join(*sel.from_table);
	}
	for (auto &expr : sel.select_list) {
		if (expr) {
			NormalizeRewrittenColumnRefs(*expr, rewritten);
		}
	}
	for (auto &expr : sel.groups.group_expressions) {
		if (expr) {
			NormalizeRewrittenColumnRefs(*expr, rewritten);
		}
	}
	if (sel.where_clause) {
		NormalizeRewrittenColumnRefs(*sel.where_clause, rewritten);
	}
	if (sel.having) {
		NormalizeRewrittenColumnRefs(*sel.having, rewritten);
	}
	if (sel.qualify) {
		NormalizeRewrittenColumnRefs(*sel.qualify, rewritten);
	}
	if (!sel.modifiers.empty()) {
		ParsedExpressionIterator::EnumerateQueryNodeModifiers(sel, [&](unique_ptr<ParsedExpression> &expr) {
			if (expr) {
				NormalizeRewrittenColumnRefs(*expr, rewritten);
			}
		});
	}
}

void RewriteQueryNode(QueryNode &node, vector<case_insensitive_set_t> &cte_stack,
                      const BaseTableRewriteFn &on_base_table,
                      const std::function<void(unique_ptr<ParsedExpression> &, bool)> &on_function = nullptr);

void RewriteQueryTableRefs(QueryNode &node, const BaseTableRewriteFn &on_base_table,
                           const std::function<void(unique_ptr<ParsedExpression> &, bool)> &on_function = nullptr) {
	vector<case_insensitive_set_t> cte_stack;
	RewriteQueryNode(node, cte_stack, on_base_table, on_function);
}

void RewriteExpressionWithFn(unique_ptr<ParsedExpression> &expr, vector<case_insensitive_set_t> &cte_stack,
                             const BaseTableRewriteFn &on_base_table,
                             const std::function<void(unique_ptr<ParsedExpression> &, bool)> &on_function,
                             bool is_table_fn = false) {
	if (!expr) {
		return;
	}
	if (on_function && expr->GetExpressionClass() == ExpressionClass::FUNCTION) {
		on_function(expr, is_table_fn);
	}
	if (expr->GetExpressionClass() == ExpressionClass::SUBQUERY) {
		auto &subq_expr = expr->Cast<SubqueryExpression>();
		auto &subq = scenario_compat::SubqueryMutable(subq_expr);
		if (subq && subq->node) {
			RewriteQueryNode(*subq->node, cte_stack, on_base_table, on_function);
		}
	}
	ParsedExpressionIterator::EnumerateChildren(*expr, [&](unique_ptr<ParsedExpression> &child) {
		RewriteExpressionWithFn(child, cte_stack, on_base_table, on_function, false);
	});
}

void RewriteTableRefWithFn(unique_ptr<TableRef> &ref, vector<case_insensitive_set_t> &cte_stack,
                           const BaseTableRewriteFn &on_base_table,
                           const std::function<void(unique_ptr<ParsedExpression> &, bool)> &on_function,
                           vector<RewrittenTableAlias> *rewritten_aliases = nullptr) {
	if (!ref) {
		return;
	}
	switch (ref->type) {
	case TableReferenceType::BASE_TABLE: {
		auto &base_ref = ref->Cast<BaseTableRef>();
		auto before = scenario_compat::RefTarget(base_ref);
		auto before_alias = dc::Str(base_ref.alias);
		on_base_table(ref, cte_stack);
		if (rewritten_aliases && (!before[0].empty() || !before[1].empty())) {
			if (ref->type == TableReferenceType::TABLE_FUNCTION || ref->type == TableReferenceType::SUBQUERY) {
				auto eff_alias = ref->alias.empty() ? (before_alias.empty() ? before[2] : before_alias)
				                                    : dc::Str(ref->alias);
				rewritten_aliases->push_back({before[0], before[1], before[2], eff_alias});
			} else if (ref->type == TableReferenceType::BASE_TABLE) {
				auto after = scenario_compat::RefTarget(ref->Cast<BaseTableRef>());
				if (after[0] != before[0] || after[1] != before[1] || after[2] != before[2]) {
					auto eff_alias = ref->alias.empty() ? (before_alias.empty() ? before[2] : before_alias)
					                                    : dc::Str(ref->alias);
					rewritten_aliases->push_back({before[0], before[1], before[2], eff_alias});
				}
			}
		}
		break;
	}
	case TableReferenceType::JOIN: {
		auto &join = ref->Cast<JoinRef>();
		RewriteTableRefWithFn(join.left, cte_stack, on_base_table, on_function, rewritten_aliases);
		RewriteTableRefWithFn(join.right, cte_stack, on_base_table, on_function, rewritten_aliases);
		if (join.condition) {
			RewriteExpressionWithFn(join.condition, cte_stack, on_base_table, on_function);
		}
		break;
	}
	case TableReferenceType::SUBQUERY: {
		auto &subq = ref->Cast<SubqueryRef>();
		if (subq.subquery && subq.subquery->node) {
			RewriteQueryNode(*subq.subquery->node, cte_stack, on_base_table, on_function);
		}
		break;
	}
	case TableReferenceType::PIVOT: {
		auto &pivot = ref->Cast<PivotRef>();
		RewriteTableRefWithFn(pivot.source, cte_stack, on_base_table, on_function, rewritten_aliases);
		for (auto &aggr : pivot.aggregates) {
			RewriteExpressionWithFn(aggr, cte_stack, on_base_table, on_function);
		}
		for (auto &pcol : pivot.pivots) {
			for (auto &pexpr : pcol.pivot_expressions) {
				RewriteExpressionWithFn(pexpr, cte_stack, on_base_table, on_function);
			}
			for (auto &entry : pcol.entries) {
				if (entry.expr) {
					RewriteExpressionWithFn(entry.expr, cte_stack, on_base_table, on_function);
				}
			}
			if (pcol.subquery) {
				RewriteQueryNode(*pcol.subquery, cte_stack, on_base_table, on_function);
			}
		}
		break;
	}
	case TableReferenceType::TABLE_FUNCTION: {
		auto &tf = ref->Cast<TableFunctionRef>();
		if (tf.function) {
			RewriteExpressionWithFn(tf.function, cte_stack, on_base_table, on_function, true);
		}
		if (tf.subquery && tf.subquery->node) {
			RewriteQueryNode(*tf.subquery->node, cte_stack, on_base_table, on_function);
		}
		break;
	}
	case TableReferenceType::EXPRESSION_LIST: {
		auto &el = ref->Cast<ExpressionListRef>();
		for (auto &row : el.values) {
			for (auto &cell : row) {
				RewriteExpressionWithFn(cell, cte_stack, on_base_table, on_function);
			}
		}
		break;
	}
	case TableReferenceType::SHOW_REF: {
		auto &sr = ref->Cast<ShowRef>();
		if (sr.query) {
			RewriteQueryNode(*sr.query, cte_stack, on_base_table, on_function);
		}
		break;
	}
	default:
		break;
	}
}

void RewriteQueryNode(QueryNode &node, vector<case_insensitive_set_t> &cte_stack,
                      const BaseTableRewriteFn &on_base_table,
                      const std::function<void(unique_ptr<ParsedExpression> &, bool)> &on_function) {
	cte_stack.emplace_back();
	for (auto &kv : node.cte_map.map) {
		auto cte_name = dc::Str(kv.first);
		auto *cte_query = scenario_compat::CteQueryMutable(*kv.second);
		if (cte_query) {
			bool is_recursive = (cte_query->type == QueryNodeType::RECURSIVE_CTE_NODE);
			if (is_recursive) {
				cte_stack.back().insert(cte_name);
			}
			RewriteQueryNode(*cte_query, cte_stack, on_base_table, on_function);
			if (!is_recursive) {
				cte_stack.back().insert(cte_name);
			}
		} else {
			cte_stack.back().insert(cte_name);
		}
	}

	switch (node.type) {
	case QueryNodeType::SELECT_NODE: {
		auto &sel = node.Cast<SelectNode>();
		vector<RewrittenTableAlias> rewritten_aliases;
		if (sel.from_table) {
			RewriteTableRefWithFn(sel.from_table, cte_stack, on_base_table, on_function, &rewritten_aliases);
		}
		for (auto &expr : sel.select_list) {
			RewriteExpressionWithFn(expr, cte_stack, on_base_table, on_function);
		}
		for (auto &expr : sel.groups.group_expressions) {
			RewriteExpressionWithFn(expr, cte_stack, on_base_table, on_function);
		}
		if (sel.where_clause) {
			RewriteExpressionWithFn(sel.where_clause, cte_stack, on_base_table, on_function);
		}
		if (sel.having) {
			RewriteExpressionWithFn(sel.having, cte_stack, on_base_table, on_function);
		}
		if (sel.qualify) {
			RewriteExpressionWithFn(sel.qualify, cte_stack, on_base_table, on_function);
		}
		RewriteQueryNodeAliases(sel, rewritten_aliases);
		break;
	}
	case QueryNodeType::SET_OPERATION_NODE: {
		auto &setop = node.Cast<SetOperationNode>();
		scenario_compat::ForEachSetChildMutable(setop, [&](QueryNode &child) {
			RewriteQueryNode(child, cte_stack, on_base_table, on_function);
		});
		break;
	}
	case QueryNodeType::RECURSIVE_CTE_NODE: {
		auto &rcte = node.Cast<RecursiveCTENode>();
		auto cname = dc::Str(rcte.ctename);
		if (!cname.empty()) {
			cte_stack.back().insert(cname);
		}
		if (rcte.left) {
			RewriteQueryNode(*rcte.left, cte_stack, on_base_table, on_function);
		}
		if (rcte.right) {
			RewriteQueryNode(*rcte.right, cte_stack, on_base_table, on_function);
		}
		break;
	}
	default:
		break;
	}

	if (!node.modifiers.empty()) {
		ParsedExpressionIterator::EnumerateQueryNodeModifiers(node, [&](unique_ptr<ParsedExpression> &expr) {
			RewriteExpressionWithFn(expr, cte_stack, on_base_table, on_function);
		});
	}
	cte_stack.pop_back();
}

optional_ptr<AttachedDatabase> FindAttachedScenarioCatalog(ClientContext &context, const string &scenario_name,
                                                           const string &host_name) {
	for (auto &db : DatabaseManager::Get(context).GetDatabases(context)) {
		if (!db) {
			continue;
		}
		auto &cat = db->GetCatalog();
		if (cat.GetCatalogType() != "scenario") {
			continue;
		}
		auto &sc = cat.Cast<ScenarioCatalog>();
		if (StringUtil::CIEquals(sc.scenario_name, scenario_name) &&
		    StringUtil::CIEquals(sc.host_catalog_name, host_name)) {
			return db.get();
		}
	}
	return nullptr;
}

bool ScenarioExistsOrMain(ClientContext &context, Catalog &host_catalog, const string &scenario_name) {
	if (StringUtil::CIEquals(scenario_name, "main")) {
		return true;
	}
	if (FindAttachedScenarioCatalog(context, scenario_name, dc::Str(host_catalog.GetName()))) {
		return true;
	}
	return ScenarioRegistry::Lookup(context, host_catalog, scenario_name) != nullptr;
}

bool BaseEntryExists(ClientContext &context, Catalog &catalog, const string &schema_name, const string &table_name) {
	auto schema = catalog.GetSchema(context, dc::Ident(schema_name), OnEntryNotFound::RETURN_NULL);
	if (!schema) {
		return false;
	}
	EntryLookupInfo lookup(CatalogType::TABLE_ENTRY, dc::EntryName(table_name));
	auto entry = schema->LookupEntry(catalog.GetCatalogTransaction(context), lookup);
	return entry != nullptr &&
	       (entry->type == CatalogType::TABLE_ENTRY || entry->type == CatalogType::VIEW_ENTRY);
}

//! Rewrite every scenario-scoped BaseTableRef in `node` to scenario_table('<logical>', '<scenario>'),
//! and handle macro dispatch consistently across attached vs detached Tier 3 evaluation (P1-6).
void RewriteToScenarioTable(ClientContext &context, Catalog &host_catalog, const string &scenario_name,
                            const string &default_schema, QueryNode &node) {
	auto host_name = dc::Str(host_catalog.GetName());
	auto attached = FindAttachedScenarioCatalog(context, scenario_name, host_name);
	optional_ptr<Catalog> scenario_base_catalog = &host_catalog;
	shared_ptr<const vector<ScenarioMacroRow>> macro_rows;
	if (!StringUtil::CIEquals(scenario_name, "main")) {
		auto reg = ScenarioRegistry::Lookup(context, host_catalog, scenario_name);
		if (reg) {
			if (!reg->base_catalog.empty()) {
				scenario_base_catalog = Catalog::GetCatalogEntry(context, dc::Ident(reg->base_catalog));
			} else {
				macro_rows = ScenarioMacros::Load(context, host_catalog, reg->scenario_id);
			}
		}
	}

	auto on_function = [&](unique_ptr<ParsedExpression> &expr, bool is_table_fn) {
		if (!macro_rows || macro_rows->empty()) {
			return;
		}
		auto &call = expr->Cast<FunctionExpression>();
		auto target = scenario_compat::RefTarget(call);
		if (!target[0].empty() && !StringUtil::CIEquals(target[0], host_name)) {
			return;
		}
		const string sch = target[1].empty() ? default_schema : target[1];
		const string kind = is_table_fn ? "table" : "scalar";
		if (!ScenarioMacros::Find(*macro_rows, sch, target[2], kind)) {
			return;
		}
		if (attached) {
			scenario_compat::SetRefQualifier(call, dc::Str(attached->GetName()), sch);
		} else {
			throw InvalidInputException(
			    "Scenario '%s' overrides macro '%s.%s', which requires the scenario to be attached for Tier 3 "
			    "evaluation. Run ATTACH SCENARIO %s; first",
			    scenario_name, sch, target[2], scenario_name);
		}
	};

	RewriteQueryTableRefs(
	    node,
	    [&](unique_ptr<TableRef> &ref, const vector<case_insensitive_set_t> &cte_stack) {
		    auto &base_ref = ref->Cast<BaseTableRef>();
		    auto target = scenario_compat::RefTarget(base_ref);
		    const auto &cat = target[0];
		    const auto &sch = target[1];
		    const auto &tbl = target[2];

		    if (!cat.empty() && !StringUtil::CIEquals(cat, host_name)) {
			    return; // foreign catalog: leave untouched (preserves its own AT clause if any)
		    }
		    if (StringUtil::CIEquals(sch, ScenarioRegistry::SCHEMA_NAME)) {
			    return; // internal metadata schema: leave untouched
		    }
		    if (cat.empty() && sch.empty() && IsInCteScope(cte_stack, tbl)) {
			    return; // lexical CTE reference
		    }
		    const string eff_schema = sch.empty() ? default_schema : sch;
		    if (cat.empty() && sch.empty() && LooksLikeFilePath(tbl)) {
			    bool in_catalog =
			        BaseEntryExists(context, host_catalog, eff_schema, tbl) ||
			        (scenario_base_catalog && BaseEntryExists(context, *scenario_base_catalog, eff_schema, tbl));
			    if (!in_catalog) {
				    return; // replacement scan file path (e.g. 'prices.parquet')
			    }
		    }
		    if (base_ref.at_clause) {
			    throw InvalidInputException(
			        "AT (VERSION | TIMESTAMP => ...) cannot be combined with scenario table rewriting for '%s'", tbl);
		    }

		    auto logical_name = EncodeExplicitSchemaTable(eff_schema, tbl);
		    vector<unique_ptr<ParsedExpression>> args;
		    args.push_back(dc::ParsedConstant(Value(logical_name)));
		    args.push_back(dc::ParsedConstant(Value(scenario_name)));

		    auto tf_ref = make_uniq<TableFunctionRef>();
		    tf_ref->function = make_uniq<FunctionExpression>(dc::Ident("scenario_table"), std::move(args));
		    scenario_compat::CopyTableRefProperties(base_ref, *tf_ref);
		    if (tf_ref->alias.empty()) {
			    tf_ref->alias = dc::Ident(tbl);
		    }
		    ref = std::move(tf_ref);
	    },
	    on_function);
}

//===----------------------------------------------------------------------===//
// scenario_table(table_name, scenario)
//===----------------------------------------------------------------------===//

unique_ptr<TableRef> ScenarioTableBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	if (input.inputs[0].IsNull()) {
		throw InvalidInputException("Table name cannot be NULL");
	}
	if (input.inputs[1].IsNull()) {
		throw InvalidInputException("Scenario name cannot be NULL");
	}
	auto raw_table = input.inputs[0].GetValue<string>();
	auto scenario_name = input.inputs[1].GetValue<string>();
	if (scenario_name.empty()) {
		throw InvalidInputException("Scenario name cannot be empty");
	}

	auto &host_catalog = ScenarioCatalog::ResolveHostCatalog(context);
	auto host_name = dc::Str(host_catalog.GetName());

	string cat_part, schema_part, table_part;
	ParseTableNameParts(raw_table, cat_part, schema_part, table_part);
	if (!cat_part.empty() && !StringUtil::CIEquals(cat_part, host_name)) {
		throw InvalidInputException("Catalog qualifier '%s' does not match host database '%s'", cat_part, host_name);
	}
	if (schema_part.empty()) {
		schema_part = scenario_compat::ResolveActiveSchema(context);
	}
	auto logical_name = ScenarioDelta::EncodeLogicalName(schema_part, table_part);

	// 1. Fast path: attached ScenarioCatalog for (scenario_name, host_catalog)
	if (auto attached = FindAttachedScenarioCatalog(context, scenario_name, host_name)) {
		return scenario_compat::MakeBaseTableRef(dc::Str(attached->GetName()), schema_part, table_part);
	}

	// 2. Unattached read-only path
	auto entry = ScenarioRegistry::Lookup(context, host_catalog, scenario_name);
	if (!entry) {
		if (StringUtil::CIEquals(scenario_name, "main")) {
			return scenario_compat::MakeBaseTableRef(host_name, schema_part, table_part);
		}
		if (ScenarioRegistry::Lookup(context, host_catalog, raw_table)) {
			throw InvalidInputException(
			    "Scenario '%s' not found (did you swap the arguments? scenario_table takes (table_name, scenario) "
			    "— try scenario_table('%s', '%s'))",
			    scenario_name, scenario_name, raw_table);
		}
		throw InvalidInputException("Scenario '%s' not found", scenario_name);
	}

	// Determine whether a materialized ancestor covers this logical table;
	// views are never materialized and fall through to base view rewriting.
	int64_t mat_base_id = -1;
	{
		auto current = make_uniq<ScenarioRegistryEntry>(*entry);
		while (current) {
			if (current->mode == "materialized") {
				mat_base_id = current->scenario_id;
				break;
			}
			if (current->parent_id < 0) {
				break;
			}
			current = ScenarioRegistry::LookupById(context, host_catalog, current->parent_id);
		}
	}
	bool has_mat = mat_base_id >= 0 && ScenarioDelta::TryGetMatTable(context, host_catalog, mat_base_id, logical_name);
	if (!has_mat) {
		optional_ptr<Catalog> base_catalog = &host_catalog;
		if (!entry->base_catalog.empty()) {
			base_catalog = Catalog::GetCatalogEntry(context, dc::Ident(entry->base_catalog));
		}
		if (base_catalog) {
			auto base_schema = base_catalog->GetSchema(context, dc::Ident(schema_part), OnEntryNotFound::RETURN_NULL);
			if (base_schema) {
				EntryLookupInfo lookup(CatalogType::TABLE_ENTRY, dc::EntryName(table_part));
				auto base_entry = base_schema->LookupEntry(base_catalog->GetCatalogTransaction(context), lookup);
				if (base_entry && base_entry->type == CatalogType::VIEW_ENTRY) {
					auto &view = base_entry->Cast<ViewCatalogEntry>();
					auto view_select = unique_ptr_cast<SQLStatement, SelectStatement>(view.GetQuery().Copy());
					RewriteToScenarioTable(context, host_catalog, scenario_name, schema_part, *view_select->node);
					auto subq = make_uniq<SubqueryRef>(std::move(view_select));
					subq->column_name_alias = view.aliases;
					return std::move(subq);
				}
			}
		}
	}

	auto target = ScenarioDiff::ResolveTarget(context, scenario_name, logical_name);
	auto merged_sql = ScenarioDiff::MergedRelationSQL(context, scenario_name, logical_name, target);
	// If the base table has VIRTUAL generated columns, recompute them in logical column order
	// because delta/pre/merged_sql only carry physical columns.
	optional_ptr<Catalog> base_catalog = &host_catalog;
	if (!entry->base_catalog.empty()) {
		base_catalog = Catalog::GetCatalogEntry(context, dc::Ident(entry->base_catalog));
	}
	optional_ptr<TableCatalogEntry> logical_base;
	if (base_catalog) {
		logical_base =
		    dc::GetEntry<TableCatalogEntry>(*base_catalog, context, schema_part, table_part, OnEntryNotFound::RETURN_NULL);
	}
	string select_list = ScenarioDiff::ColumnList(target.all_columns);
	if (logical_base) {
		bool has_generated = false;
		for (auto &col : logical_base->GetColumns().Logical()) {
			if (col.Generated()) {
				has_generated = true;
				break;
			}
		}
		if (has_generated) {
			string proj;
			for (auto &col : logical_base->GetColumns().Logical()) {
				if (!proj.empty()) {
					proj += ", ";
				}
				if (col.Generated() && scenario_compat::HasGeneratedExpression(col)) {
					proj += "CAST((" + col.GeneratedExpression().ToString() + ") AS " + col.Type().ToString() +
					        ") AS " + Q(dc::Str(col.Name()));
				} else {
					proj += Q(dc::Str(col.Name()));
				}
			}
			select_list = proj;
		}
	}
	string sql = "SELECT " + select_list + " FROM " + merged_sql;
	return ScenarioDiff::SQLToSubquery(context, sql);
}

//===----------------------------------------------------------------------===//
// scenario_compare(scenarios, query_sql)
//===----------------------------------------------------------------------===//

unique_ptr<TableRef> ScenarioCompareBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	if (input.inputs[0].IsNull()) {
		throw InvalidInputException("scenario_compare scenarios list cannot be NULL");
	}
	if (input.inputs[1].IsNull()) {
		throw InvalidInputException("scenario_compare query_sql cannot be NULL");
	}
	vector<string> scenarios;
	for (auto &elem : ListValue::GetChildren(input.inputs[0])) {
		if (elem.IsNull()) {
			throw InvalidInputException("Scenario name cannot be NULL");
		}
		auto name = elem.GetValue<string>();
		if (name.empty()) {
			throw InvalidInputException("Scenario name cannot be empty");
		}
		scenarios.push_back(std::move(name));
	}
	if (scenarios.empty()) {
		throw InvalidInputException("scenario_compare requires at least one scenario");
	}
	auto query_sql = input.inputs[1].GetValue<string>();
	if (query_sql.empty()) {
		throw InvalidInputException("scenario_compare query_sql cannot be empty");
	}

	auto statements = dc::ParseStatements(context, query_sql);
	if (statements.size() == 1 && statements[0]->type == StatementType::MULTI_STATEMENT) {
		throw InvalidInputException(
		    "scenario_compare query_sql cannot contain an unbounded dynamic PIVOT (DuckDB plans it as a "
		    "multi-statement); wrap the outer query in PIVOT (...) instead or specify explicit IN (...) values");
	}
	if (statements.size() != 1 || statements[0]->type != StatementType::SELECT_STATEMENT) {
		throw InvalidInputException("scenario_compare query_sql must be a single SELECT statement");
	}
	auto base_select = unique_ptr_cast<SQLStatement, SelectStatement>(std::move(statements[0]));

	auto &host_catalog = ScenarioCatalog::ResolveHostCatalog(context);
	for (const auto &s : scenarios) {
		if (!ScenarioExistsOrMain(context, host_catalog, s)) {
			throw InvalidInputException("Scenario '%s' not found", s);
		}
	}

	const string active_schema = scenario_compat::ResolveActiveSchema(context);
	string combined_sql;
	for (const auto &s : scenarios) {
		auto cloned = unique_ptr_cast<SQLStatement, SelectStatement>(base_select->Copy());
		RewriteToScenarioTable(context, host_catalog, s, active_schema, *cloned->node);
		if (!combined_sql.empty()) {
			combined_sql += " UNION ALL ";
		}
		combined_sql += "SELECT CAST(" + QL(s) + " AS VARCHAR) AS scenario, __anofox_cmp.* FROM (" +
		                cloned->ToString() + ") AS __anofox_cmp";
	}
	return ScenarioDiff::SQLToSubquery(context, combined_sql);
}

//===----------------------------------------------------------------------===//
// scenario_eval(scenario, query_sql)
//===----------------------------------------------------------------------===//

unique_ptr<TableRef> ScenarioEvalBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	if (input.inputs[0].IsNull()) {
		throw InvalidInputException("Scenario name cannot be NULL");
	}
	if (input.inputs[1].IsNull()) {
		throw InvalidInputException("scenario_eval query_sql cannot be NULL");
	}
	auto scenario_name = input.inputs[0].GetValue<string>();
	auto query_sql = input.inputs[1].GetValue<string>();
	if (scenario_name.empty()) {
		throw InvalidInputException("Scenario name cannot be empty");
	}
	if (query_sql.empty()) {
		throw InvalidInputException("scenario_eval query_sql cannot be empty");
	}

	auto &host_catalog = ScenarioCatalog::ResolveHostCatalog(context);
	if (!ScenarioExistsOrMain(context, host_catalog, scenario_name)) {
		throw InvalidInputException("Scenario '%s' not found", scenario_name);
	}

	auto statements = dc::ParseStatements(context, query_sql);
	if (statements.size() == 1 && statements[0]->type == StatementType::MULTI_STATEMENT) {
		throw InvalidInputException(
		    "scenario_eval query_sql cannot contain an unbounded dynamic PIVOT (DuckDB plans it as a "
		    "multi-statement); wrap the outer query in PIVOT (...) instead or specify explicit IN (...) values");
	}
	if (statements.size() != 1 || statements[0]->type != StatementType::SELECT_STATEMENT) {
		throw InvalidInputException("scenario_eval query_sql must be a single SELECT statement");
	}
	auto select_stmt = unique_ptr_cast<SQLStatement, SelectStatement>(std::move(statements[0]));
	RewriteToScenarioTable(context, host_catalog, scenario_name, scenario_compat::ResolveActiveSchema(context),
	                       *select_stmt->node);
	return make_uniq<SubqueryRef>(std::move(select_stmt));
}

//===----------------------------------------------------------------------===//
// scenario_what_if(dml_sql, query_sql, [compare := false])
//===----------------------------------------------------------------------===//

struct WhatIfColumn {
	string name;
	LogicalType type;
	bool is_generated = false;
	bool has_default = false;
	string default_sql = "NULL";
	string gen_expr_sql;
};

struct WhatIfTargetInfo {
	string key;
	string catalog_name;
	string effective_schema;
	string canonical_table;
	string initial_source_sql;
	bool is_file = false;
	bool has_generated = false;
	vector<WhatIfColumn> columns;

	optional_idx FindColumn(const string &col_name) const {
		for (idx_t i = 0; i < columns.size(); i++) {
			if (StringUtil::CIEquals(columns[i].name, col_name)) {
				return optional_idx(i);
			}
		}
		return optional_idx();
	}
};

//! DuckDB parses 2-part `cat.tbl` as (catalog="", schema="cat", table="tbl").
//! When `cat` is empty and `sch` is non-empty, if `sch` is not a schema in
//! `default_db` and is an attached catalog, promote it to (catalog=sch, schema=DEFAULT_SCHEMA).
void NormalizeTwoPartCatalogRef(ClientContext &context, const string &default_db, string &cat, string &sch) {
	if (!cat.empty() || sch.empty()) {
		return;
	}
	if (auto def_cat = Catalog::GetCatalogEntry(context, dc::Ident(default_db))) {
		if (def_cat->GetSchema(context, dc::Ident(sch), OnEntryNotFound::RETURN_NULL)) {
			return;
		}
	}
	if (Catalog::GetCatalogEntry(context, dc::Ident(sch))) {
		cat = sch;
		sch = DEFAULT_SCHEMA;
	}
}

string MakeWhatIfTargetKey(const string &catalog_norm, const string &schema_name, const string &table_name,
                           bool is_file) {
	if (is_file) {
		return StringUtil::Lower(catalog_norm) + "\n" + StringUtil::Lower(table_name);
	}
	auto logical = ScenarioDelta::EncodeLogicalName(schema_name.empty() ? DEFAULT_SCHEMA : schema_name, table_name);
	return StringUtil::Lower(catalog_norm) + "\n" + StringUtil::Lower(logical);
}

WhatIfTargetInfo ResolveWhatIfTarget(ClientContext &context, const string &default_db, const string &active_schema,
                                     const string &raw_catalog, const string &raw_schema, const string &raw_table) {
	WhatIfTargetInfo info;
	string eff_catalog = raw_catalog;
	string eff_schema = raw_schema;
	NormalizeTwoPartCatalogRef(context, default_db, eff_catalog, eff_schema);
	const string lookup_catalog = eff_catalog.empty() ? default_db : eff_catalog;
	const string key_catalog =
	    (eff_catalog.empty() || StringUtil::CIEquals(eff_catalog, default_db)) ? string() : eff_catalog;
	const string lookup_schema = eff_schema.empty() ? active_schema : eff_schema;

	optional_ptr<CatalogEntry> found_entry;
	auto cat_ptr = Catalog::GetCatalogEntry(context, dc::Ident(lookup_catalog));
	if (cat_ptr) {
		auto sch_ptr = cat_ptr->GetSchema(context, dc::Ident(lookup_schema), OnEntryNotFound::RETURN_NULL);
		if (sch_ptr) {
			EntryLookupInfo lookup(CatalogType::TABLE_ENTRY, dc::EntryName(raw_table));
			found_entry = sch_ptr->LookupEntry(cat_ptr->GetCatalogTransaction(context), lookup);
		}
	}

	if (found_entry && found_entry->type == CatalogType::TABLE_ENTRY) {
		auto &tbl = found_entry->Cast<TableCatalogEntry>();
		info.catalog_name = eff_catalog.empty() ? dc::Str(cat_ptr->GetName()) : eff_catalog;
		info.effective_schema = dc::Str(tbl.ParentSchema().name);
		info.canonical_table = dc::Str(tbl.name);
		info.is_file = false;
		info.initial_source_sql =
		    Q(dc::Str(cat_ptr->GetName())) + "." + Q(info.effective_schema) + "." + Q(info.canonical_table);
		info.key = MakeWhatIfTargetKey(key_catalog, info.effective_schema, info.canonical_table, false);
		for (auto &col : tbl.GetColumns().Logical()) {
			WhatIfColumn wcol;
			wcol.name = dc::Str(col.Name());
			wcol.type = col.Type();
			wcol.is_generated = col.Generated();
			if (wcol.is_generated) {
				info.has_generated = true;
				if (scenario_compat::HasGeneratedExpression(col)) {
					wcol.gen_expr_sql = col.GeneratedExpression().ToString();
				}
			} else if (col.HasDefaultValue()) {
				wcol.has_default = true;
				wcol.default_sql = col.DefaultValue().ToString();
			}
			info.columns.push_back(std::move(wcol));
		}
		return info;
	}

	if (found_entry && found_entry->type == CatalogType::VIEW_ENTRY) {
		info.catalog_name = eff_catalog.empty() ? dc::Str(cat_ptr->GetName()) : eff_catalog;
		info.effective_schema = dc::Str(found_entry->ParentSchema().name);
		info.canonical_table = dc::Str(found_entry->name);
		info.is_file = false;
		info.initial_source_sql =
		    Q(dc::Str(cat_ptr->GetName())) + "." + Q(info.effective_schema) + "." + Q(info.canonical_table);
		info.key = MakeWhatIfTargetKey(key_catalog, info.effective_schema, info.canonical_table, false);
	} else if (eff_catalog.empty() && (eff_schema.empty() || StringUtil::CIEquals(eff_schema, DEFAULT_SCHEMA)) &&
	           LooksLikeFilePath(raw_table)) {
		info.catalog_name.clear();
		info.effective_schema.clear();
		info.canonical_table = raw_table;
		info.is_file = true;
		info.initial_source_sql = QL(raw_table);
		info.key = MakeWhatIfTargetKey("", "", raw_table, true);
	} else {
		info.catalog_name = eff_catalog;
		info.effective_schema = lookup_schema;
		info.canonical_table = raw_table;
		info.is_file = false;
		info.initial_source_sql = (eff_catalog.empty() ? "" : Q(eff_catalog) + ".") +
		                          (eff_schema.empty() ? "" : Q(eff_schema) + ".") + Q(raw_table);
		info.key = MakeWhatIfTargetKey(key_catalog, info.effective_schema, info.canonical_table, false);
	}

	string probe_sql = "SELECT * FROM " + info.initial_source_sql + " LIMIT 0";
	auto probe_stmts = dc::ParseStatements(context, probe_sql);
	auto binder = Binder::CreateBinder(context);
	auto bound = binder->Bind(*probe_stmts[0]);
	for (idx_t i = 0; i < bound.names.size(); i++) {
		WhatIfColumn wcol;
		wcol.name = dc::Str(bound.names[i]);
		wcol.type = bound.types[i];
		info.columns.push_back(std::move(wcol));
	}
	return info;
}

//! Normalize qualified ColumnRefExpressions targeting the DML table
//! (cat.schema.tbl.col, schema.tbl.col, or tbl.col under an alias) to
//! <effective_alias>.<col> so expressions bind against the chained CTE alias.
void NormalizeTargetColumnRefs(ParsedExpression &expr, const string &target_catalog, const string &target_schema,
                               const string &target_table, const string &effective_alias) {
	if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto &col_ref = expr.Cast<ColumnRefExpression>();
		auto &cols = scenario_compat::ColumnNamesMutable(col_ref);
		const string eff_schema = target_schema.empty() ? DEFAULT_SCHEMA : target_schema;
		if (cols.size() == 2) {
			auto q0 = dc::Str(cols[0]);
			if (StringUtil::CIEquals(q0, target_table) || StringUtil::CIEquals(q0, effective_alias)) {
				cols[0] = dc::Ident(effective_alias);
			}
		} else if (cols.size() == 3) {
			auto q0 = dc::Str(cols[0]);
			auto q1 = dc::Str(cols[1]);
			if (StringUtil::CIEquals(q0, eff_schema) && StringUtil::CIEquals(q1, target_table)) {
				auto col_leaf = std::move(cols[2]);
				cols.clear();
				cols.push_back(dc::Ident(effective_alias));
				cols.push_back(std::move(col_leaf));
			}
		} else if (cols.size() == 4) {
			auto q0 = dc::Str(cols[0]);
			auto q1 = dc::Str(cols[1]);
			auto q2 = dc::Str(cols[2]);
			if ((target_catalog.empty() || StringUtil::CIEquals(q0, target_catalog)) &&
			    StringUtil::CIEquals(q1, eff_schema) && StringUtil::CIEquals(q2, target_table)) {
				auto col_leaf = std::move(cols[3]);
				cols.clear();
				cols.push_back(dc::Ident(effective_alias));
				cols.push_back(std::move(col_leaf));
			}
		}
		return;
	}
	ParsedExpressionIterator::EnumerateChildren(expr, [&](ParsedExpression &child) {
		NormalizeTargetColumnRefs(child, target_catalog, target_schema, target_table, effective_alias);
	});
}

unique_ptr<ParsedExpression> ParseSingleExpression(const string &expr_sql) {
	auto list = dc::ParseExpressionListBuiltin(expr_sql);
	if (list.size() != 1) {
		throw InternalException("anofox_scenario: expected single expression for default value '%s'", expr_sql);
	}
	return std::move(list[0]);
}

string FormatCteList(const vector<pair<string, string>> &cte_defs) {
	string sql;
	for (idx_t i = 0; i < cte_defs.size(); i++) {
		if (i > 0) {
			sql += ", ";
		}
		sql += Q(cte_defs[i].first) + " AS (" + cte_defs[i].second + ")";
	}
	return sql;
}

bool StartsWithTruncateKeyword(const string &sql) {
	idx_t i = 0;
	while (i < sql.size()) {
		while (i < sql.size() && StringUtil::CharacterIsSpace(sql[i])) {
			i++;
		}
		if (i + 1 < sql.size() && sql[i] == '-' && sql[i + 1] == '-') {
			i += 2;
			while (i < sql.size() && sql[i] != '\n') {
				i++;
			}
			continue;
		}
		if (i + 1 < sql.size() && sql[i] == '/' && sql[i + 1] == '*') {
			i += 2;
			while (i + 1 < sql.size() && !(sql[i] == '*' && sql[i + 1] == '/')) {
				i++;
			}
			i = (i + 1 < sql.size()) ? i + 2 : sql.size();
			continue;
		}
		break;
	}
	idx_t start = i;
	while (i < sql.size() && (StringUtil::CharacterIsAlpha(sql[i]) || sql[i] == '_')) {
		i++;
	}
	return StringUtil::CIEquals(sql.substr(start, i - start), "TRUNCATE");
}

bool MacroBodyTouchesWhatIfTarget(ClientContext &context, const string &lookup_db, const string &lookup_schema,
                                  const string &macro_name, bool is_table_fn,
                                  const unordered_map<string, string> &current_cte, const string &default_db,
                                  const string &active_schema, case_insensitive_set_t &visited_macros) {
	auto visit_key = (is_table_fn ? "T:" : "S:") + lookup_db + "." + lookup_schema + "." + macro_name;
	if (!visited_macros.insert(visit_key).second) {
		return false;
	}
	auto cat_ptr = Catalog::GetCatalogEntry(context, dc::Ident(lookup_db));
	if (!cat_ptr) {
		return false;
	}
	auto sch_ptr = cat_ptr->GetSchema(context, dc::Ident(lookup_schema), OnEntryNotFound::RETURN_NULL);
	if (!sch_ptr) {
		return false;
	}
	auto entry_type = is_table_fn ? CatalogType::TABLE_MACRO_ENTRY : CatalogType::MACRO_ENTRY;
	EntryLookupInfo lookup(entry_type, dc::EntryName(macro_name));
	auto entry = sch_ptr->LookupEntry(cat_ptr->GetCatalogTransaction(context), lookup);
	if (!entry || entry->type != entry_type) {
		return false;
	}
	auto info = entry->GetInfo();
	auto &macro_info = info->Cast<CreateMacroInfo>();
	bool touches = false;
	auto check_ref = [&](unique_ptr<TableRef> &ref, const vector<case_insensitive_set_t> &cte_stack) {
		auto &base_ref = ref->Cast<BaseTableRef>();
		auto target = scenario_compat::RefTarget(base_ref);
		string cat = target[0];
		string sch = target[1];
		if (cat.empty() && sch.empty() && IsInCteScope(cte_stack, target[2])) {
			return;
		}
		NormalizeTwoPartCatalogRef(context, default_db, cat, sch);
		const string key_cat = (cat.empty() || StringUtil::CIEquals(cat, default_db)) ? string() : cat;
		auto eff_sch = sch.empty() ? active_schema : sch;
		if (current_cte.count(MakeWhatIfTargetKey(key_cat, eff_sch, target[2], false)) > 0) {
			touches = true;
		}
	};
	auto check_fn = [&](unique_ptr<ParsedExpression> &fn_expr, bool nested_is_table) {
		auto &call = fn_expr->Cast<FunctionExpression>();
		auto target = scenario_compat::RefTarget(call);
		auto next_db = target[0].empty() ? lookup_db : target[0];
		auto next_sch = target[1].empty() ? lookup_schema : target[1];
		if (MacroBodyTouchesWhatIfTarget(context, next_db, next_sch, target[2], nested_is_table, current_cte,
		                                 default_db, active_schema, visited_macros)) {
			touches = true;
		}
	};
	vector<case_insensitive_set_t> empty_stack;
	for (auto &fn : macro_info.macros) {
		if (touches) {
			break;
		}
		if (fn->type == MacroType::SCALAR_MACRO) {
			auto expr_copy = fn->Cast<ScalarMacroFunction>().expression->Copy();
			RewriteExpressionWithFn(expr_copy, empty_stack, check_ref, check_fn, false);
		} else if (fn->type == MacroType::TABLE_MACRO) {
			auto &qnode = fn->Cast<TableMacroFunction>().query_node;
			if (qnode) {
				auto node_copy = qnode->Copy();
				RewriteQueryTableRefs(*node_copy, check_ref, check_fn);
			}
		}
	}
	return touches;
}

void RewriteToWhatIfCtes(ClientContext &context, const string &default_db, const string &active_schema,
                         const unordered_map<string, string> &current_cte, QueryNode &node,
                         case_insensitive_set_t &visited_views, bool &rewrote_any,
                         const string &cte_prefix_sql = string()) {
	auto on_fn = [&](unique_ptr<ParsedExpression> &expr, bool is_table_fn) {
		auto &call = expr->Cast<FunctionExpression>();
		auto target = scenario_compat::RefTarget(call);
		auto lookup_db = target[0].empty() ? default_db : target[0];
		auto lookup_sch = target[1].empty() ? active_schema : target[1];
		case_insensitive_set_t visited_macros;
		if (MacroBodyTouchesWhatIfTarget(context, lookup_db, lookup_sch, target[2], is_table_fn, current_cte,
		                                 default_db, active_schema, visited_macros)) {
			throw InvalidInputException(
			    "WHAT IF cannot propagate mutations into macro '%s'; inline the macro expression or use a "
			    "persistent scenario (CREATE SCENARIO) instead",
			    target[2]);
		}
	};
	RewriteQueryTableRefs(
	    node,
	    [&](unique_ptr<TableRef> &ref, const vector<case_insensitive_set_t> &cte_stack) {
		    auto &base_ref = ref->Cast<BaseTableRef>();
		    auto target = scenario_compat::RefTarget(base_ref);
		    string cat = target[0];
		    string sch = target[1];
		    const auto &tbl = target[2];

		    if (cat.empty() && sch.empty() && IsInCteScope(cte_stack, tbl)) {
			    return;
		    }
		    NormalizeTwoPartCatalogRef(context, default_db, cat, sch);
		    const string key_cat = (cat.empty() || StringUtil::CIEquals(cat, default_db)) ? string() : cat;
		    auto it = current_cte.find(MakeWhatIfTargetKey(key_cat, sch.empty() ? active_schema : sch, tbl, false));
		    if (it == current_cte.end() && key_cat.empty() && sch.empty()) {
			    it = current_cte.find(MakeWhatIfTargetKey("", "", tbl, true));
		    }
		    if (it != current_cte.end()) {
			    if (base_ref.at_clause) {
				    throw InvalidInputException("AT (VERSION | TIMESTAMP => ...) cannot be combined with WHAT IF on '%s'",
				                                tbl);
			    }
			    if (base_ref.alias.empty()) {
				    base_ref.alias = dc::Ident(tbl);
			    }
			    scenario_compat::SetBaseTableTarget(base_ref, "", "", it->second);
			    rewrote_any = true;
			    return;
		    }
		    // Not directly modified: check if it is a view whose definition reads a modified table (P1-3)
		    auto lookup_db = cat.empty() ? default_db : cat;
		    auto lookup_sch = sch.empty() ? active_schema : sch;
		    auto cat_ptr = Catalog::GetCatalogEntry(context, dc::Ident(lookup_db));
		    if (!cat_ptr) {
			    return;
		    }
		    auto sch_ptr = cat_ptr->GetSchema(context, dc::Ident(lookup_sch), OnEntryNotFound::RETURN_NULL);
		    if (!sch_ptr) {
			    return;
		    }
		    EntryLookupInfo lookup(CatalogType::TABLE_ENTRY, dc::EntryName(tbl));
		    auto entry = sch_ptr->LookupEntry(cat_ptr->GetCatalogTransaction(context), lookup);
		    if (!entry || entry->type != CatalogType::VIEW_ENTRY) {
			    return;
		    }
		    auto view_key = lookup_db + "." + lookup_sch + "." + tbl;
		    if (visited_views.count(view_key) > 0) {
			    return;
		    }
		    visited_views.insert(view_key);
		    auto &view = entry->Cast<ViewCatalogEntry>();
		    auto view_select = unique_ptr_cast<SQLStatement, SelectStatement>(view.GetQuery().Copy());
		    bool child_rewrote = false;
		    RewriteToWhatIfCtes(context, default_db, lookup_sch, current_cte, *view_select->node, visited_views,
		                        child_rewrote, cte_prefix_sql);
		    visited_views.erase(view_key);
		    if (child_rewrote) {
			    auto subq = make_uniq<SubqueryRef>(std::move(view_select));
			    scenario_compat::CopyTableRefProperties(base_ref, *subq);
			    if (subq->alias.empty()) {
				    subq->alias = dc::Ident(tbl);
			    }
			    if (subq->column_name_alias.empty() && !view.aliases.empty()) {
				    subq->column_name_alias = view.aliases;
			    }
			    ref = std::move(subq);
			    rewrote_any = true;
		    }
	    },
	    on_fn);
}

void RewriteExpressionToWhatIfCtes(ClientContext &context, const string &default_db, const string &active_schema,
                                   const unordered_map<string, string> &current_cte,
                                   unique_ptr<ParsedExpression> &expr) {
	vector<case_insensitive_set_t> empty_stack;
	RewriteExpressionWithFn(expr, empty_stack,
	                  [&](unique_ptr<TableRef> &ref, const vector<case_insensitive_set_t> &cte_stack) {
		                  auto &base_ref = ref->Cast<BaseTableRef>();
		                  auto target = scenario_compat::RefTarget(base_ref);
		                  string cat = target[0];
		                  string sch = target[1];
		                  const auto &tbl = target[2];
		                  if (cat.empty() && sch.empty() && IsInCteScope(cte_stack, tbl)) {
			                  return;
		                  }
		                  NormalizeTwoPartCatalogRef(context, default_db, cat, sch);
		                  const string key_cat =
		                      (cat.empty() || StringUtil::CIEquals(cat, default_db)) ? string() : cat;
		                  auto it = current_cte.find(
		                      MakeWhatIfTargetKey(key_cat, sch.empty() ? active_schema : sch, tbl, false));
		                  if (it == current_cte.end() && key_cat.empty() && sch.empty()) {
			                  it = current_cte.find(MakeWhatIfTargetKey("", "", tbl, true));
		                  }
		                  if (it == current_cte.end()) {
			                  return;
		                  }
		                  if (base_ref.at_clause) {
			                  throw InvalidInputException(
			                      "AT (VERSION | TIMESTAMP => ...) cannot be combined with WHAT IF on '%s'", tbl);
		                  }
		                  if (base_ref.alias.empty()) {
			                  base_ref.alias = dc::Ident(tbl);
		                  }
		                  scenario_compat::SetBaseTableTarget(base_ref, "", "", it->second);
	                  },
	                  nullptr, false);
}

unique_ptr<TableRef> ScenarioWhatIfBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	if (input.inputs[0].IsNull()) {
		throw InvalidInputException("scenario_what_if dml_sql cannot be NULL");
	}
	if (input.inputs[1].IsNull()) {
		throw InvalidInputException("scenario_what_if query_sql cannot be NULL");
	}
	auto dml_sql = input.inputs[0].GetValue<string>();
	auto query_sql = input.inputs[1].GetValue<string>();
	if (dml_sql.empty()) {
		throw InvalidInputException("scenario_what_if dml_sql cannot be empty");
	}
	if (query_sql.empty()) {
		throw InvalidInputException("scenario_what_if query_sql cannot be empty");
	}
	bool compare = false;
	if (auto *compare_val = dc::FindNamedParameter(input.named_parameters, "compare")) {
		if (!compare_val->IsNull()) {
			compare = compare_val->GetValue<bool>();
		}
	}

	auto dml_stmts = dc::ParseStatements(context, dml_sql);
	if (dml_stmts.empty()) {
		throw InvalidInputException("scenario_what_if dml_sql must contain at least one DML statement");
	}
	auto query_stmts = dc::ParseStatements(context, query_sql);
	if (query_stmts.size() == 1 && query_stmts[0]->type == StatementType::MULTI_STATEMENT) {
		throw InvalidInputException(
		    "scenario_what_if query_sql cannot contain an unbounded dynamic PIVOT (DuckDB plans it as a "
		    "multi-statement); wrap the outer query in PIVOT (...) instead or specify explicit IN (...) values");
	}
	if (query_stmts.size() != 1 || query_stmts[0]->type != StatementType::SELECT_STATEMENT) {
		throw InvalidInputException("scenario_what_if query_sql must be a single SELECT statement");
	}
	auto orig_query = unique_ptr_cast<SQLStatement, SelectStatement>(std::move(query_stmts[0]));

	string default_db = scenario_compat::ResolveActiveCatalog(context);
	if (default_db.empty()) {
		default_db = dc::Str(DatabaseManager::GetDefaultDatabase(context));
	}
	const string active_schema = scenario_compat::ResolveActiveSchema(context);
	unordered_map<string, WhatIfTargetInfo> target_cache;
	unordered_map<string, string> current_cte;
	vector<pair<string, string>> cte_defs;

	auto get_or_resolve_target = [&](const string &raw_cat, const string &raw_sch,
	                                 const string &raw_tbl) -> const WhatIfTargetInfo & {
		string cat = raw_cat;
		string sch = raw_sch;
		NormalizeTwoPartCatalogRef(context, default_db, cat, sch);
		const string key_cat = (cat.empty() || StringUtil::CIEquals(cat, default_db)) ? string() : cat;
		const string norm_key = MakeWhatIfTargetKey(key_cat, sch.empty() ? active_schema : sch, raw_tbl, false);
		auto it = target_cache.find(norm_key);
		if (it != target_cache.end()) {
			return it->second;
		}
		const string file_key = MakeWhatIfTargetKey("", "", raw_tbl, true);
		if (key_cat.empty() && (sch.empty() || StringUtil::CIEquals(sch, DEFAULT_SCHEMA))) {
			auto fit = target_cache.find(file_key);
			if (fit != target_cache.end()) {
				return fit->second;
			}
		}
		auto resolved = ResolveWhatIfTarget(context, default_db, active_schema, cat, sch, raw_tbl);
		auto &stored = target_cache[resolved.key] = std::move(resolved);
		return stored;
	};

	auto current_source = [&](const WhatIfTargetInfo &target) -> string {
		auto it = current_cte.find(target.key);
		if (it != current_cte.end()) {
			return Q(it->second);
		}
		return target.initial_source_sql;
	};

	for (auto &stmt : dml_stmts) {
		switch (stmt->type) {
		case StatementType::DELETE_STATEMENT: {
			if (StartsWithTruncateKeyword(stmt->query)) {
				throw InvalidInputException(
				    "WHAT IF does not support TRUNCATE; use DELETE FROM <table> or a persistent scenario "
				    "(CREATE SCENARIO) instead");
			}
			auto &del_stmt = stmt->Cast<DeleteStatement>();
			if (scenario_compat::HasDmlCteMap(del_stmt)) {
				throw InvalidInputException(
				    "WHAT IF does not support WITH CTEs attached to DML statements; use a persistent scenario "
				    "(CREATE SCENARIO) instead");
			}
			auto &del = scenario_compat::DmlNodeMutable(del_stmt);
			if (!del.using_clauses.empty()) {
				throw InvalidInputException(
				    "WHAT IF does not support DELETE ... USING; use a persistent scenario (CREATE SCENARIO) instead");
			}
			if (!del.returning_list.empty()) {
				throw InvalidInputException(
				    "WHAT IF does not support RETURNING clauses; use a persistent scenario (CREATE SCENARIO) instead");
			}
			if (!del.table || del.table->type != TableReferenceType::BASE_TABLE) {
				throw InvalidInputException(
				    "WHAT IF only supports DELETE on a base table; use a persistent scenario (CREATE SCENARIO) instead");
			}
			auto &tbl_ref = del.table->Cast<BaseTableRef>();
			if (tbl_ref.at_clause) {
				throw InvalidInputException(
				    "WHAT IF does not support AT clauses on DML target tables; use a persistent scenario "
				    "(CREATE SCENARIO) instead");
			}
			auto ref_target = scenario_compat::RefTarget(tbl_ref);
			const auto &target = get_or_resolve_target(ref_target[0], ref_target[1], ref_target[2]);
			const string eff_alias = tbl_ref.alias.empty() ? target.canonical_table : dc::Str(tbl_ref.alias);
			const string prev_src = current_source(target);

			string cte_sql;
			if (!del.condition) {
				cte_sql = "SELECT * FROM " + prev_src + " AS " + Q(eff_alias) + " WHERE false";
			} else {
				auto cond = del.condition->Copy();
				NormalizeTargetColumnRefs(*cond, target.catalog_name, target.effective_schema, target.canonical_table,
				                          eff_alias);
				RewriteExpressionToWhatIfCtes(context, default_db, active_schema, current_cte, cond);
				cte_sql = "SELECT * FROM " + prev_src + " AS " + Q(eff_alias) + " WHERE NOT COALESCE((" +
				          cond->ToString() + "), false)";
			}
			string cte_name = "__anofox_wif_" + to_string(cte_defs.size());
			cte_defs.emplace_back(cte_name, std::move(cte_sql));
			current_cte[target.key] = cte_name;
			break;
		}
		case StatementType::UPDATE_STATEMENT: {
			auto &upd_stmt = stmt->Cast<UpdateStatement>();
			if (scenario_compat::HasDmlCteMap(upd_stmt)) {
				throw InvalidInputException(
				    "WHAT IF does not support WITH CTEs attached to DML statements; use a persistent scenario "
				    "(CREATE SCENARIO) instead");
			}
			auto &upd = scenario_compat::DmlNodeMutable(upd_stmt);
			if (upd.from_table) {
				throw InvalidInputException(
				    "WHAT IF does not support UPDATE ... FROM; use a persistent scenario (CREATE SCENARIO) instead");
			}
			if (!upd.returning_list.empty()) {
				throw InvalidInputException(
				    "WHAT IF does not support RETURNING clauses; use a persistent scenario (CREATE SCENARIO) instead");
			}
			if (!upd.table || upd.table->type != TableReferenceType::BASE_TABLE) {
				throw InvalidInputException(
				    "WHAT IF only supports UPDATE on a base table; use a persistent scenario (CREATE SCENARIO) instead");
			}
			auto &tbl_ref = upd.table->Cast<BaseTableRef>();
			if (tbl_ref.at_clause) {
				throw InvalidInputException(
				    "WHAT IF does not support AT clauses on DML target tables; use a persistent scenario "
				    "(CREATE SCENARIO) instead");
			}
			if (!upd.set_info || upd.set_info->columns.size() != upd.set_info->expressions.size()) {
				throw InvalidInputException(
				    "WHAT IF does not support tuple assignments in UPDATE; use a persistent scenario "
				    "(CREATE SCENARIO) instead");
			}

			auto ref_target = scenario_compat::RefTarget(tbl_ref);
			const auto &target = get_or_resolve_target(ref_target[0], ref_target[1], ref_target[2]);
			const string eff_alias = tbl_ref.alias.empty() ? target.canonical_table : dc::Str(tbl_ref.alias);
			const string prev_src = current_source(target);

			auto set_cols = scenario_compat::UpdateColumnsStr(*upd.set_info);
			unordered_map<idx_t, string> updated_expr_sql;
			for (idx_t i = 0; i < set_cols.size(); i++) {
				auto col_idx = target.FindColumn(set_cols[i]);
				if (!col_idx.IsValid()) {
					throw InvalidInputException("Column '%s' does not exist in table '%s'", set_cols[i],
					                            target.canonical_table);
				}
				const auto &col = target.columns[col_idx.GetIndex()];
				if (col.is_generated) {
					throw InvalidInputException("WHAT IF cannot update generated column '%s'", col.name);
				}
				if (updated_expr_sql.count(col_idx.GetIndex())) {
					throw InvalidInputException("Column '%s' specified multiple times in UPDATE SET", col.name);
				}
				auto &rhs = upd.set_info->expressions[i];
				if (rhs->GetExpressionClass() == ExpressionClass::DEFAULT) {
					updated_expr_sql[col_idx.GetIndex()] = col.has_default ? ("(" + col.default_sql + ")") : "NULL";
				} else {
					auto expr_copy = rhs->Copy();
					NormalizeTargetColumnRefs(*expr_copy, target.catalog_name, target.effective_schema,
					                          target.canonical_table, eff_alias);
					RewriteExpressionToWhatIfCtes(context, default_db, active_schema, current_cte, expr_copy);
					updated_expr_sql[col_idx.GetIndex()] = expr_copy->ToString();
				}
			}

			bool has_cond = upd.set_info->condition != nullptr;
			string cond_sql;
			if (has_cond) {
				auto cond_copy = upd.set_info->condition->Copy();
				NormalizeTargetColumnRefs(*cond_copy, target.catalog_name, target.effective_schema,
				                          target.canonical_table, eff_alias);
				RewriteExpressionToWhatIfCtes(context, default_db, active_schema, current_cte, cond_copy);
				cond_sql = cond_copy->ToString();
			}

			string non_gen_proj;
			for (idx_t i = 0; i < target.columns.size(); i++) {
				const auto &col = target.columns[i];
				if (col.is_generated) {
					continue;
				}
				if (!non_gen_proj.empty()) {
					non_gen_proj += ", ";
				}
				auto it = updated_expr_sql.find(i);
				if (it == updated_expr_sql.end()) {
					non_gen_proj += Q(eff_alias) + "." + Q(col.name) + " AS " + Q(col.name);
				} else if (!has_cond) {
					non_gen_proj += "CAST((" + it->second + ") AS " + col.type.ToString() + ") AS " + Q(col.name);
				} else {
					non_gen_proj += "CASE WHEN COALESCE((" + cond_sql + "), false) THEN CAST((" + it->second +
					                ") AS " + col.type.ToString() + ") ELSE " + Q(eff_alias) + "." + Q(col.name) +
					                " END AS " + Q(col.name);
				}
			}

			string cte_sql;
			if (!target.has_generated) {
				cte_sql = "SELECT " + non_gen_proj + " FROM " + prev_src + " AS " + Q(eff_alias);
			} else {
				string outer_proj;
				for (const auto &col : target.columns) {
					if (!outer_proj.empty()) {
						outer_proj += ", ";
					}
					if (col.is_generated) {
						outer_proj +=
						    "CAST((" + col.gen_expr_sql + ") AS " + col.type.ToString() + ") AS " + Q(col.name);
					} else {
						outer_proj += Q(col.name);
					}
				}
				cte_sql = "SELECT " + outer_proj + " FROM (SELECT " + non_gen_proj + " FROM " + prev_src + " AS " +
				          Q(eff_alias) + ") AS __anofox_gen_src";
			}
			string cte_name = "__anofox_wif_" + to_string(cte_defs.size());
			cte_defs.emplace_back(cte_name, std::move(cte_sql));
			current_cte[target.key] = cte_name;
			break;
		}
		case StatementType::INSERT_STATEMENT: {
			auto &ins_stmt = stmt->Cast<InsertStatement>();
			if (scenario_compat::HasDmlCteMap(ins_stmt)) {
				throw InvalidInputException(
				    "WHAT IF does not support WITH CTEs attached to DML statements; use a persistent scenario "
				    "(CREATE SCENARIO) instead");
			}
			const auto &ins = dc::DmlNode(ins_stmt);
			if (ins.on_conflict_info) {
				throw InvalidInputException(
				    "WHAT IF does not support INSERT ... ON CONFLICT / OR REPLACE / OR IGNORE; use a persistent "
				    "scenario (CREATE SCENARIO) instead");
			}
			if (!ins.returning_list.empty()) {
				throw InvalidInputException(
				    "WHAT IF does not support RETURNING clauses; use a persistent scenario (CREATE SCENARIO) instead");
			}
			if (ins.default_values) {
				throw InvalidInputException(
				    "WHAT IF does not support INSERT ... DEFAULT VALUES; use a persistent scenario (CREATE SCENARIO) "
				    "instead");
			}
			if (scenario_compat::InsertIsByName(ins)) {
				throw InvalidInputException(
				    "WHAT IF does not support INSERT ... BY NAME; use a persistent scenario (CREATE SCENARIO) instead");
			}
			if (!ins.select_statement) {
				throw InvalidInputException(
				    "WHAT IF requires a VALUES or SELECT source for INSERT; use a persistent scenario "
				    "(CREATE SCENARIO) instead");
			}

			auto ast_target = dc::AstTarget(ins);
			const auto &target = get_or_resolve_target(ast_target[0], ast_target[1], ast_target[2]);
			const string prev_src = current_source(target);

			auto explicit_cols = scenario_compat::InsertColumnsStr(ins);
			vector<idx_t> target_col_indices;
			unordered_map<idx_t, idx_t> pos_by_col_idx;
			if (explicit_cols.empty()) {
				for (idx_t i = 0; i < target.columns.size(); i++) {
					if (!target.columns[i].is_generated) {
						pos_by_col_idx[i] = target_col_indices.size();
						target_col_indices.push_back(i);
					}
				}
			} else {
				for (const auto &cname : explicit_cols) {
					auto col_idx = target.FindColumn(cname);
					if (!col_idx.IsValid()) {
						throw InvalidInputException("Column '%s' does not exist in table '%s'", cname,
						                            target.canonical_table);
					}
					if (target.columns[col_idx.GetIndex()].is_generated) {
						throw InvalidInputException("WHAT IF cannot insert into generated column '%s'",
						                            target.columns[col_idx.GetIndex()].name);
					}
					if (pos_by_col_idx.count(col_idx.GetIndex())) {
						throw InvalidInputException("Column '%s' specified more than once in INSERT",
						                            target.columns[col_idx.GetIndex()].name);
					}
					pos_by_col_idx[col_idx.GetIndex()] = target_col_indices.size();
					target_col_indices.push_back(col_idx.GetIndex());
				}
			}

			auto cloned_src = unique_ptr_cast<SQLStatement, SelectStatement>(ins.select_statement->Copy());
			bool is_values = (ins.GetValuesList() != nullptr);
			if (is_values) {
				auto &sel = cloned_src->node->Cast<SelectNode>();
				auto &el = sel.from_table->Cast<ExpressionListRef>();
				for (auto &row : el.values) {
					if (row.size() != target_col_indices.size()) {
						throw InvalidInputException("INSERT into '%s': expected %llu columns, got %llu",
						                            target.canonical_table, target_col_indices.size(), row.size());
					}
					for (idx_t j = 0; j < row.size(); j++) {
						if (row[j]->GetExpressionClass() == ExpressionClass::DEFAULT) {
							const auto &col = target.columns[target_col_indices[j]];
							row[j] = ParseSingleExpression(col.has_default ? col.default_sql : "NULL");
						} else {
							RewriteExpressionToWhatIfCtes(context, default_db, active_schema, current_cte, row[j]);
						}
					}
				}
			} else {
				case_insensitive_set_t visited_views;
				bool rewrote_any = false;
				RewriteToWhatIfCtes(context, default_db, active_schema, current_cte, *cloned_src->node, visited_views,
				                    rewrote_any);
				string chk_sql;
				if (!cte_defs.empty()) {
					chk_sql = "WITH " + FormatCteList(cte_defs) + " ";
				}
				chk_sql += "SELECT * FROM (" + cloned_src->ToString() + ") AS __anofox_ins_chk LIMIT 0";
				auto chk_stmts = dc::ParseStatements(context, chk_sql);
				auto chk_binder = Binder::CreateBinder(context);
				auto bound = chk_binder->Bind(*chk_stmts[0]);
				if (bound.types.size() != target_col_indices.size()) {
					throw InvalidInputException("INSERT into '%s': expected %llu columns, got %llu",
					                            target.canonical_table, target_col_indices.size(), bound.types.size());
				}
			}

			string alias_cols;
			for (idx_t j = 0; j < target_col_indices.size(); j++) {
				if (j > 0) {
					alias_cols += ", ";
				}
				alias_cols += "__c" + to_string(j);
			}
			string non_gen_proj;
			for (idx_t i = 0; i < target.columns.size(); i++) {
				const auto &col = target.columns[i];
				if (col.is_generated) {
					continue;
				}
				if (!non_gen_proj.empty()) {
					non_gen_proj += ", ";
				}
				auto pos_it = pos_by_col_idx.find(i);
				if (pos_it != pos_by_col_idx.end()) {
					non_gen_proj += "CAST(__c" + to_string(pos_it->second) + " AS " + col.type.ToString() + ") AS " +
					                Q(col.name);
				} else {
					non_gen_proj += "CAST((" + (col.has_default ? col.default_sql : string("NULL")) + ") AS " +
					                col.type.ToString() + ") AS " + Q(col.name);
				}
			}

			string ins_arm;
			if (!target.has_generated) {
				ins_arm = "SELECT " + non_gen_proj + " FROM (" + cloned_src->ToString() + ") AS __anofox_ins(" +
				          alias_cols + ")";
			} else {
				string outer_proj;
				for (const auto &col : target.columns) {
					if (!outer_proj.empty()) {
						outer_proj += ", ";
					}
					if (col.is_generated) {
						outer_proj +=
						    "CAST((" + col.gen_expr_sql + ") AS " + col.type.ToString() + ") AS " + Q(col.name);
					} else {
						outer_proj += Q(col.name);
					}
				}
				ins_arm = "SELECT " + outer_proj + " FROM (SELECT " + non_gen_proj + " FROM (" +
				          cloned_src->ToString() + ") AS __anofox_ins(" + alias_cols + ")) AS __anofox_gen_src";
			}

			string cte_sql = "SELECT * FROM " + prev_src + " UNION ALL " + ins_arm;
			string cte_name = "__anofox_wif_" + to_string(cte_defs.size());
			cte_defs.emplace_back(cte_name, std::move(cte_sql));
			current_cte[target.key] = cte_name;
			break;
		}
		case StatementType::MERGE_INTO_STATEMENT:
			throw InvalidInputException(
			    "WHAT IF does not support MERGE INTO; use a persistent scenario (CREATE SCENARIO) instead");
		case StatementType::CREATE_STATEMENT:
		case StatementType::DROP_STATEMENT:
		case StatementType::ALTER_STATEMENT:
			throw InvalidInputException(
			    "WHAT IF does not support DDL statements; use a persistent scenario (CREATE SCENARIO) instead");
		default:
			throw InvalidInputException(
			    "WHAT IF only supports INSERT, UPDATE, and DELETE statements; use a persistent scenario "
			    "(CREATE SCENARIO) instead");
		}
	}

	auto rewritten_query = unique_ptr_cast<SQLStatement, SelectStatement>(orig_query->Copy());
	case_insensitive_set_t visited_views;
	bool rewrote_any = false;
	RewriteToWhatIfCtes(context, default_db, active_schema, current_cte, *rewritten_query->node, visited_views,
	                    rewrote_any);

	const string what_if_sql = "WITH " + FormatCteList(cte_defs) + " SELECT * FROM (" + rewritten_query->ToString() +
	                           ") AS __anofox_wif_out";
	if (!compare) {
		return ScenarioDiff::SQLToSubquery(context, what_if_sql);
	}
	const string compare_sql = "SELECT CAST('main' AS VARCHAR) AS scenario, __anofox_cmp.* FROM (" +
	                           orig_query->ToString() +
	                           ") AS __anofox_cmp UNION ALL SELECT CAST('what_if' AS VARCHAR) AS scenario, "
	                           "__anofox_cmp.* FROM (" +
	                           what_if_sql + ") AS __anofox_cmp";
	return ScenarioDiff::SQLToSubquery(context, compare_sql);
}

} // namespace

void ScenarioSyntax::RegisterFunctions(ExtensionLoader &loader) {
	{
		TableFunction fn("scenario_table", {LogicalType::VARCHAR, LogicalType::VARCHAR}, nullptr);
		dc::NameParameters(fn, {"table_name", "scenario"});
		fn.bind_replace = ScenarioTableBindReplace;
		CreateTableFunctionInfo info(std::move(fn));
		FunctionDescription desc;
		desc.description =
		    "Read a table (or view) as of a named scenario without ATTACHing it (uses the attached scenario catalog "
		    "when one is already attached, or 'main' as baseline if no scenario is named 'main').";
		desc.examples = {"SELECT * FROM scenario_table('products', 'price_increase');"};
		desc.parameter_names = {"table_name", "scenario"};
		desc.categories = {"scenario"};
		info.descriptions.push_back(std::move(desc));
		loader.RegisterFunction(std::move(info));
	}

	{
		TableFunction fn("scenario_compare", {LogicalType::LIST(LogicalType::VARCHAR), LogicalType::VARCHAR}, nullptr);
		dc::NameParameters(fn, {"scenarios", "query_sql"});
		fn.bind_replace = ScenarioCompareBindReplace;
		CreateTableFunctionInfo info(std::move(fn));
		FunctionDescription desc;
		desc.description =
		    "Evaluate a SELECT query across multiple scenarios (or 'main') and combine the results with UNION ALL, "
		    "tagged by a leading scenario VARCHAR column.";
		desc.examples = {
		    "SELECT * FROM scenario_compare(['main', 'price_increase'], 'SELECT count(*) AS n FROM products');"};
		desc.parameter_names = {"scenarios", "query_sql"};
		desc.categories = {"scenario"};
		info.descriptions.push_back(std::move(desc));
		loader.RegisterFunction(std::move(info));
	}

	{
		TableFunction fn("scenario_eval", {LogicalType::VARCHAR, LogicalType::VARCHAR}, nullptr);
		dc::NameParameters(fn, {"scenario", "query_sql"});
		fn.bind_replace = ScenarioEvalBindReplace;
		CreateTableFunctionInfo info(std::move(fn));
		FunctionDescription desc;
		desc.description =
		    "Evaluate a SELECT query against a single named scenario without ATTACHing it, rewriting non-CTE table "
		    "references to that scenario.";
		desc.examples = {"SELECT * FROM scenario_eval('price_increase', 'SELECT * FROM products');"};
		desc.parameter_names = {"scenario", "query_sql"};
		desc.categories = {"scenario"};
		info.descriptions.push_back(std::move(desc));
		loader.RegisterFunction(std::move(info));
	}

	{
		TableFunction fn("scenario_what_if", {LogicalType::VARCHAR, LogicalType::VARCHAR}, nullptr);
		dc::NameParameters(fn, {"dml_sql", "query_sql"});
		dc::AddNamedParameter(fn, "compare", LogicalType::BOOLEAN);
		fn.bind_replace = ScenarioWhatIfBindReplace;
		CreateTableFunctionInfo info(std::move(fn));
		FunctionDescription desc;
		desc.description =
		    "Evaluate a read-only SELECT query over ephemeral INSERT/UPDATE/DELETE changes expressed as pure "
		    "algebraic CTEs without writing to __anofox_scenario; set compare := true to include a 'main' baseline.";
		desc.examples = {
		    "SELECT * FROM scenario_what_if('UPDATE products SET price = price * 1.1', 'SELECT * FROM products', "
		    "compare := true);"};
		desc.parameter_names = {"dml_sql", "query_sql", "compare"};
		desc.categories = {"scenario"};
		info.descriptions.push_back(std::move(desc));
		loader.RegisterFunction(std::move(info));
	}
}

} // namespace duckdb
