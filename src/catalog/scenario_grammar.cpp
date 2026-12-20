//===----------------------------------------------------------------------===//
//                         anofox-scenario
//
// catalog/scenario_grammar.cpp
//
// DuckDB 2.0 PEG GrammarExtension and DialectExtension ("scenario").
// Both expose the exact same contextual-keyword rules via
// BuildScenarioGrammarChanges(), with zero ReservedKeyword additions.
//===----------------------------------------------------------------------===//

#include "catalog/scenario_grammar.hpp"

#ifndef ANOFOX_SCENARIO_HAS_PEG_GRAMMAR
#define ANOFOX_SCENARIO_HAS_PEG_GRAMMAR 0
#endif

#if ANOFOX_SCENARIO_HAS_PEG_GRAMMAR

#include "catalog/scenario_compat.hpp"
#include "catalog/scenario_delta.hpp"
#include "duckdb/common/constants.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/grammar_change.hpp"
#include "duckdb/parser/grammar_extension.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/parsed_data/detach_info.hpp"
#include "duckdb/parser/parsed_data/sample_options.hpp"
#include "duckdb/parser/peg/ast/table_alias.hpp"
#include "duckdb/parser/peg/dialect_extension.hpp"
#include "duckdb/parser/peg/parsed_grammar.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/attach_statement.hpp"
#include "duckdb/parser/statement/call_statement.hpp"
#include "duckdb/parser/statement/detach_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/set_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/parser/token_iterator.hpp"

