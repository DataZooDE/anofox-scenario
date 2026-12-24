#define DUCKDB_EXTENSION_MAIN

#include "anofox_scenario_extension.hpp"
#include "catalog/scenario_grammar.hpp"
#include "catalog/scenario_storage_extension.hpp"
#include "lifecycle/scenario_diff.hpp"
#include "lifecycle/scenario_lifecycle.hpp"
#include "lifecycle/scenario_syntax.hpp"
#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension_callback_manager.hpp"
#include "duckdb/planner/extension_callback.hpp"
#include "catalog/scenario_registry.hpp"
#include "catalog/scenario_macros.hpp"
#include "catalog/scenario_internal_guard.hpp"
#include "duckdb/main/connection_manager.hpp"
#include "anofox_scenario_banner.hpp"

#ifdef HAS_POSTHOG_TELEMETRY
#include "telemetry_duckdb.hpp"
#endif


#ifdef EXT_VERSION_ANOFOX_SCENARIO
#define ANOFOX_SCENARIO_BANNER_VERSION EXT_VERSION_ANOFOX_SCENARIO
#else
#define ANOFOX_SCENARIO_BANNER_VERSION "dev"
#endif

// Deliberately outside namespace duckdb: the banner library is DuckDB-agnostic
// and the guard macro refers to this object from every guarded source file.
const datazoo::BannerInfo ANOFOX_SCENARIO_BANNER {
    "anofox_scenario", ANOFOX_SCENARIO_BANNER_VERSION, "https://github.com/DataZooDE/anofox-scenario"};

namespace duckdb {

//! Every connection carries the scenario client state from the start: its
//! OnFinalizePrepare hook must see a connection's first statement too
//! (ScenarioClientState, write attribution)
class ScenarioConnectionCallback : public ExtensionCallback {
public:
	void OnConnectionOpened(ClientContext &context) override {
		ScenarioClientState::Get(context);
	}
};

static void LoadInternal(ExtensionLoader &loader) {
	loader.SetDescription("Git-like branching for analytical databases: attach isolated what-if scenarios as "
	                      "catalogs, edit them with ordinary SQL on copy-on-write delta storage, branch and "
	                      "freeze them, and diff scenarios against their origin or each other.");

	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());

	// ATTACH 'name' (TYPE scenario)
	StorageExtension::Register(config, "scenario", make_shared_ptr<ScenarioStorageExtension>());
	ExtensionCallbackManager::Get(loader.GetDatabaseInstance()).Register(make_shared_ptr<ScenarioConnectionCallback>());
	// connections opened before LOAD (including the loading one) never saw
	// the callback: give them the state now, so the internal-schema guard
	// covers them too
	for (auto &connection : ConnectionManager::Get(loader.GetDatabaseInstance()).GetConnectionList()) {
		if (connection) {
			ScenarioClientState::Get(*connection);
		}
	}
	// CALL scenario_create/drop/freeze/unfreeze + scenario_list()
	ScenarioLifecycle::RegisterFunctions(loader);
	// scenario_diff / scenario_diff_summary (streaming, bind-replaced)
	ScenarioDiff::RegisterFunctions(loader);
	ScenarioMacros::RegisterFunctions(loader);
	// CALL scenario_migrate(): legacy v0.1 layout -> registry v2
	ScenarioMigrate::RegisterFunctions(loader);
	// scenario_merge_preview + CALL scenario_merge (merge-back)
	ScenarioMergeBack::RegisterFunctions(loader);
	// Backing table functions (scenario_table, scenario_compare, scenario_eval, scenario_what_if)
	ScenarioSyntax::RegisterFunctions(loader);
	// DuckDB 2.0 PEG grammar & dialect extension ('scenario')
	ScenarioGrammar::Register(loader);

	// Merge-on-read tuning: up to this many updated/deleted keys, base rows
	// are matched against an in-memory hash set of those keys (lock-free,
	// scales with scan threads); above it, every base row probes the delta's
	// key index instead (bounded memory, serialized on the index lock)
	config.AddExtensionOption("anofox_scenario_suppression_hash_limit",
	                          "Maximum number of updated/deleted scenario keys per table for which scans suppress base "
	                          "rows through an in-memory hash set instead of per-row delta index probes",
	                          LogicalType::UBIGINT, Value::UBIGINT(4194304));

	// Internal-schema guard (#55): user SQL may read __anofox_scenario but not
	// write it or change its schema. Off only for backup/restore (IMPORT
	// DATABASE, COPY FROM DATABASE) and manual repair; combine the default
	// with SET lock_configuration = true to keep it on
	config.AddExtensionOption(ScenarioInternalGuard::SETTING_NAME,
	                          "Allow SQL statements to write to and change the schema of the internal "
	                          "__anofox_scenario schema (backup/restore, manual repair). Off by default: only the "
	                          "scenario functions and attached scenarios change scenario state",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(false));

	// PostHog telemetry (schema 2): envelope-only extension_loaded event.
	// Respects DATAZOO_DISABLE_TELEMETRY and the opt-out setting below.
#ifdef HAS_POSTHOG_TELEMETRY
	// Before any event: none is sent while enable_external_access is false.
	FollowExternalAccess(loader.GetDatabaseInstance());
	auto &telemetry = PostHogTelemetry::Instance();

	// Auto-disable telemetry in CI environments
	if (std::getenv("CI") || std::getenv("GITHUB_ACTIONS") || std::getenv("GITLAB_CI") ||
	    std::getenv("CIRCLECI") || std::getenv("TRAVIS") || std::getenv("JENKINS_URL") ||
	    std::getenv("BUILDKITE") || std::getenv("TEAMCITY_VERSION") ||
	    std::getenv("TF_BUILD") || std::getenv("CODEBUILD_BUILD_ID")) {
		telemetry.SetEnabled(false);
	}

	telemetry.SetAPIKey("phc_t3wwRLtpyEmLHYaZCSszG0MqVr74J6wnCrj9D41zk2t");
	telemetry.SetDuckDBVersion(DuckDB::LibraryVersion());
	telemetry.SetProduct("anofox_scenario", AnofoxScenarioExtension().Version(), "oss");
	telemetry.AssociateGroup("deployment", PostHogTelemetry::GetDistinctId());
	telemetry.CaptureExtensionLoad("anofox_scenario", AnofoxScenarioExtension().Version());

	// Register telemetry opt-out setting
	config.AddExtensionOption(
	    "anofox_scenario_telemetry_enabled",
	    "Enable or disable anonymous usage telemetry for anofox_scenario",
	    LogicalType::BOOLEAN,
	    Value::BOOLEAN(true),
	    [](ClientContext &context, SetScope scope, Value &parameter) {
		    PostHogTelemetry::Instance().SetEnabled(BooleanValue::Get(parameter));
	    });
#endif

	datazoo::RegisterBannerOption(loader);
	// Last, so a load that fails earlier never advertises itself. Silent unless
	// stderr is a terminal and the ~/.duckdb stamp is over a day old.
	datazoo::ShowBanner(ANOFOX_SCENARIO_BANNER);
}

void AnofoxScenarioExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

std::string AnofoxScenarioExtension::Name() {
	return "anofox_scenario";
}

std::string AnofoxScenarioExtension::Version() const {
#ifdef EXT_VERSION_ANOFOX_SCENARIO
	return EXT_VERSION_ANOFOX_SCENARIO;
#else
	return "";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(anofox_scenario, loader) {
	duckdb::LoadInternal(loader);
}
}
