/**
 * Copyright (c) 2026 OceanBase
 * SPDX-License-Identifier: Apache-2.0
 */

/// \file ob_external_table_protocol.h
/// \brief Control-plane vocabulary for the external-table plugin contract —
/// the PROTOCOL plane, split out of ob_external_table_plugin.h (the ABI
/// plane: vtable layout, host API, ABI version). Two kinds of vocabulary:
///   - contract errnos (OB_EXT_*): int values returned across the boundary;
///   - JSON field names (OB_EXT_K_*): keys of the control-plane documents.
///
/// Neither affects binary compatibility: no struct layout, function
/// signature, or entry symbol is involved, and independently compiled
/// OB/plugin builds tolerate unknown/missing JSON keys by design. Evolve this
/// file freely (new errno, new JSON key); ob_external_table_plugin.h and its
/// ABI version only change on true binary-contract changes.

#ifndef OB_EXTERNAL_TABLE_PROTOCOL_H
#define OB_EXTERNAL_TABLE_PROTOCOL_H

// =============================================================================
// Contract errnos — the only error values that may cross the boundary, shared by
// OB and every plugin as the single source of truth. The values are OB errnos
// VERBATIM (deps/oblib/src/lib/ob_errno.h): OB assigns a plugin's return directly
// to `ret` with no translation layer, and a plugin compiles WITHOUT ob_errno.h,
// so both sides MUST reference these constants rather than re-defining the
// numbers locally. OB compile-time-checks the equality (see the static_asserts
// in ob_ext_plugin_loader.cpp); never add a value here that is not an OB errno.
// =============================================================================
enum {
  OB_EXT_SUCCESS                = 0,      // == OB_SUCCESS
  OB_EXT_INVALID_ARGUMENT       = -4002,  // == OB_INVALID_ARGUMENT
  OB_EXT_NOT_SUPPORTED          = -4007,  // == OB_NOT_SUPPORTED
  OB_EXT_IO_ERROR               = -4009,  // == OB_IO_ERROR
  OB_EXT_ALLOCATE_MEMORY_FAILED = -4013,  // == OB_ALLOCATE_MEMORY_FAILED
  OB_EXT_ERR_UNEXPECTED         = -4016,  // == OB_ERR_UNEXPECTED
  OB_EXT_ENTRY_NOT_EXIST        = -4018,  // == OB_ENTRY_NOT_EXIST
  OB_EXT_FILE_NOT_EXIST         = -4027,  // == OB_FILE_NOT_EXIST
  OB_EXT_DESERIALIZE_ERROR      = -4034,  // == OB_DESERIALIZE_ERROR
  OB_EXT_DIR_NOT_EXIST          = -4066,  // == OB_DIR_NOT_EXIST
  OB_EXT_INVALID_DATA           = -4070,  // == OB_INVALID_DATA
  OB_EXT_OLD_SCHEMA_VERSION     = -4177,  // == OB_OLD_SCHEMA_VERSION
};