namespace duckdb {

namespace {

//===----------------------------------------------------------------------===//
// Shared AST & ParseResult Helpers
//===----------------------------------------------------------------------===//

void AddNamedArg(vector<FunctionArgument> &args, const string &name, unique_ptr<ParsedExpression> value) {
	value->SetAlias(Identifier(name));
	args.emplace_back(Identifier(name), std::move(value));
}

unique_ptr<SelectNode> MakeTableFunctionSelectNode(const string &fn_name, vector<FunctionArgument> args) {
	auto tf_ref = make_uniq<TableFunctionRef>();
	tf_ref->function = make_uniq<FunctionExpression>(Identifier(fn_name), std::move(args));

	auto select_node = make_uniq<SelectNode>();
	select_node->select_list.push_back(make_uniq<StarExpression>());
	select_node->from_table = std::move(tf_ref);
	return select_node;
}

unique_ptr<SelectStatement> MakeTableFunctionSelectStatement(const string &fn_name, vector<FunctionArgument> args) {
	auto stmt = make_uniq<SelectStatement>();
	stmt->node = MakeTableFunctionSelectNode(fn_name, std::move(args));
	return stmt;
}

unique_ptr<SQLStatement> MakeCallStatement(const string &fn_name, vector<FunctionArgument> args) {
	auto stmt = make_uniq<CallStatement>();
	stmt->function = make_uniq<FunctionExpression>(Identifier(fn_name), std::move(args));
	return std::move(stmt);
}

string EncodeNamePart(const string &part) {
	if (part.find('.') == string::npos && part.find('"') == string::npos) {
		return part;
	}
	return "\"" + StringUtil::Replace(part, "\"", "\"\"") + "\"";
}

string EncodeBaseTableLogicalName(const BaseTableRef &base_ref, const char *context_desc) {
	const auto &qname = base_ref.GetQualifiedName();
	if (!qname.Catalog().empty()) {
		throw ParserException("Catalog qualifiers are not permitted in %s", context_desc);
	}
	const string schema = qname.Schema().empty() ? string(DEFAULT_SCHEMA) : qname.Schema().GetIdentifierName();
	const string table = qname.Name().GetIdentifierName();
	return ScenarioDelta::EncodeLogicalName(schema, table);
}

unique_ptr<ParsedExpression> ParseKeySpecsToMapExpr(PEGTransformer &transformer, ParseResult &parens_list_pr) {
	auto &inner_list = PEGTransformerFactory::ExtractResultFromParens(parens_list_pr);
	auto spec_prs = PEGTransformerFactory::ExtractParseResultsFromList(inner_list);

	vector<unique_ptr<ParsedExpression>> keys;
	vector<unique_ptr<ParsedExpression>> values;
	case_insensitive_set_t seen_tables;

	for (auto &spec_pr : spec_prs) {
		auto &spec_list = spec_pr.get().Cast<ListParseResult>();
		auto base_ref = transformer.Transform<unique_ptr<BaseTableRef>>(spec_list, 0);
		auto logical_name = EncodeBaseTableLogicalName(*base_ref, "WITH KEYS / ADD KEYS table names");
		if (!seen_tables.insert(logical_name).second) {
			throw ParserException("Duplicate table '%s' in key specification", logical_name);
		}

		auto &cols_inner = PEGTransformerFactory::ExtractResultFromParens(spec_list.GetChild(1));
		auto col_prs = PEGTransformerFactory::ExtractParseResultsFromList(cols_inner);
		vector<unique_ptr<ParsedExpression>> col_exprs;
		col_exprs.reserve(col_prs.size());
		for (auto &col_pr : col_prs) {
			auto col_id = transformer.Transform<Identifier>(col_pr.get());
			col_exprs.push_back(ConstantExpression::String(col_id.GetIdentifierName()));
		}
		keys.push_back(ConstantExpression::String(logical_name));
		values.push_back(make_uniq<FunctionExpression>(Identifier("list_value"), std::move(col_exprs)));
	}

	vector<unique_ptr<ParsedExpression>> map_args;
	map_args.push_back(make_uniq<FunctionExpression>(Identifier("list_value"), std::move(keys)));
	map_args.push_back(make_uniq<FunctionExpression>(Identifier("list_value"), std::move(values)));
	return make_uniq<FunctionExpression>(Identifier("map"), std::move(map_args));
}

string ExtractRawSpanText(PEGTransformer &transformer, ParseResult &pr) {
	auto source = transformer.token_iterator.Source();
	if (source) {
		auto offset = pr.GetOffset();
		auto length = pr.GetLength();
		if (offset.IsValid() && length.IsValid() && offset.GetIndex() + length.GetIndex() <= source->size()) {
			auto text = source->substr(offset.GetIndex(), length.GetIndex());
			StringUtil::Trim(text);
			return text;
		}
	}
	return string();
}

string ExtractRawParensText(PEGTransformer &transformer, ParseResult &parens_pr) {
	auto source = transformer.token_iterator.Source();
	if (source) {
		auto &parens_list = parens_pr.Cast<ListParseResult>();
		auto open_off = parens_list.GetChild(0).GetOffset();
		auto close_off = parens_list.GetChild(2).GetOffset();
		if (open_off.IsValid() && close_off.IsValid() && open_off.GetIndex() + 1 <= close_off.GetIndex() &&
		    close_off.GetIndex() <= source->size()) {
			auto open = open_off.GetIndex() + 1;
			auto close = close_off.GetIndex();
			auto text = source->substr(open, close - open);
			StringUtil::Trim(text);
			return text;
		}
	}
	return string();
}

string ExtractSelectSQL(PEGTransformer &transformer, ParseResult &select_pr, bool from_parens) {
	string raw = from_parens ? ExtractRawParensText(transformer, select_pr) : ExtractRawSpanText(transformer, select_pr);
	if (!raw.empty()) {
		return raw;
	}
	auto &target_pr = from_parens ? PEGTransformerFactory::ExtractResultFromParens(select_pr) : select_pr;
	auto stmt = transformer.Transform<unique_ptr<SelectStatement>>(target_pr);
	return stmt->ToString();
}

string ExtractWhatIfDmlSQL(PEGTransformer &transformer, ParseResult &parens_dml_pr) {
	string raw = ExtractRawParensText(transformer, parens_dml_pr);
	if (!raw.empty()) {
		return raw;
	}
	auto &dml_list = PEGTransformerFactory::ExtractResultFromParens(parens_dml_pr).Cast<ListParseResult>();
	vector<string> parts;
	parts.push_back(transformer.Transform<unique_ptr<SQLStatement>>(dml_list, 0)->ToString());
	auto &more_opt = dml_list.Child<OptionalParseResult>(1);
	if (more_opt.HasResult()) {
		for (auto &item : more_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &item_list = item.get().Cast<ListParseResult>();
			parts.push_back(transformer.Transform<unique_ptr<SQLStatement>>(item_list, 1)->ToString());
		}
	}
	return StringUtil::Join(parts, "; ");
}

//===----------------------------------------------------------------------===//
// Shared Rule Transformers
//===----------------------------------------------------------------------===//

arena_ptr<TransformResultValue> TransformScenarioIdentExpr(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list_pr = parse_result.Cast<ListParseResult>();
	auto id = transformer.Transform<Identifier>(list_pr, 0);
	return transformer.MakeResult<Identifier>(std::move(id));
}

arena_ptr<TransformProcess> TransformScenarioIdentProcess(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, TransformScenarioIdentExpr);
}

//===----------------------------------------------------------------------===//
// Tier 1 Transformers (Lifecycle & Catalog DDL)
//===----------------------------------------------------------------------===//

arena_ptr<TransformResultValue> TransformCreateScenarioStmtExpr(PEGTransformer &transformer,
                                                                ParseResult &parse_result) {
	auto &list_pr = parse_result.Cast<ListParseResult>();
	const bool is_materialized = list_pr.Child<OptionalParseResult>(1).HasResult();
	const string name = transformer.Transform<Identifier>(list_pr, 3).GetIdentifierName();

	bool has_from = false;
	bool has_over = false;
	bool has_keys = false;
	bool has_comment = false;
	string from_name;
	string over_name;
	string comment;
	unique_ptr<ParsedExpression> key_columns_expr;

	auto &opts_opt = list_pr.Child<OptionalParseResult>(4);
	if (opts_opt.HasResult()) {
		for (auto &opt_pr : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &opt_list = opt_pr.get().Cast<ListParseResult>();
			auto &choice = opt_list.Child<ChoiceParseResult>(0).GetResult();
			const auto &rule_name = choice.Name();
			if (StringUtil::CIEquals(rule_name, "ScenarioFromOpt")) {
				if (has_from) {
					throw ParserException("Duplicate FROM clause in CREATE SCENARIO");
				}
				has_from = true;
				from_name = transformer.Transform<Identifier>(choice.Cast<ListParseResult>(), 1).GetIdentifierName();
			} else if (StringUtil::CIEquals(rule_name, "ScenarioOverOpt")) {
				if (has_over) {
					throw ParserException("Duplicate OVER clause in CREATE SCENARIO");
				}
				has_over = true;
				over_name = transformer.Transform<Identifier>(choice.Cast<ListParseResult>(), 1).GetIdentifierName();
			} else if (StringUtil::CIEquals(rule_name, "ScenarioWithKeysOpt")) {
				if (has_keys) {
					throw ParserException("Duplicate WITH KEYS clause in CREATE SCENARIO");
				}
				has_keys = true;
				key_columns_expr = ParseKeySpecsToMapExpr(transformer, choice.Cast<ListParseResult>().GetChild(2));
			} else if (StringUtil::CIEquals(rule_name, "ScenarioCommentOpt")) {
				if (has_comment) {
					throw ParserException("Duplicate COMMENT clause in CREATE SCENARIO");
				}
				has_comment = true;
				comment = transformer.Transform<string>(choice.Cast<ListParseResult>(), 1);
			} else {
				throw InternalException("Unexpected option rule '%s' in CREATE SCENARIO", rule_name);
			}
		}
	}

	if (has_from && has_over) {
		throw ParserException("CREATE SCENARIO cannot specify both FROM and OVER");
	}

	bool has_attach = false;
	string attach_alias;
	auto &attach_opt = list_pr.Child<OptionalParseResult>(5);
	if (attach_opt.HasResult()) {
		has_attach = true;
		auto &attach_list = attach_opt.GetResult().Cast<ListParseResult>();
		auto &alias_opt = attach_list.Child<OptionalParseResult>(1);
		if (alias_opt.HasResult()) {
			attach_alias =
			    transformer.Transform<Identifier>(alias_opt.GetResult().Cast<ListParseResult>(), 1).GetIdentifierName();
		}
	}

	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(name));
	if (has_comment) {
		args.emplace_back(ConstantExpression::String(comment));
	}
	if (is_materialized) {
		AddNamedArg(args, "mode", ConstantExpression::String("materialized"));
	}
	if (has_from) {
		AddNamedArg(args, "from_scenario", ConstantExpression::String(from_name));
	}
	if (has_over) {
		AddNamedArg(args, "base", ConstantExpression::String(over_name));
	}
	if (has_keys) {
		AddNamedArg(args, "key_columns", std::move(key_columns_expr));
	}
	if (has_attach) {
		if (!attach_alias.empty()) {
			AddNamedArg(args, "alias", ConstantExpression::String(attach_alias));
		}
		return transformer.MakeResult<unique_ptr<SQLStatement>>(MakeCallStatement("scenario_create_attach", std::move(args)));
	}
	return transformer.MakeResult<unique_ptr<SQLStatement>>(MakeCallStatement("scenario_create", std::move(args)));
}

