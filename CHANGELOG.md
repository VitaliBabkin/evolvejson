# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [0.1.1] - 2026-06-19

### Fixed

- `backupOnSave` no longer creates a redundant backup when `autoRewriteOnChange`
  triggers a save immediately after a migration (`backupOnSave` during load already
  captured the pre-migration snapshot; the post-migration write is not a user change).

[0.1.1]: https://github.com/VitaliBabkin/evolvejson/releases/tag/v0.1.1

## [0.1.0] - 2026-05-03

Initial public release. Extracted from VBCppSDK after Phase 1–6 refactor.

### Features

- Versioned JSON config: load → migrate → typed access → safe save.
- Schema validation with `UnknownKeyPolicy` (`Keep` / `Warn` / `Drop`).
- Wildcard key ordering rules.
- Versioned `.bak` snapshots, atomic rewrite, skip-if-identical.
- Masking via case-insensitive key match: `dumpDocument` / `dumpSection` on
  `ConfigFile`, free `dumpMasked` for arbitrary JSON values.
- Hooks: `onBeforeSave` (control flow), `onAfterLoad` (diagnostic),
  `onUnknownKey` (diagnostic, schema-rule-bound).

### Dependencies

- `nlohmann-json` (header-only, single runtime dep).
- C++23 (mandatory; `std::expected` is used pervasively in the API).

[0.1.0]: https://github.com/VitaliBabkin/evolvejson/releases/tag/v0.1.0