// =============================================================================
// Control-plane JSON field names — the single source of truth.
// OB and every plugin MUST reference these constants (not bare string literals)
// when producing or consuming the schema / scan-tasks JSON, so a typo or rename
// is a compile error at this one definition instead of a silent runtime mismatch.
// `static const char *const` is valid in both C and C++ (internal linkage; one
// copy per TU, negligible for this handful of short literals). Unknown keys in
// an input document are NOT silently ignored — OB logs a loud WARN; required
// keys missing/type-mismatched are a hard error.
// =============================================================================
static const char *const OB_EXT_K_COLUMNS     = "columns";   // schema: top array
static const char *const OB_EXT_K_FIELD_ID    = "field_id";  // schema column
static const char *const OB_EXT_K_NAME        = "name";      // schema column
static const char *const OB_EXT_K_EXT_TYPE    = "ext_type";  // schema column
static const char *const OB_EXT_K_PRECISION   = "precision"; // schema column
static const char *const OB_EXT_K_SCALE       = "scale";     // schema column
static const char *const OB_EXT_K_LENGTH      = "length";    // schema column
static const char *const OB_EXT_K_NULLABLE    = "nullable";  // schema column
static const char *const OB_EXT_K_CHILDREN    = "children";  // schema column (ARRAY element) | predicate node children
// schema: top-level array of partition column names. OB uses it to define the
// standard external-table partition tuple. Empty/absent => no partition columns.
static const char *const OB_EXT_K_PARTITION_KEYS = "partition_keys";
// Opaque plugin-defined blob from load_schema (T0). OB stores it verbatim and
// passes it back inside options_json at plan_create and reader_create (raw
// JSON object under OB_EXT_K_CATALOG_CONTEXT); the plugin interprets it
// (schema version, etc.).
static const char *const OB_EXT_K_CATALOG_CONTEXT = "catalog_context";
static const char *const OB_EXT_K_TASKS       = "tasks";     // scan tasks: top array
// plan_create result: plugin proved that partition_filter_json was fully
// converted and installed in its planner. Missing/false keeps the OB residual.
static const char *const OB_EXT_K_PARTITION_FILTER_APPLIED = "partition_filter_applied";
static const char *const OB_EXT_K_ROW_COUNT   = "row_count"; // scan task or OB file
static const char *const OB_EXT_K_BYTE_SIZE   = "byte_size"; // scan task
// Opaque plugin-owned serialized split encoded as Base64 for JSON transport.
// OB preserves the enclosing task JSON and passes it back to the plugin reader.
static const char *const OB_EXT_K_PLUGIN_SPLIT = "plugin_split";
// scan task: canonical schema partition-key order; field_id identifies each value.
static const char *const OB_EXT_K_PARTITION_VALUES = "partition_values";
// scan task: reserved generic fields (OB reads row_count/byte_size today; the
// rest OB learns to exploit incrementally). All are known keys — the strict
// unknown-key WARN must not fire on them.
// Scan task uses []; OB file scan uses [{"path","byte_size","row_count",...}].
static const char *const OB_EXT_K_FILES       = "files";
static const char *const OB_EXT_K_MIN_MAX     = "min_max";   // scan task: {"<col_idx>":["lo","hi"]}
static const char *const OB_EXT_K_SPLITTABLE  = "splittable";// scan task
// OB file-reader command qualified atomically per original split. Absence selects
// the plugin reader; a valid v1 descriptor selects OB Parquet/ORC execution.
// All files in one descriptor use one physical format and contain no delete rows.
// PK tables additionally require Parquet and known zero delete counts; their
// internal PK columns are not projected. OB maps requested business columns by
// name, case-insensitively.
static const char *const OB_EXT_K_OB_FILE_SCAN           = "ob_file_scan";
static const char *const OB_EXT_K_OB_FILE_SCAN_VERSION   = "version";
static const char *const OB_EXT_K_OB_FILE_SCAN_FORMAT    = "file_format";
static const char *const OB_EXT_K_OB_FILE_SCAN_PATH      = "path";
static const char *const OB_EXT_K_OB_FILE_SCAN_BYTE_SIZE = "byte_size";
// Optional positive int64 file-content version. Absence retains storage stat.
static const char *const OB_EXT_K_OB_FILE_SCAN_CACHE_VERSION = "cache_version";
// Optional bool on ob_file_scan: true when files[].row_count is exact for native count fast path.
static const char *const OB_EXT_K_OB_FILE_SCAN_EXACT_ROW_COUNT = "exact_row_count";
// ob_file_scan version 2: Parquet or ORC files with at least one Paimon Bitmap32 DV.
// Each optional DV object has path, offset, length and optional cardinality.
static const char *const OB_EXT_K_PAIMON_DV = "paimon_deletion_vector";
static const char *const OB_EXT_K_OFFSET = "offset";
static const char *const OB_EXT_K_CARDINALITY = "cardinality";
// read_projection (OB->plugin): {"field_ids":[..]} (null/absent -> read all).
static const char *const OB_EXT_K_FIELD_IDS   = "field_ids";
static const char *const OB_EXT_K_BATCH_SIZE = "batch_size"; // optional positive int32
// Opt-in exact source file URL per emitted row; appended as a dictionary column.
static const char *const OB_EXT_K_FILE_URL = "include_file_url";
static const char *const OB_EXT_FILE_URL_FIELD = "__ob_ext_file_url";

// Predicate-tree JSON (OB->plugin), shared by predicate_json and
// partition_filter_json. See the protocol comment in ob_external_table_plugin.h
// for the grammar.
static const char *const OB_EXT_K_KIND    = "kind";     // lit/col/cmp/in/not_in/is_null/is_not_null/and/or/not/expr
static const char *const OB_EXT_K_OP      = "op";       // cmp: eq/ne/lt/le/gt/ge
static const char *const OB_EXT_K_OP_ID   = "op_id";    // expr: OB operator id, advisory
static const char *const OB_EXT_K_RESULT_TYPE_ID = "result_type_id"; // planning expr/col/lit: OB result type id; optional at reader time
static const char *const OB_EXT_K_COMPARE_COLLATION = "compare_collation"; // expr: binary string comparison
static const char *const OB_EXT_K_COL_IDX = "col_idx"; // col node: column field_id (informational)
static const char *const OB_EXT_K_COLLATION = "collation"; // col node: effective comparison collation for string predicates
static const char *const OB_EXT_K_VALUE   = "value";    // lit node: value as string
// Optional partition_filter_json root from ObPreRangeGraph:
// {"kind":"range_set","columns":[{"name":"p","ext_type":"DATE",
//   "ranges":[{"lower":"1994-01-01","lower_inclusive":true,
//              "upper":"1995-01-01","upper_inclusive":false}]}]}
// Ranges within a column are ORed; columns are ANDed. Missing endpoint means
// unbounded, and its inclusive flag must also be absent. A plugin must apply
// every range exactly before reporting partition_filter_applied; otherwise it
// must reject this kind and let OB keep its residual predicate.
static const char *const OB_EXT_KIND_RANGE_SET = "range_set";
static const char *const OB_EXT_K_RANGES = "ranges";
static const char *const OB_EXT_K_LOWER = "lower";
static const char *const OB_EXT_K_UPPER = "upper";
static const char *const OB_EXT_K_LOWER_INCLUSIVE = "lower_inclusive";
static const char *const OB_EXT_K_UPPER_INCLUSIVE = "upper_inclusive";