arena_ptr<TransformProcess> TransformCreateScenarioStmtProcess(PEGTransformer &transformer,
                                                                  ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result,
	                                                         TransformCreateScenarioStmtExpr);
}

arena_ptr<TransformResultValue> TransformAttachScenarioStmtExpr(PEGTransformer &transformer,
                                                                ParseResult &parse_result) {
	auto &list_pr = parse_result.Cast<ListParseResult>();
	const string name = transformer.Transform<Identifier>(list_pr, 2).GetIdentifierName();

	string alias;
	auto &alias_opt = list_pr.Child<OptionalParseResult>(3);
	if (alias_opt.HasResult()) {
		alias = transformer.Transform<Identifier>(alias_opt.GetResult().Cast<ListParseResult>(), 1).GetIdentifierName();
	}
	const bool read_only = list_pr.Child<OptionalParseResult>(4).HasResult();

	auto stmt = make_uniq<AttachStatement>();
	auto info = make_uniq<AttachInfo>();
	info->on_conflict = OnCreateConflict::ERROR_ON_CONFLICT;
	info->parsed_path = ConstantExpression::String(name);
	info->name = Identifier(alias.empty() ? name : alias);
	info->parsed_options["type"] = ConstantExpression::String("scenario");
	if (read_only) {
		info->parsed_options["read_only"] = ConstantExpression::Boolean(true);
	}
	stmt->info = std::move(info);
	return transformer.MakeResult<unique_ptr<SQLStatement>>(unique_ptr<SQLStatement>(std::move(stmt)));
}

arena_ptr<TransformProcess> TransformAttachScenarioStmtProcess(PEGTransformer &transformer,
                                                                  ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result,
	                                                         TransformAttachScenarioStmtExpr);
}

arena_ptr<TransformResultValue> TransformDetachScenarioStmtExpr(PEGTransformer &transformer,
                                                                ParseResult &parse_result) {
	auto &list_pr = parse_result.Cast<ListParseResult>();
	bool if_exists = false;
	transformer.TransformOptional(list_pr, 2, if_exists);
	const auto alias = transformer.Transform<Identifier>(list_pr, 3);

	auto stmt = make_uniq<DetachStatement>();
	auto info = make_uniq<DetachInfo>();
	info->name = alias;
	info->if_not_found = if_exists ? OnEntryNotFound::RETURN_NULL : OnEntryNotFound::THROW_EXCEPTION;
	stmt->info = std::move(info);
	return transformer.MakeResult<unique_ptr<SQLStatement>>(unique_ptr<SQLStatement>(std::move(stmt)));
}

arena_ptr<TransformProcess> TransformDetachScenarioStmtProcess(PEGTransformer &transformer,
                                                                  ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result,
	                                                         TransformDetachScenarioStmtExpr);
}

arena_ptr<TransformResultValue> TransformUseScenarioStmtExpr(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list_pr = parse_result.Cast<ListParseResult>();
	const string alias = transformer.Transform<Identifier>(list_pr, 2).GetIdentifierName();
	unique_ptr<SQLStatement> stmt =
	    make_uniq<SetVariableStatement>("schema", ConstantExpression::String(alias), SetScope::AUTOMATIC);
	return transformer.MakeResult<unique_ptr<SQLStatement>>(std::move(stmt));
}

arena_ptr<TransformProcess> TransformUseScenarioStmtProcess(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, TransformUseScenarioStmtExpr);
}

arena_ptr<TransformResultValue> TransformAlterScenarioStmtExpr(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list_pr = parse_result.Cast<ListParseResult>();
	const string name = transformer.Transform<Identifier>(list_pr, 2).GetIdentifierName();
	auto &action_list = list_pr.GetChild(3).Cast<ListParseResult>();
	auto &action_choice = action_list.Child<ChoiceParseResult>(0).GetResult();
	const auto &action_rule = action_choice.Name();

	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(name));
	if (StringUtil::CIEquals(action_rule, "ScenarioFreezeAction")) {
		return transformer.MakeResult<unique_ptr<SQLStatement>>(MakeCallStatement("scenario_freeze", std::move(args)));
	}
	if (StringUtil::CIEquals(action_rule, "ScenarioUnfreezeAction")) {
		return transformer.MakeResult<unique_ptr<SQLStatement>>(
		    MakeCallStatement("scenario_unfreeze", std::move(args)));
	}
	if (StringUtil::CIEquals(action_rule, "ScenarioAddKeysAction")) {
		auto key_expr = ParseKeySpecsToMapExpr(transformer, action_choice.Cast<ListParseResult>().GetChild(2));
		AddNamedArg(args, "key_columns", std::move(key_expr));
		return transformer.MakeResult<unique_ptr<SQLStatement>>(
		    MakeCallStatement("scenario_refresh", std::move(args)));
	}
	throw InternalException("Unexpected ALTER SCENARIO action rule '%s'", action_rule);
}

arena_ptr<TransformProcess> TransformAlterScenarioStmtProcess(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, TransformAlterScenarioStmtExpr);
}

