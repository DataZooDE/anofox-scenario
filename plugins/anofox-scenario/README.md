# anofox-scenario Claude Code Plugin

Installable skills for the [`anofox_scenario`](../../README.md) DuckDB extension (v2026.12.21).
Every SQL example inside these skills is verified against the release build by
`make check-docs`.

## Install

```text
/plugin marketplace add DataZooDE/anofox-scenario
/plugin install anofox-scenario@anofox-scenario
```

For in-repo testing: `claude --plugin-dir ./plugins/anofox-scenario`.

## Skills

| Skill | Use it to |
|---|---|
| [`anofox-scenario-what-if`](skills/anofox-scenario-what-if/SKILL.md) | Model plan variants (S&OP, budgets), branch them, run `COMPARE SCENARIOS`, `AT (SCENARIO => ...)`, ephemeral `WHAT IF`, and forecast per scenario |
| [`anofox-scenario-safe-change`](skills/anofox-scenario-safe-change/SKILL.md) | Dry-run bulk DML / `MERGE INTO` / mapping macros, review `DIFF SCENARIO` and `PREVIEW MERGE SCENARIO`, resolve 3-way drift conflicts |
| [`anofox-scenario-snapshot-audit`](skills/anofox-scenario-snapshot-audit/SKILL.md) | Freeze materialized or DuckLake baselines, pin mapping macro schemas, diff vs live actuals, keep append-only audit logs |
| [`anofox-scenario-reference`](skills/anofox-scenario-reference/SKILL.md) | Look up all 17 functions, 4-tier SQL syntax, settings, transactions, concurrency, and error → cause → fix |
