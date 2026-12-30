// Copyright 2026-present Alibaba Inc.
// SPDX-License-Identifier: Apache-2.0
#include "ob_ext_statistics.h"
#include "arrow/type.h"
#include "paimon/common/utils/string_utils.h"
#include "paimon/core/casting/date_to_string_cast_executor.h"
#include "paimon/ob_external_table_plugin.h"

#include <limits>
#include <map>
#include <set>
#include <utility>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

namespace ob_ext_paimon {
namespace {
bool NonnegativeInteger(const rapidjson::Value &value, int64_t &result)
{
  bool ret = value.IsInt64() && value.GetInt64() >= 0;
  result = ret ? value.GetInt64() : -1;
  return ret;
}

bool IntegerMember(const rapidjson::Value &object, const char *key, int64_t &result)
{
  bool ret = false;
  result = -1;
  if (object.IsObject()) {
    const auto value = object.FindMember(key);
    ret = value != object.MemberEnd() && NonnegativeInteger(value->value, result);
  }
  return ret;
}

// Paimon ColStats stores DATE as signed epoch days. The host casts bounds
// from SQL text. Accept canonical ISO dates too, but never partial parses.
bool FormatDateBound(const std::string &value, std::string &formatted)
{
  bool ret = false;
  constexpr int32_t kFirstDay = -719162;  // 0001-01-01
  constexpr int32_t kLastDay = 2932896;   // 9999-12-31
  const auto days = paimon::StringUtils::StringToDate(value);
  if (days.ok() && days.value() >= kFirstDay && days.value() <= kLastDay) {
    auto text = paimon::DateToStringCastExecutor().Cast(
        paimon::Literal(paimon::FieldType::DATE, days.value()), arrow::utf8());
    if (text.ok()) {
      formatted = text.value().GetValue<std::string>();
      ret = value == formatted || value == std::to_string(days.value());
    }
  }
  return ret;
}
}  // namespace

int DecodeStatisticsFile(const std::string &json, StatisticsFile &stats)
{
  int ret = OB_EXT_SUCCESS;
  stats = StatisticsFile();
  rapidjson::Document doc;
  doc.Parse(json.data(), json.size());
  if (doc.HasParseError() || !doc.IsObject()
      || !IntegerMember(doc, "snapshotId", stats.snapshot_id)
      || !IntegerMember(doc, "schemaId", stats.schema_id)
      || !IntegerMember(doc, "mergedRecordCount", stats.row_count)) {
    ret = OB_EXT_INVALID_DATA;
  } else {
    const auto columns = doc.FindMember("colStats");
    if (columns != doc.MemberEnd() && !columns->value.IsObject()) {
      ret = OB_EXT_INVALID_DATA;
    } else if (columns != doc.MemberEnd()) {
      std::set<int32_t> field_ids;
      for (auto entry = columns->value.MemberBegin();
           ret == OB_EXT_SUCCESS && entry != columns->value.MemberEnd(); ++entry) {
        int64_t id = -1;
        StatisticsColumn column;
        if (!IntegerMember(entry->value, "colId", id)
            || id > std::numeric_limits<int32_t>::max()
            || !field_ids.insert(static_cast<int32_t>(id)).second) {
          ret = OB_EXT_INVALID_DATA;
        } else {
          column.field_id = static_cast<int32_t>(id);
          (void)IntegerMember(entry->value, "nullCount", column.null_count);
          (void)IntegerMember(entry->value, "distinctCount", column.ndv);
          (void)IntegerMember(entry->value, "avgLen", column.avg_len);
          (void)IntegerMember(entry->value, "maxLen", column.max_len);
          for (const auto &[key, value] : {std::make_pair("min", &column.minimum),
                                           std::make_pair("max", &column.maximum)}) {
            const auto bound = entry->value.FindMember(key);
            if (bound != entry->value.MemberEnd() && bound->value.IsString()) {
              value->assign(bound->value.GetString(), bound->value.GetStringLength());
            }
          }
          // Counts missing or invalid are independent unknown metrics.
          if (column.null_count > stats.row_count) {
            column.null_count = -1;
          }
          if (column.ndv > stats.row_count
              || (column.null_count >= 0 && column.ndv > stats.row_count - column.null_count)
              || (column.ndv == 0 && column.null_count >= 0
                  && column.null_count < stats.row_count)) {
            column.ndv = -1;
          }
          stats.columns.push_back(column);
        }
      }
    }
  }
  if (ret != OB_EXT_SUCCESS) {
    stats = StatisticsFile();
  }
  return ret;
}

int BuildStatisticsJson(const StatisticsFile &stats, const std::string &neutral_schema_json,
                        const std::string &catalog_context_json, std::string &output)
{
  int ret = OB_EXT_SUCCESS;
  output.clear();
  rapidjson::Document schema;
  rapidjson::Document context;
  schema.Parse(neutral_schema_json.data(), neutral_schema_json.size());
  context.Parse(catalog_context_json.data(), catalog_context_json.size());
  if (stats.row_count < 0 || schema.HasParseError() || !schema.IsObject()
      || !schema.HasMember(OB_EXT_K_COLUMNS) || !schema[OB_EXT_K_COLUMNS].IsArray()
      || context.HasParseError() || !context.IsObject() || context.MemberCount() == 0) {
    ret = OB_EXT_INVALID_DATA;
  } else {
    std::map<int64_t, std::string> types;
    for (const auto &field : schema[OB_EXT_K_COLUMNS].GetArray()) {
      int64_t id = -1;
      if (!IntegerMember(field, OB_EXT_K_FIELD_ID, id)
          || !field.HasMember(OB_EXT_K_EXT_TYPE) || !field[OB_EXT_K_EXT_TYPE].IsString()
          || !types.emplace(id, field[OB_EXT_K_EXT_TYPE].GetString()).second) {
        ret = OB_EXT_INVALID_DATA;
      }
    }
    if (ret == OB_EXT_SUCCESS) {
      rapidjson::Document doc;
      doc.SetObject();
      auto &allocator = doc.GetAllocator();
      doc.AddMember(rapidjson::StringRef(OB_EXT_K_STAT_VERSION), 1, allocator);
      doc.AddMember(rapidjson::StringRef(OB_EXT_K_STAT_SCOPE), "table", allocator);
      doc.AddMember(rapidjson::StringRef(OB_EXT_K_STAT_SOURCE), "external_analyze", allocator);
      doc.AddMember(rapidjson::StringRef(OB_EXT_K_STAT_ESTIMATE_ONLY), stats.estimate_only, allocator);
      rapidjson::Value copied_context;
      copied_context.CopyFrom(context, allocator);
      doc.AddMember(rapidjson::StringRef(OB_EXT_K_CATALOG_CONTEXT), copied_context, allocator);
      doc.AddMember(rapidjson::StringRef(OB_EXT_K_ROW_COUNT), stats.row_count, allocator);
      rapidjson::Value columns(rapidjson::kArrayType);
      for (const auto &source : stats.columns) {
        const auto type = types.find(source.field_id);
        if (type != types.end()) {
          rapidjson::Value column(rapidjson::kObjectType);
          column.AddMember(rapidjson::StringRef(OB_EXT_K_FIELD_ID), source.field_id, allocator);
          column.AddMember(rapidjson::StringRef(OB_EXT_K_EXT_TYPE),
              rapidjson::Value(type->second.data(), type->second.size(), allocator), allocator);
          if (source.null_count >= 0) {
            column.AddMember(rapidjson::StringRef(OB_EXT_K_STAT_NULL_COUNT), source.null_count, allocator);
          }
          if (source.ndv >= 0) {
            column.AddMember(rapidjson::StringRef(OB_EXT_K_STAT_NUM_DISTINCT), source.ndv, allocator);
            column.AddMember(rapidjson::StringRef(OB_EXT_K_STAT_NDV_IS_APPROXIMATE), true, allocator);
          }
          if (source.avg_len >= 0) { column.AddMember("avg_len", source.avg_len, allocator); }
          if (source.max_len >= 0) { column.AddMember("max_len", source.max_len, allocator); }
          if (!stats.estimate_only && !source.minimum.empty() && !source.maximum.empty()) {
            const bool date = type->second == "DATE";
            std::string min_date, max_date;
            if (!date || (FormatDateBound(source.minimum, min_date)
                          && FormatDateBound(source.maximum, max_date) && min_date <= max_date)) {
              const auto &lo = date ? min_date : source.minimum;
              const auto &hi = date ? max_date : source.maximum;
              column.AddMember("min", rapidjson::Value(lo.data(), lo.size(), allocator), allocator);
              column.AddMember("max", rapidjson::Value(hi.data(), hi.size(), allocator), allocator);
            }
          }
          columns.PushBack(column, allocator);
        }
      }
      doc.AddMember(rapidjson::StringRef(OB_EXT_K_COLUMNS), columns, allocator);
      rapidjson::StringBuffer buffer;
      rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
      doc.Accept(writer);
      output.assign(buffer.GetString(), buffer.GetSize());
    }
  }
  return ret;
}
}  // namespace ob_ext_paimon