arena_ptr<TransformResultValue> TransformFreezeScenarioStmtExpr(PEGTransformer &transformer,
                                                                ParseResult &parse_result) {
	auto &list_pr = parse_result.Cast<ListParseResult>();
	const string name = transformer.Transform<Identifier>(list_pr, 2).GetIdentifierName();
	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(name));
	return transformer.MakeResult<unique_ptr<SQLStatement>>(MakeCallStatement("scenario_freeze", std::move(args)));
}

arena_ptr<TransformProcess> TransformFreezeScenarioStmtProcess(PEGTransformer &transformer,
                                                                   ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result,
	                                                         TransformFreezeScenarioStmtExpr);
}

arena_ptr<TransformResultValue> TransformUnfreezeScenarioStmtExpr(PEGTransformer &transformer,
                                                                  ParseResult &parse_result) {
	auto &list_pr = parse_result.Cast<ListParseResult>();
	const string name = transformer.Transform<Identifier>(list_pr, 2).GetIdentifierName();
	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(name));
	return transformer.MakeResult<unique_ptr<SQLStatement>>(MakeCallStatement("scenario_unfreeze", std::move(args)));
}

arena_ptr<TransformProcess> TransformUnfreezeScenarioStmtProcess(PEGTransformer &transformer,
                                                                     ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result,
	                                                         TransformUnfreezeScenarioStmtExpr);
}

arena_ptr<TransformResultValue> TransformDropScenarioStmtExpr(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list_pr = parse_result.Cast<ListParseResult>();
	bool if_exists = false;
	transformer.TransformOptional(list_pr, 2, if_exists);
	const string name = transformer.Transform<Identifier>(list_pr, 3).GetIdentifierName();

	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(name));
	if (if_exists) {
		AddNamedArg(args, "if_exists", ConstantExpression::Boolean(true));
	}
	return transformer.MakeResult<unique_ptr<SQLStatement>>(MakeCallStatement("scenario_drop", std::move(args)));
}

arena_ptr<TransformProcess> TransformDropScenarioStmtProcess(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, TransformDropScenarioStmtExpr);
}

arena_ptr<TransformResultValue> TransformShowScenariosExpr(PEGTransformer &transformer, ParseResult &parse_result) {
	unique_ptr<QueryNode> node = MakeTableFunctionSelectNode("scenario_list", {});
	return transformer.MakeResult<unique_ptr<QueryNode>>(std::move(node));
}

arena_ptr<TransformProcess> TransformShowScenariosProcess(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, TransformShowScenariosExpr);
}

//===----------------------------------------------------------------------===//
// Tier 2 Transformers (DIFF SCENARIO, PREVIEW MERGE SCENARIO, MERGE SCENARIO)
//===----------------------------------------------------------------------===//

arena_ptr<TransformResultValue> TransformDiffScenarioMacrosExpr(PEGTransformer &transformer,
                                                                ParseResult &parse_result) {
	auto &list_pr = parse_result.Cast<ListParseResult>();
	const string side_a = transformer.Transform<Identifier>(list_pr, 2).GetIdentifierName();
	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(side_a));

	auto &vs_opt = list_pr.Child<OptionalParseResult>(3);
	if (vs_opt.HasResult()) {
		auto &vs_list = vs_opt.GetResult().Cast<ListParseResult>();
		const string side_b = transformer.Transform<Identifier>(vs_list, 1).GetIdentifierName();
		args.emplace_back(ConstantExpression::String(side_b));
	}
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelectStatement("scenario_diff_macros", std::move(args)));
}

arena_ptr<TransformProcess> TransformDiffScenarioMacrosProcess(PEGTransformer &transformer,
                                                                   ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result,
	                                                         TransformDiffScenarioMacrosExpr);
}

arena_ptr<TransformResultValue> TransformDiffScenarioCompareTableExpr(PEGTransformer &transformer,
                                                                      ParseResult &parse_result) {
	auto &list_pr = parse_result.Cast<ListParseResult>();
	const string side_a = transformer.Transform<Identifier>(list_pr, 2).GetIdentifierName();
	const string side_b = transformer.Transform<Identifier>(list_pr, 4).GetIdentifierName();
	auto base_ref = transformer.Transform<unique_ptr<BaseTableRef>>(list_pr, 6);
	const string logical_table = EncodeBaseTableLogicalName(*base_ref, "DIFF SCENARIO ON table names");

	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(side_a));
	args.emplace_back(ConstantExpression::String(side_b));
	args.emplace_back(ConstantExpression::String(logical_table));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelectStatement("scenario_diff", std::move(args)));
}

arena_ptr<TransformProcess> TransformDiffScenarioCompareTableProcess(PEGTransformer &transformer,
                                                                         ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result,
	                                                         TransformDiffScenarioCompareTableExpr);
}

arena_ptr<TransformResultValue> TransformDiffScenarioTableExpr(PEGTransformer &transformer,
                                                               ParseResult &parse_result) {
	auto &list_pr = parse_result.Cast<ListParseResult>();
	const string scenario = transformer.Transform<Identifier>(list_pr, 2).GetIdentifierName();
	auto base_ref = transformer.Transform<unique_ptr<BaseTableRef>>(list_pr, 4);
	const string logical_table = EncodeBaseTableLogicalName(*base_ref, "DIFF SCENARIO ON table names");

	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(scenario));
	args.emplace_back(ConstantExpression::String(logical_table));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelectStatement("scenario_diff", std::move(args)));
}

arena_ptr<TransformProcess> TransformDiffScenarioTableProcess(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, TransformDiffScenarioTableExpr);
}

arena_ptr<TransformResultValue> TransformDiffScenarioSummaryExpr(PEGTransformer &transformer,
                                                                 ParseResult &parse_result) {
	auto &list_pr = parse_result.Cast<ListParseResult>();
	const string scenario = transformer.Transform<Identifier>(list_pr, 2).GetIdentifierName();
	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(scenario));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelectStatement("scenario_diff_summary", std::move(args)));
}

arena_ptr<TransformProcess> TransformDiffScenarioSummaryProcess(PEGTransformer &transformer,
                                                                    ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result,
	                                                         TransformDiffScenarioSummaryExpr);
}

