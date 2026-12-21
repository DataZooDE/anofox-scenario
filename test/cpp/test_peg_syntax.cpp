// DuckDB 2.0+ PEG grammar syntax SQLLogicTests (test/sql_peg/*.test_peg).
// Stored outside test/sql/*.test so DuckDB v1.5.6's auto-discovery does not run
// `SET active_grammar_extensions = ['scenario'];` where the setting does not exist.

#include "catch.hpp"

#ifndef ANOFOX_SCENARIO_HAS_PEG_GRAMMAR
#define ANOFOX_SCENARIO_HAS_PEG_GRAMMAR 0
#endif

#if !ANOFOX_SCENARIO_HAS_PEG_GRAMMAR

TEST_CASE("test/cpp/peg_syntax_skipped", "[anofox_scenario]") {
	SUCCEED("DuckDB 2.0+ PEG grammar tests skipped on DuckDB 1.5.x");
}

#else

#include "duckdb.hpp"
#include "duckdb/common/string_util.hpp"
#include "sqllogic_test_runner.hpp"
#include "test_config.hpp"
#include "test_helpers.hpp"

#include <string>

using namespace duckdb;

namespace {

struct ScopedTestDirOverride {
	TestConfiguration &config;
	ScopedTestDirOverride(TestConfiguration &config_p, const string &dir) : config(config_p) {
		config.SetTestDirOverride(dir);
	}
	~ScopedTestDirOverride() {
		config.ClearTestDirOverride();
	}
};

void RunPegSQLLogicTest(const string &rel_path) {
	const auto test_dir_path = TestDirectoryPath();
	const auto local_test_dir_path = LocalTestDirectoryPath();
	const string test_dir_absolute = TestMakeAbsolute(test_dir_path, TestGetCurrentDirectory());
	auto &test_config = TestConfiguration::Get();

	string initial_dbpath = test_config.GetInitialDBPath();
	test_config.ProcessPath(initial_dbpath, rel_path);
	if (!initial_dbpath.empty()) {
		auto test_path = StringUtil::Replace(initial_dbpath, test_dir_path, string());
		test_path = StringUtil::Replace(test_path, "\\", "/");
		auto components = StringUtil::Split(test_path, "/");
		components.pop_back();
		string total_path = test_dir_path;
		for (auto &component : components) {
			if (component.empty()) {
				continue;
			}
			total_path = TestJoinPath(total_path, component);
			TestCreateDirectory(total_path);
		}
	}

	ScopedTestDirOverride override_guard(test_config, test_dir_absolute);
	SQLLogicTestRunner runner(std::move(initial_dbpath));
	runner.output_sql = Catch::getCurrentContext().getConfig()->outputSQL();
	for (auto &kv : test_config.GetTestEnvMap()) {
		runner.environment_variables[kv.first] = kv.second;
	}
	runner.environment_variables["WORKING_DIR"] = TestGetCurrentDirectory();
	runner.environment_variables["TEST_NAME"] = rel_path;
	runner.environment_variables["TEST_NAME__NO_SLASH"] = StringUtil::Replace(rel_path, "/", "_");
	runner.environment_variables["TEST_ID"] = TestNameToId(rel_path);
	runner.environment_variables["TEMP_DIR"] = test_dir_absolute;
	runner.environment_variables["LOCAL_TEMP_DIR"] =
	    (local_test_dir_path == test_dir_path) ? test_dir_absolute : local_test_dir_path;
	runner.environment_variables["TEMP_DIR_ABSOLUTE"] = test_dir_absolute;
	runner.environment_variables["CATALOG_DIR"] = test_dir_absolute + "/" + runner.environment_variables["TEST_UUID"];

	runner.ExecuteFile(string(ANOFOX_SCENARIO_SOURCE_DIR) + "/" + rel_path);
}

} // namespace

TEST_CASE("test/cpp/peg_grammar_activation", "[anofox_scenario]") {
	RunPegSQLLogicTest("test/sql_peg/scenario_grammar_activation.test_peg");
}

TEST_CASE("test/cpp/peg_ddl_syntax", "[anofox_scenario]") {
	RunPegSQLLogicTest("test/sql_peg/scenario_ddl_syntax.test_peg");
}

TEST_CASE("test/cpp/peg_diff_merge_syntax", "[anofox_scenario]") {
	RunPegSQLLogicTest("test/sql_peg/scenario_diff_merge_syntax.test_peg");
}

TEST_CASE("test/cpp/peg_tier3_reads", "[anofox_scenario]") {
	RunPegSQLLogicTest("test/sql_peg/scenario_tier3_reads.test_peg");
}

TEST_CASE("test/cpp/peg_what_if", "[anofox_scenario]") {
	RunPegSQLLogicTest("test/sql_peg/scenario_what_if.test_peg");
}

TEST_CASE("test/cpp/peg_anofox_domains", "[anofox_scenario]") {
	RunPegSQLLogicTest("test/sql_peg/scenario_anofox_domains.test_peg");
}

TEST_CASE("test/cpp/peg_exploratory_fixes", "[anofox_scenario]") {
	RunPegSQLLogicTest("test/sql_peg/scenario_exploratory_fixes.test_peg");
}

#endif