// Recognize-context JSON (OB->plugin, catalog format detection). Passed to the
// optional recognize_table slot so each format owns its own detection rules.
static const char *const OB_EXT_K_CATALOG_TYPE  = "catalog_type";   // "filesystem" | "hms"
static const char *const OB_EXT_K_DIRS          = "dirs";           // filesystem: child dir names
static const char *const OB_EXT_K_OUTPUT_FORMAT = "output_format";  // hms: sd.outputFormat

// options_json (OB->plugin) per-plan-call JSON object. Known OB keys:
//   "location", "access_info" — structural (plugin skips when building scan opts)
//   OB_EXT_K_CATALOG_CONTEXT — opaque object from load_schema (plugin-only)
//   OB_EXT_K_EXT_OPTIONS — per-query tuning blob (nested object, merged flat)
//   OB_EXT_K_BLOCK_SAMPLE — optional bool; true when planning a SAMPLE BLOCK scan
// OB passes ext_options and catalog_context as verbatim JSON fragments.
static const char *const OB_EXT_K_EXT_OPTIONS  = "ext_options";
static const char *const OB_EXT_K_BLOCK_SAMPLE = "block_sample";

// Optional plan_create summary. Logical counts and total_file_count describe
// the partition-only scan, before data predicates; retained_* describe the
// actual tasks after data-file pruning. Counts are non-negative JSON integers.
// An absent summary means unknown, not an empty table.
static const char *const OB_EXT_K_STAT_VERSION = "version";
static const char *const OB_EXT_K_STAT_SCOPE = "scope";
static const char *const OB_EXT_K_STAT_SOURCE = "source";
// The plugin verifies table, branch and schema compatibility. Historical
// statistics can estimate column metrics but cannot describe current rows or bounds.
static const char *const OB_EXT_K_STAT_ESTIMATE_ONLY = "estimate_only";
static const char *const OB_EXT_K_STAT_NULL_COUNT = "null_count";
static const char *const OB_EXT_K_STAT_NUM_DISTINCT = "num_distinct";
static const char *const OB_EXT_K_STAT_NDV_IS_APPROXIMATE = "ndv_is_approximate";

static const char *const OB_EXT_K_PLAN_SUMMARY = "plan_summary";
static const char *const OB_EXT_K_SNAPSHOT_ID = "snapshot_id";
static const char *const OB_EXT_K_EXACT_MERGED_ROWS = "exact_merged_rows";
static const char *const OB_EXT_K_UNMERGED_RAW_ROWS = "unmerged_raw_rows";
static const char *const OB_EXT_K_TOTAL_FILE_COUNT = "total_file_count";
static const char *const OB_EXT_K_EST_SAMPLE_BLOCKS = "est_sample_blocks";
static const char *const OB_EXT_K_RETAINED_FILE_COUNT = "retained_file_count";
static const char *const OB_EXT_K_RETAINED_TOTAL_BYTES = "retained_total_bytes";
static const char *const OB_EXT_K_IS_PK_TABLE = "is_pk_table";
static const char *const OB_EXT_K_IS_NATIVE_DIRECT_READ = "is_native_direct_read";
static const char *const OB_EXT_K_SUPPORTS_FILE_SAMPLE = "supports_file_sample";
static const char *const OB_EXT_K_SUPPORTS_BLOCK_SAMPLE = "supports_block_sample";
static const char *const OB_EXT_K_SUPPORTS_FAST_SAMPLE = "supports_fast_sample";
static const char *const OB_EXT_K_SUPPORTS_ROW_SAMPLE = "supports_row_sample";
static const char *const OB_EXT_K_SUPPORTS_LIMIT_PUSHDOWN = "supports_limit_pushdown";
static const char *const OB_EXT_K_SAMPLE_BLOCK_PERCENT = "sample_block_percent";
static const char *const OB_EXT_K_SAMPLE_SEED = "sample_seed";
static const char *const OB_EXT_K_PLUGIN_SAMPLED = "plugin_sampled";

#endif  // OB_EXTERNAL_TABLE_PROTOCOL_H