arena_ptr<TransformResultValue> TransformPreviewMergeScenarioAtomExpr(PEGTransformer &transformer,
                                                                      ParseResult &parse_result) {
	auto &list_pr = parse_result.Cast<ListParseResult>();
	const string scenario = transformer.Transform<Identifier>(list_pr, 3).GetIdentifierName();
	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(scenario));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelectStatement("scenario_merge_preview", std::move(args)));
}

arena_ptr<TransformProcess> TransformPreviewMergeScenarioAtomProcess(PEGTransformer &transformer,
                                                                         ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result,
	                                                         TransformPreviewMergeScenarioAtomExpr);
}

arena_ptr<TransformResultValue> TransformMergeScenarioStmtExpr(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list_pr = parse_result.Cast<ListParseResult>();
	const string scenario = transformer.Transform<Identifier>(list_pr, 2).GetIdentifierName();

	bool has_conflict = false;
	bool has_snapshot = false;
	string conflict_policy;
	string snapshot_name;
	string snapshot_schema;

	auto &opts_opt = list_pr.Child<OptionalParseResult>(3);
	if (opts_opt.HasResult()) {
		for (auto &opt_pr : opts_opt.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			auto &opt_list = opt_pr.get().Cast<ListParseResult>();
			auto &choice = opt_list.Child<ChoiceParseResult>(0).GetResult();
			const auto &rule_name = choice.Name();
			if (StringUtil::CIEquals(rule_name, "MergeConflictOpt")) {
				if (has_conflict) {
					throw ParserException("Duplicate ON CONFLICT clause in MERGE SCENARIO");
				}
				has_conflict = true;
				auto &conflict_list = choice.Cast<ListParseResult>();
				auto &policy_list = conflict_list.GetChild(2).Cast<ListParseResult>();
				auto &policy_kw = policy_list.Child<ChoiceParseResult>(0).GetResult().Cast<KeywordParseResult>();
				conflict_policy = StringUtil::Lower(policy_kw.keyword);
			} else if (StringUtil::CIEquals(rule_name, "MergeSnapshotOpt")) {
				if (has_snapshot) {
					throw ParserException("Duplicate SNAPSHOT clause in MERGE SCENARIO");
				}
				has_snapshot = true;
				auto &snap_list = choice.Cast<ListParseResult>();
				snapshot_name = transformer.Transform<Identifier>(snap_list, 1).GetIdentifierName();
				auto &schema_opt = snap_list.Child<OptionalParseResult>(2);
				if (schema_opt.HasResult()) {
					snapshot_schema = transformer.Transform<Identifier>(schema_opt.GetResult().Cast<ListParseResult>(), 1)
					                      .GetIdentifierName();
				}
			} else {
				throw InternalException("Unexpected option rule '%s' in MERGE SCENARIO", rule_name);
			}
		}
	}

	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(scenario));
	if (has_conflict) {
		AddNamedArg(args, "on_conflict", ConstantExpression::String(conflict_policy));
	}
	if (has_snapshot) {
		AddNamedArg(args, "snapshot", ConstantExpression::String(snapshot_name));
		if (!snapshot_schema.empty()) {
			AddNamedArg(args, "snapshot_schema", ConstantExpression::String(snapshot_schema));
		}
	}
	return transformer.MakeResult<unique_ptr<SQLStatement>>(MakeCallStatement("scenario_merge", std::move(args)));
}

arena_ptr<TransformProcess> TransformMergeScenarioStmtProcess(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, TransformMergeScenarioStmtExpr);
}

//===----------------------------------------------------------------------===//
// Tier 3 Transformers (AT (SCENARIO => ...), COMPARE SCENARIOS, IN SCENARIO)
//===----------------------------------------------------------------------===//

arena_ptr<TransformResultValue> TransformScenarioAtTableRefExpr(PEGTransformer &transformer,
                                                                ParseResult &parse_result) {
	auto &list_pr = parse_result.Cast<ListParseResult>();

	optional<Identifier> alias_colon;
	auto &alias_colon_opt = list_pr.Child<OptionalParseResult>(0);
	if (alias_colon_opt.HasResult()) {
		alias_colon = transformer.Transform<Identifier>(alias_colon_opt.GetResult());
	}

	auto base_ref = transformer.Transform<unique_ptr<BaseTableRef>>(list_pr, 1);

	optional<TableAlias> alias_before;
	auto &alias_before_opt = list_pr.Child<OptionalParseResult>(2);
	if (alias_before_opt.HasResult()) {
		alias_before = transformer.Transform<TableAlias>(alias_before_opt.GetResult());
	}

	// ScenarioAtClause <- 'AT' Parens('SCENARIO' '=>' Expression)
	auto &at_list = list_pr.GetChild(3).Cast<ListParseResult>();
	auto &at_inner = PEGTransformerFactory::ExtractResultFromParens(at_list.GetChild(1)).Cast<ListParseResult>();
	auto scenario_expr = transformer.Transform<unique_ptr<ParsedExpression>>(at_inner, 2);

	optional<TableAlias> alias_after;
	auto &alias_after_opt = list_pr.Child<OptionalParseResult>(4);
	if (alias_after_opt.HasResult()) {
		alias_after = transformer.Transform<TableAlias>(alias_after_opt.GetResult());
	}

	optional<unique_ptr<SampleOptions>> sample_clause;
	auto &sample_opt = list_pr.Child<OptionalParseResult>(5);
	if (sample_opt.HasResult()) {
		sample_clause = transformer.Transform<unique_ptr<SampleOptions>>(sample_opt.GetResult());
	}

	const int alias_count =
	    (alias_colon.has_value() ? 1 : 0) + (alias_before.has_value() ? 1 : 0) + (alias_after.has_value() ? 1 : 0);
	if (alias_count > 1) {
		throw ParserException("Table reference %s cannot have two aliases", base_ref->ToString());
	}

	const auto &qname = base_ref->GetQualifiedName();
	string table_arg;
	if (!qname.Catalog().empty()) {
		// Preserve catalog qualifier so scenario_table validates/rejects foreign catalogs cleanly
		table_arg = qname.ToString();
	} else if (!qname.Schema().empty()) {
		// Preserve explicit schema (including "main.") so scenario_table knows schema was specified
		table_arg =
		    EncodeNamePart(qname.Schema().GetIdentifierName()) + "." + EncodeNamePart(qname.Name().GetIdentifierName());
	} else {
		// Unqualified: pass table name without '.' so scenario_table resolves active default schema
		table_arg = EncodeNamePart(qname.Name().GetIdentifierName());
	}

	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(table_arg));
	args.emplace_back(std::move(scenario_expr));

	auto tf_ref = make_uniq<TableFunctionRef>();
	tf_ref->function = make_uniq<FunctionExpression>(Identifier("scenario_table"), std::move(args));
	if (alias_colon) {
		tf_ref->alias = *alias_colon;
	} else if (alias_before) {
		tf_ref->alias = alias_before->name;
		tf_ref->column_name_alias = alias_before->column_name_alias;
	} else if (alias_after) {
		tf_ref->alias = alias_after->name;
		tf_ref->column_name_alias = alias_after->column_name_alias;
	} else {
		// Preserve implicit table alias so qualified column refs (demand.qty) still bind
		tf_ref->alias = qname.Name();
	}
	if (sample_clause) {
		tf_ref->sample = std::move(*sample_clause);
	}
	return transformer.MakeResult<unique_ptr<TableRef>>(unique_ptr<TableRef>(std::move(tf_ref)));
}

