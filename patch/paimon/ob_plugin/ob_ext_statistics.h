// Copyright 2026-present Alibaba Inc.
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ob_ext_paimon {

struct StatisticsColumn {
  int32_t field_id = -1;
  int64_t null_count = -1;
  int64_t ndv = -1;
  int64_t avg_len = -1;
  int64_t max_len = -1;
  std::string minimum, maximum;
};

struct StatisticsFile {
  int64_t snapshot_id = -1;
  int64_t schema_id = -1;
  int64_t row_count = -1;
  bool estimate_only = false;
  std::vector<StatisticsColumn> columns;
};

// Paimon Statistics/ColStats serialize to UTF-8 JSON, not manifest Avro.
int DecodeStatisticsFile(const std::string &json, StatisticsFile &stats);

// neutral_schema_json comes from the pinned schema through build_schema_json.
// Field IDs, never column names/positions, connect external metrics to schema.
int BuildStatisticsJson(const StatisticsFile &stats,
                        const std::string &neutral_schema_json,
                        const std::string &catalog_context_json,
                        std::string &output);

}  // namespace ob_ext_paimon