arena_ptr<TransformProcess> TransformScenarioAtTableRefProcess(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, TransformScenarioAtTableRefExpr);
}

arena_ptr<TransformResultValue> TransformCompareScenariosAtomExpr(PEGTransformer &transformer,
                                                                  ParseResult &parse_result) {
	auto &list_pr = parse_result.Cast<ListParseResult>();
	auto &scenarios_inner = PEGTransformerFactory::ExtractResultFromParens(list_pr.GetChild(2));
	auto scenario_prs = PEGTransformerFactory::ExtractParseResultsFromList(scenarios_inner);

	vector<unique_ptr<ParsedExpression>> scenario_exprs;
	scenario_exprs.reserve(scenario_prs.size());
	for (auto &pr : scenario_prs) {
		const string s = transformer.Transform<Identifier>(pr.get()).GetIdentifierName();
		scenario_exprs.push_back(ConstantExpression::String(s));
	}
	auto scenarios_list = make_uniq<FunctionExpression>(Identifier("list_value"), std::move(scenario_exprs));

	const string select_sql = ExtractSelectSQL(transformer, list_pr.GetChild(4), true);

	vector<FunctionArgument> args;
	args.emplace_back(std::move(scenarios_list));
	args.emplace_back(ConstantExpression::String(select_sql));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelectStatement("scenario_compare", std::move(args)));
}

arena_ptr<TransformProcess> TransformCompareScenariosAtomProcess(PEGTransformer &transformer,
                                                                     ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result,
	                                                         TransformCompareScenariosAtomExpr);
}

arena_ptr<TransformResultValue> TransformInScenarioAtomExpr(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list_pr = parse_result.Cast<ListParseResult>();
	const string scenario = transformer.Transform<Identifier>(list_pr, 2).GetIdentifierName();

	auto &body_list = list_pr.GetChild(3).Cast<ListParseResult>();
	auto &body_choice = body_list.Child<ChoiceParseResult>(0);
	auto &chosen = body_choice.GetResult();
	// Alternative 0 is Parens(SelectStatementInternal), alternative 1 is SelectStatementInternal
	const bool is_parens = !StringUtil::CIEquals(chosen.Name(), "SelectStatementInternal");
	const string select_sql = ExtractSelectSQL(transformer, chosen, is_parens);

	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(scenario));
	args.emplace_back(ConstantExpression::String(select_sql));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelectStatement("scenario_eval", std::move(args)));
}

arena_ptr<TransformProcess> TransformInScenarioAtomProcess(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, TransformInScenarioAtomExpr);
}

//===----------------------------------------------------------------------===//
// Tier 4 Transformers (WHAT IF)
//===----------------------------------------------------------------------===//

arena_ptr<TransformResultValue> TransformWhatIfCompareAtomExpr(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list_pr = parse_result.Cast<ListParseResult>();
	const string dml_sql = ExtractWhatIfDmlSQL(transformer, list_pr.GetChild(2));
	const string select_sql = ExtractSelectSQL(transformer, list_pr.GetChild(4), true);

	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(dml_sql));
	args.emplace_back(ConstantExpression::String(select_sql));
	AddNamedArg(args, "compare", ConstantExpression::Boolean(true));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelectStatement("scenario_what_if", std::move(args)));
}

arena_ptr<TransformProcess> TransformWhatIfCompareAtomProcess(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, TransformWhatIfCompareAtomExpr);
}

arena_ptr<TransformResultValue> TransformWhatIfSelectAtomExpr(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list_pr = parse_result.Cast<ListParseResult>();
	const string dml_sql = ExtractWhatIfDmlSQL(transformer, list_pr.GetChild(2));
	const string select_sql = ExtractSelectSQL(transformer, list_pr.GetChild(3), false);

	vector<FunctionArgument> args;
	args.emplace_back(ConstantExpression::String(dml_sql));
	args.emplace_back(ConstantExpression::String(select_sql));
	AddNamedArg(args, "compare", ConstantExpression::Boolean(false));
	return transformer.MakeResult<unique_ptr<SelectStatement>>(
	    MakeTableFunctionSelectStatement("scenario_what_if", std::move(args)));
}

arena_ptr<TransformProcess> TransformWhatIfSelectAtomProcess(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, TransformWhatIfSelectAtomExpr);
}

//===----------------------------------------------------------------------===//
// Single Source of Truth for GrammarExtension & DialectExtension
//===----------------------------------------------------------------------===//

vector<GrammarChange> BuildScenarioGrammarChanges() {
	vector<GrammarChange> changes;

	// Shared rules (contextual keywords only: ZERO ReservedKeyword additions)
	changes.push_back(GrammarChange::AddRule("ScenarioIdent <- ColIdOrString", TransformScenarioIdentProcess));
	changes.push_back(GrammarChange::AddRule("ScenarioKeySpec <- BaseTableName Parens(List(ColIdOrString))"));

	// Tier 1: Lifecycle & Catalog DDL
	changes.push_back(GrammarChange::AddRule("ScenarioMaterializedOpt <- 'MATERIALIZED'"));
	changes.push_back(GrammarChange::AddRule("ScenarioFromOpt <- 'FROM' ScenarioIdent"));
	changes.push_back(GrammarChange::AddRule("ScenarioOverOpt <- 'OVER' ScenarioIdent"));
	changes.push_back(GrammarChange::AddRule("ScenarioWithKeysOpt <- 'WITH' 'KEYS' Parens(List(ScenarioKeySpec))"));
	changes.push_back(GrammarChange::AddRule("ScenarioCommentOpt <- 'COMMENT' StringLiteral"));
	changes.push_back(GrammarChange::AddRule(
	    "ScenarioCreateOpt <- ScenarioFromOpt / ScenarioOverOpt / ScenarioWithKeysOpt / ScenarioCommentOpt"));
	changes.push_back(GrammarChange::AddRule("ScenarioAttachAliasOpt <- 'AS' ScenarioIdent"));
	changes.push_back(GrammarChange::AddRule("ScenarioAttachOpt <- 'ATTACH' ScenarioAttachAliasOpt?"));
	changes.push_back(GrammarChange::AddRule(
	    "CreateScenarioStmt <- 'CREATE' ScenarioMaterializedOpt? 'SCENARIO' ScenarioIdent ScenarioCreateOpt* "
	    "ScenarioAttachOpt?",
	    TransformCreateScenarioStmtProcess));
	changes.push_back(GrammarChange::PrependChoice("Statement", "CreateScenarioStmt"));

	changes.push_back(GrammarChange::AddRule("ScenarioReadOnlyOpt <- 'READ' 'ONLY'"));
	changes.push_back(GrammarChange::AddRule(
	    "AttachScenarioStmt <- 'ATTACH' 'SCENARIO' ScenarioIdent ScenarioAttachAliasOpt? ScenarioReadOnlyOpt?",
	    TransformAttachScenarioStmtProcess));
	changes.push_back(GrammarChange::PrependChoice("Statement", "AttachScenarioStmt"));

	changes.push_back(GrammarChange::AddRule("DetachScenarioStmt <- 'DETACH' 'SCENARIO' IfExists? ScenarioIdent",
	                                         TransformDetachScenarioStmtProcess));
	changes.push_back(GrammarChange::PrependChoice("Statement", "DetachScenarioStmt"));

	changes.push_back(
	    GrammarChange::AddRule("UseScenarioStmt <- 'USE' 'SCENARIO' ScenarioIdent", TransformUseScenarioStmtProcess));
	changes.push_back(GrammarChange::PrependChoice("Statement", "UseScenarioStmt"));

	changes.push_back(GrammarChange::AddRule("ScenarioFreezeAction <- 'FREEZE'"));
	changes.push_back(GrammarChange::AddRule("ScenarioUnfreezeAction <- 'UNFREEZE'"));
	changes.push_back(GrammarChange::AddRule("ScenarioAddKeysAction <- 'ADD' 'KEYS' Parens(List(ScenarioKeySpec))"));
	changes.push_back(GrammarChange::AddRule(
	    "AlterScenarioAction <- ScenarioFreezeAction / ScenarioUnfreezeAction / ScenarioAddKeysAction"));
	changes.push_back(GrammarChange::AddRule("AlterScenarioStmt <- 'ALTER' 'SCENARIO' ScenarioIdent AlterScenarioAction",
	                                         TransformAlterScenarioStmtProcess));
	changes.push_back(GrammarChange::PrependChoice("Statement", "AlterScenarioStmt"));

	changes.push_back(GrammarChange::AddRule("FreezeScenarioStmt <- 'FREEZE' 'SCENARIO' ScenarioIdent",
	                                         TransformFreezeScenarioStmtProcess));
	changes.push_back(GrammarChange::PrependChoice("Statement", "FreezeScenarioStmt"));
	changes.push_back(GrammarChange::AddRule("UnfreezeScenarioStmt <- 'UNFREEZE' 'SCENARIO' ScenarioIdent",
	                                         TransformUnfreezeScenarioStmtProcess));
	changes.push_back(GrammarChange::PrependChoice("Statement", "UnfreezeScenarioStmt"));

	changes.push_back(GrammarChange::AddRule("DropScenarioStmt <- 'DROP' 'SCENARIO' IfExists? ScenarioIdent",
	                                         TransformDropScenarioStmtProcess));
	changes.push_back(GrammarChange::PrependChoice("Statement", "DropScenarioStmt"));

	changes.push_back(GrammarChange::AddRule("ShowScenarios <- 'SHOW' 'SCENARIOS'", TransformShowScenariosProcess));
	changes.push_back(GrammarChange::PrependChoice("DescribeStatement", "ShowScenarios"));

	// Tier 2: Composable DIFF SCENARIO, PREVIEW MERGE SCENARIO, MERGE SCENARIO
	changes.push_back(GrammarChange::AddRule("DiffScenarioVsOp <- 'AGAINST' / 'TO' / 'VS'"));
	changes.push_back(
	    GrammarChange::AddRule("DiffScenarioMacros <- 'DIFF' 'SCENARIO' ScenarioIdent (DiffScenarioVsOp ScenarioIdent)? "
	                           "'MACROS'",
	                           TransformDiffScenarioMacrosProcess));
	changes.push_back(GrammarChange::AddRule(
	    "DiffScenarioCompareTable <- 'DIFF' 'SCENARIO' ScenarioIdent DiffScenarioVsOp ScenarioIdent 'ON' BaseTableName",
	    TransformDiffScenarioCompareTableProcess));
	changes.push_back(GrammarChange::AddRule("DiffScenarioTable <- 'DIFF' 'SCENARIO' ScenarioIdent 'ON' BaseTableName",
	                                         TransformDiffScenarioTableProcess));
	changes.push_back(GrammarChange::AddRule("DiffScenarioSummary <- 'DIFF' 'SCENARIO' ScenarioIdent",
	                                         TransformDiffScenarioSummaryProcess));
	// Prepend least-specific first so most-specific ends up first in SelectAtom
	changes.push_back(GrammarChange::PrependChoice("SelectAtom", "DiffScenarioSummary"));
	changes.push_back(GrammarChange::PrependChoice("SelectAtom", "DiffScenarioTable"));
	changes.push_back(GrammarChange::PrependChoice("SelectAtom", "DiffScenarioCompareTable"));
	changes.push_back(GrammarChange::PrependChoice("SelectAtom", "DiffScenarioMacros"));

	changes.push_back(GrammarChange::AddRule("PreviewMergeScenarioAtom <- 'PREVIEW' 'MERGE' 'SCENARIO' ScenarioIdent",
	                                         TransformPreviewMergeScenarioAtomProcess));
	changes.push_back(GrammarChange::PrependChoice("SelectAtom", "PreviewMergeScenarioAtom"));

	changes.push_back(GrammarChange::AddRule("MergeConflictPolicy <- 'ABORT' / 'OURS' / 'THEIRS'"));
	changes.push_back(GrammarChange::AddRule("MergeConflictOpt <- 'ON' 'CONFLICT' MergeConflictPolicy"));
	changes.push_back(GrammarChange::AddRule("MergeSnapshotSchemaOpt <- 'SCHEMA' ScenarioIdent"));
	changes.push_back(GrammarChange::AddRule("MergeSnapshotOpt <- 'SNAPSHOT' ScenarioIdent MergeSnapshotSchemaOpt?"));
	changes.push_back(GrammarChange::AddRule("MergeScenarioOpt <- MergeConflictOpt / MergeSnapshotOpt"));
	changes.push_back(GrammarChange::AddRule("MergeScenarioStmt <- 'MERGE' 'SCENARIO' ScenarioIdent MergeScenarioOpt*",
	                                         TransformMergeScenarioStmtProcess));
	changes.push_back(GrammarChange::PrependChoice("Statement", "MergeScenarioStmt"));

	// Tier 3: Zero-ATTACH AT (SCENARIO => ...), COMPARE SCENARIOS, IN SCENARIO
	changes.push_back(GrammarChange::AddRule("ScenarioAtClause <- 'AT' Parens('SCENARIO' '=>' Expression)"));
	changes.push_back(GrammarChange::AddRule(
	    "ScenarioAtTableRef <- TableAliasColon? BaseTableName TableAlias? ScenarioAtClause TableAlias? SampleClause?",
	    TransformScenarioAtTableRefProcess));
	changes.push_back(GrammarChange::PrependChoice("InnerTableRef", "ScenarioAtTableRef"));

	changes.push_back(GrammarChange::AddRule(
	    "CompareScenariosAtom <- 'COMPARE' 'SCENARIOS' Parens(List(ScenarioIdent)) 'AS' Parens(SelectStatementInternal)",
	    TransformCompareScenariosAtomProcess));
	changes.push_back(GrammarChange::PrependChoice("SelectAtom", "CompareScenariosAtom"));

	changes.push_back(
	    GrammarChange::AddRule("InScenarioBody <- Parens(SelectStatementInternal) / SelectStatementInternal"));
	changes.push_back(GrammarChange::AddRule("InScenarioAtom <- 'IN' 'SCENARIO' ScenarioIdent InScenarioBody",
	                                         TransformInScenarioAtomProcess));
	changes.push_back(GrammarChange::PrependChoice("SelectAtom", "InScenarioAtom"));

	// Tier 4: Ephemeral inline WHAT IF
	changes.push_back(GrammarChange::AddRule("WhatIfDmlList <- Statement (';'+ Statement)* ';'*"));
	changes.push_back(GrammarChange::AddRule(
	    "WhatIfCompareAtom <- 'WHAT' 'IF' Parens(WhatIfDmlList) 'COMPARE' Parens(SelectStatementInternal)",
	    TransformWhatIfCompareAtomProcess));
	changes.push_back(
	    GrammarChange::AddRule("WhatIfSelectAtom <- 'WHAT' 'IF' Parens(WhatIfDmlList) SelectStatementInternal",
	                           TransformWhatIfSelectAtomProcess));
	changes.push_back(GrammarChange::PrependChoice("SelectAtom", "WhatIfSelectAtom"));
	changes.push_back(GrammarChange::PrependChoice("SelectAtom", "WhatIfCompareAtom"));

	return changes;
}

class ScenarioGrammarExtension final : public GrammarExtension {
public:
	ScenarioGrammarExtension()
	    : GrammarExtension("scenario", "4-tier scenario branching, diff, merge, and ephemeral what-if SQL syntax") {
	}

	vector<GrammarChange> GetChanges() const override {
		return BuildScenarioGrammarChanges();
	}
};

class ScenarioDialectExtension final : public DialectExtension {
public:
	ScenarioDialectExtension() : DialectExtension("scenario") {
	}

	void ApplyGrammarChanges(GrammarChangesInput &input) override {
		for (const auto &change : BuildScenarioGrammarChanges()) {
			change.Apply(input.parsed_grammar);
		}
	}
};

bool IsAlreadyRegisteredException(const std::exception &ex) {
	return scenario_compat::IsException(ex, ExceptionType::INVALID_INPUT) &&
	       StringUtil::Contains(StringUtil::Lower(ex.what()), "already");
}

} // namespace

namespace ScenarioGrammar {

void Register(ExtensionLoader &loader) {
	auto &db = loader.GetDatabaseInstance();
	try {
		GrammarExtension::Register(db, make_shared_ptr<ScenarioGrammarExtension>());
	} catch (const std::exception &ex) {
		if (!IsAlreadyRegisteredException(ex)) {
			throw;
		}
	}
	try {
		DialectExtension::Register(DBConfig::GetConfig(db), make_shared_ptr<ScenarioDialectExtension>());
	} catch (const std::exception &ex) {
		if (!IsAlreadyRegisteredException(ex)) {
			throw;
		}
	}
}

} // namespace ScenarioGrammar

} // namespace duckdb

#else // !ANOFOX_SCENARIO_HAS_PEG_GRAMMAR

namespace duckdb {
namespace ScenarioGrammar {

void Register(ExtensionLoader &) {
}

} // namespace ScenarioGrammar
} // namespace duckdb

#endif // ANOFOX_SCENARIO_HAS_PEG_GRAMMAR
