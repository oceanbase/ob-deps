// Copyright 2026-present Alibaba Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "ob_ext_scan_task_producer.h"

#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <gtest/gtest.h>
#include <rapidjson/document.h>

#include "paimon/common/data/binary_row.h"
#include "paimon/common/data/binary_row_writer.h"
#include "paimon/core/io/data_file_meta.h"
#include "paimon/core/global_index/indexed_split_impl.h"
#include "paimon/core/manifest/file_source.h"
#include "paimon/core/table/source/fallback_data_split.h"
#include "paimon/core/schema/table_schema.h"
#include "paimon/core/stats/simple_stats.h"
#include "paimon/core/table/source/data_split_impl.h"
#include "paimon/core/table/source/plan_impl.h"
#include "paimon/memory/memory_pool.h"
#include "paimon/defs.h"
#include "paimon/ob_external_table_plugin.h"

namespace ob_ext_paimon
{
namespace
{

TEST(ObExtScanTaskProducerTest, EmptyPlanWithoutSnapshotSchema)
{
  ObExtTableHostApi host = {};
  std::string tasks_json;

  ASSERT_EQ(OB_EXT_SUCCESS,
            ScanTaskProducer::Produce(
                paimon::PlanImpl::EmptyPlan(), paimon::GetDefaultPool(), nullptr, {}, false,
                &host, tasks_json));
  rapidjson::Document result;
  result.Parse(tasks_json.data(), tasks_json.size());
  ASSERT_FALSE(result.HasParseError());
  ASSERT_TRUE(result.IsObject());
  ASSERT_TRUE(result.HasMember(OB_EXT_K_PARTITION_FILTER_APPLIED));
  ASSERT_TRUE(result[OB_EXT_K_PARTITION_FILTER_APPLIED].IsBool());
  EXPECT_FALSE(result[OB_EXT_K_PARTITION_FILTER_APPLIED].GetBool());
  ASSERT_TRUE(result.HasMember(OB_EXT_K_TASKS));
  ASSERT_TRUE(result[OB_EXT_K_TASKS].IsArray());
  EXPECT_TRUE(result[OB_EXT_K_TASKS].Empty());
}

paimon::BinaryRow MakeStringPartition(const std::vector<std::optional<std::string>> &values)
{
  auto pool = paimon::GetDefaultPool();
  paimon::BinaryRow row(static_cast<int32_t>(values.size()));
  paimon::BinaryRowWriter writer(&row, 0, pool.get());
  for (size_t i = 0; i < values.size(); ++i) {
    if (values[i].has_value()) {
      writer.WriteString(static_cast<int32_t>(i),
                         paimon::BinaryString::FromString(*values[i], pool.get()));
    } else {
      writer.SetNullAt(static_cast<int32_t>(i));
    }
  }
  writer.Complete();
  return row;
}

class NativeFileFormatTest : public ::testing::TestWithParam<const char *>
{};

TEST_P(NativeFileFormatTest, EmitsPartitionTupleAndMultiFileObFileScan)
{
  const std::string format = GetParam();
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("dt", arrow::utf8()),
                        arrow::field("region", arrow::utf8())}),
      {"dt", "region"}, {}, {});
  ASSERT_TRUE(schema_result.ok()) << schema_result.status().ToString();
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
  auto first_file_result = paimon::DataFileMeta::ForAppend(
      "a." + format, 10, 3, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
      paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
  ASSERT_TRUE(first_file_result.ok()) << first_file_result.status().ToString();
  auto second_file_result = paimon::DataFileMeta::ForAppend(
      "b." + format, 20, 4, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
      paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
  ASSERT_TRUE(second_file_result.ok()) << second_file_result.status().ToString();
  first_file_result.value()->creation_time = paimon::Timestamp(1737111915429LL, 0);
  second_file_result.value()->creation_time = paimon::Timestamp(1737111915430LL, 0);
  paimon::DataSplitImpl::Builder split_builder(
      MakeStringPartition({"2025/01", std::nullopt}),
      0,
      "oss://bucket/table/dt=2025%2F01/region=__DEFAULT_PARTITION__/bucket-0",
      {std::move(first_file_result).value(), std::move(second_file_result).value()});
  auto split_result = split_builder.RawConvertible(true).Build();
  ASSERT_TRUE(split_result.ok()) << split_result.status().ToString();
  std::shared_ptr<paimon::DataSplit> data_split = std::move(split_result).value();
  ASSERT_TRUE(data_split->RawConvertible());
  std::shared_ptr<paimon::Split> split = data_split;
  std::shared_ptr<paimon::Plan> plan = std::make_shared<paimon::PlanImpl>(
      std::optional<int64_t>(0), std::vector<std::shared_ptr<paimon::Split>>{split});

  ObExtTableHostApi host = {};
  std::string tasks_json = "stale tasks";
  EXPECT_EQ(OB_EXT_INVALID_DATA,
            ScanTaskProducer::Produce(
                plan, paimon::GetDefaultPool(), nullptr, {}, false, &host, tasks_json));
  EXPECT_TRUE(tasks_json.empty());
  ASSERT_EQ(
      OB_EXT_SUCCESS,
      ScanTaskProducer::Produce(
          plan, paimon::GetDefaultPool(), schema, {}, false, &host, tasks_json));

  rapidjson::Document result;
  result.Parse(tasks_json.data(), tasks_json.size());
  ASSERT_FALSE(result.HasParseError());
  ASSERT_TRUE(result.HasMember(OB_EXT_K_TASKS));
  EXPECT_FALSE(result[OB_EXT_K_PARTITION_FILTER_APPLIED].GetBool());
  const rapidjson::Value &tasks = result[OB_EXT_K_TASKS];
  ASSERT_EQ(1U, tasks.Size());
  EXPECT_EQ(7, tasks[0][OB_EXT_K_ROW_COUNT].GetInt64());
  EXPECT_EQ(30, tasks[0][OB_EXT_K_BYTE_SIZE].GetInt64());
  EXPECT_GT(tasks[0][OB_EXT_K_PLUGIN_SPLIT].GetStringLength(), 0U);

  const rapidjson::Value &partition_values = tasks[0][OB_EXT_K_PARTITION_VALUES];
  ASSERT_EQ(2U, partition_values.Size());
  EXPECT_EQ(schema->GetField("dt").value().Id(),
            partition_values[0][OB_EXT_K_FIELD_ID].GetInt());
  EXPECT_STREQ("2025/01", partition_values[0][OB_EXT_K_VALUE].GetString());
  EXPECT_TRUE(partition_values[1][OB_EXT_K_VALUE].IsNull());
  const rapidjson::Value &ob_file_scan = tasks[0][OB_EXT_K_OB_FILE_SCAN];
  EXPECT_EQ(1, ob_file_scan[OB_EXT_K_OB_FILE_SCAN_VERSION].GetInt());
  EXPECT_STREQ(format.c_str(), ob_file_scan[OB_EXT_K_OB_FILE_SCAN_FORMAT].GetString());
  if (format == "parquet") {
    ASSERT_TRUE(ob_file_scan.HasMember(OB_EXT_K_OB_FILE_SCAN_EXACT_ROW_COUNT));
    EXPECT_TRUE(ob_file_scan[OB_EXT_K_OB_FILE_SCAN_EXACT_ROW_COUNT].GetBool());
  } else {
    EXPECT_FALSE(ob_file_scan.HasMember(OB_EXT_K_OB_FILE_SCAN_EXACT_ROW_COUNT));
  }
  const rapidjson::Value &ob_files = ob_file_scan[OB_EXT_K_FILES];
  ASSERT_EQ(2U, ob_files.Size());
  EXPECT_EQ(3, ob_files[0][OB_EXT_K_ROW_COUNT].GetInt64());
  EXPECT_EQ(4, ob_files[1][OB_EXT_K_ROW_COUNT].GetInt64());
  EXPECT_EQ(1737111915429LL, ob_files[0][OB_EXT_K_OB_FILE_SCAN_CACHE_VERSION].GetInt64());
  EXPECT_EQ(1737111915430LL, ob_files[1][OB_EXT_K_OB_FILE_SCAN_CACHE_VERSION].GetInt64());
}

TEST(ObExtScanTaskProducerTest, NormalizesLocalFileUrlForObFileScan)
{
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("id", arrow::int64())}), {}, {}, {});
  ASSERT_TRUE(schema_result.ok());
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
  const std::vector<std::pair<std::string, std::string>> paths = {
      {"file:/fixture/a.parquet", "file:///fixture/a.parquet"},
      {"file:///fixture/a.parquet", "file:///fixture/a.parquet"},
      {"oss://bucket/fixture/a.parquet", "oss://bucket/fixture/a.parquet"}};
  for (const auto &path : paths) {
    SCOPED_TRACE(path.first);
    auto file = paimon::DataFileMeta::ForAppend(
        "a.parquet", 10, 1, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
        paimon::FileSource::Append(), std::nullopt, std::optional<std::string>(path.first),
        std::nullopt, std::nullopt);
    ASSERT_TRUE(file.ok());
    paimon::DataSplitImpl::Builder builder(
        paimon::BinaryRow::EmptyRow(), 0, "/fixture/bucket-0", {file.value()});
    auto split = builder.RawConvertible(true).Build();
    ASSERT_TRUE(split.ok());
    auto plan = std::make_shared<paimon::PlanImpl>(
        std::optional<int64_t>(0),
        std::vector<std::shared_ptr<paimon::Split>>{std::move(split).value()});
    ObExtTableHostApi host = {};
    std::string tasks_json;
    ASSERT_EQ(OB_EXT_SUCCESS, ScanTaskProducer::Produce(
        plan, paimon::GetDefaultPool(), schema, {}, false, &host, tasks_json));
    rapidjson::Document result;
    result.Parse(tasks_json.data(), tasks_json.size());
    ASSERT_FALSE(result.HasParseError());
    ASSERT_TRUE(result.HasMember(OB_EXT_K_TASKS));
    const auto &tasks = result[OB_EXT_K_TASKS];
    ASSERT_EQ(1U, tasks.Size());
    ASSERT_TRUE(tasks[0].HasMember(OB_EXT_K_OB_FILE_SCAN));
    const auto &files = tasks[0][OB_EXT_K_OB_FILE_SCAN][OB_EXT_K_FILES];
    ASSERT_EQ(1U, files.Size());
    EXPECT_EQ(path.second, files[0][OB_EXT_K_OB_FILE_SCAN_PATH].GetString());
  }
}

TEST(ObExtScanTaskProducerTest, StringPartitionUsesSplitValueInsteadOfDirectory)
{
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("c", arrow::utf8())}), {"c"}, {}, {});
  ASSERT_TRUE(schema_result.ok());
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
  const std::vector<std::optional<std::string>> cases = {
      std::nullopt, "", " ", "   ", "__DEFAULT_PARTITION__", std::string("a\0b", 3)};
  for (const auto &value : cases) {
    for (bool indexed : {false, true}) {
      auto file = paimon::DataFileMeta::ForAppend(
          "a.parquet", 10, 1, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
          paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
      ASSERT_TRUE(file.ok());
      paimon::DataSplitImpl::Builder builder(
          MakeStringPartition({value}), 0,
          "/fixture/c=__DEFAULT_PARTITION__/bucket-0", {file.value()});
      auto split_result = builder.RawConvertible(true).Build();
      ASSERT_TRUE(split_result.ok());
      auto data_split = std::dynamic_pointer_cast<paimon::DataSplitImpl>(split_result.value());
      ASSERT_NE(nullptr, data_split);
      std::shared_ptr<paimon::Split> split = data_split;
      if (indexed) {
        split = std::make_shared<paimon::IndexedSplitImpl>(
            data_split, std::vector<paimon::Range>{paimon::Range(0, 0)});
      }
      auto plan = std::make_shared<paimon::PlanImpl>(
          std::optional<int64_t>(0), std::vector<std::shared_ptr<paimon::Split>>{split});
      ObExtTableHostApi host = {};
      std::string tasks_json;
      ASSERT_EQ(OB_EXT_SUCCESS, ScanTaskProducer::Produce(
          plan, paimon::GetDefaultPool(), schema, {}, false, &host, tasks_json));
      rapidjson::Document result;
      result.Parse(tasks_json.data(), tasks_json.size());
      ASSERT_FALSE(result.HasParseError());
      const auto &actual = result[OB_EXT_K_TASKS][0][OB_EXT_K_PARTITION_VALUES][0][OB_EXT_K_VALUE];
      if (!value.has_value()) {
        EXPECT_TRUE(actual.IsNull());
      } else {
        ASSERT_TRUE(actual.IsString());
        EXPECT_EQ(*value, std::string(actual.GetString(), actual.GetStringLength()));
      }
    }
  }
}

TEST(ObExtScanTaskProducerTest, StringPartitionRejectsWrongArity)
{
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("c", arrow::utf8())}), {"c"}, {}, {});
  ASSERT_TRUE(schema_result.ok());
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
  auto file = paimon::DataFileMeta::ForAppend(
      "a.parquet", 10, 1, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
      paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
  ASSERT_TRUE(file.ok());
  paimon::DataSplitImpl::Builder builder(
      paimon::BinaryRow::EmptyRow(), 0,
      "/fixture/c=__DEFAULT_PARTITION__/bucket-0", {file.value()});
  auto split_result = builder.RawConvertible(true).Build();
  ASSERT_TRUE(split_result.ok());
  auto plan = std::make_shared<paimon::PlanImpl>(
      std::optional<int64_t>(0),
      std::vector<std::shared_ptr<paimon::Split>>{std::move(split_result).value()});
  ObExtTableHostApi host = {};
  std::string tasks_json;
  EXPECT_EQ(OB_EXT_INVALID_DATA, ScanTaskProducer::Produce(
      plan, paimon::GetDefaultPool(), schema, {}, false, &host, tasks_json));
  EXPECT_TRUE(tasks_json.empty());
}

TEST(ObExtScanTaskProducerTest, FileCacheVersionIndependentOfPlanSnapshot)
{
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("id", arrow::int64())}), {}, {}, {});
  ASSERT_TRUE(schema_result.ok()) << schema_result.status().ToString();
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
  for (const char *file_name : {"a.parquet", "a.orc"}) {
    auto file_result = paimon::DataFileMeta::ForAppend(
        file_name, 10, 3, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
        paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
    ASSERT_TRUE(file_result.ok()) << file_result.status().ToString();
    const auto file = std::move(file_result).value();
    // The first two plans retain the same immutable file. The last case checks
    // that the token follows file metadata rather than a constant per table.
    for (int64_t snapshot_id : {101, 102, 103}) {
      const int64_t creation_time = 1737111915429LL + (snapshot_id == 103 ? 1 : 0);
      file->creation_time = paimon::Timestamp(creation_time, 0);
      paimon::DataSplitImpl::Builder builder(
          paimon::BinaryRow::EmptyRow(), 0, "oss://bucket/table/bucket-0", {file});
      auto split_result = builder.RawConvertible(true).Build();
      ASSERT_TRUE(split_result.ok()) << split_result.status().ToString();
      std::shared_ptr<paimon::Split> split = std::move(split_result).value();
      const auto plan = std::make_shared<paimon::PlanImpl>(
          snapshot_id, std::vector<std::shared_ptr<paimon::Split>>{split});
      ObExtTableHostApi host = {};
      std::string tasks_json;
      ASSERT_EQ(OB_EXT_SUCCESS, ScanTaskProducer::Produce(
          plan, paimon::GetDefaultPool(), schema, {}, false, &host, tasks_json));
      rapidjson::Document result;
      result.Parse(tasks_json.data(), tasks_json.size());
      ASSERT_FALSE(result.HasParseError());
      const auto &files = result[OB_EXT_K_TASKS][0][OB_EXT_K_OB_FILE_SCAN][OB_EXT_K_FILES];
      ASSERT_EQ(1U, files.Size());
      EXPECT_EQ(creation_time, files[0][OB_EXT_K_OB_FILE_SCAN_CACHE_VERSION].GetInt64());
    }
  }
}

TEST(ObExtScanTaskProducerTest, MissingFileCreationTimeRetainsStorageStat)
{
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("id", arrow::int64())}), {}, {}, {});
  ASSERT_TRUE(schema_result.ok()) << schema_result.status().ToString();
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
  for (int64_t creation_time : {0, -1}) {
    auto file_result = paimon::DataFileMeta::ForAppend(
        "a.parquet", 10, 3, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
        paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
    ASSERT_TRUE(file_result.ok()) << file_result.status().ToString();
    const auto file = std::move(file_result).value();
    file->creation_time = paimon::Timestamp(creation_time, 0);
    paimon::DataSplitImpl::Builder builder(
        paimon::BinaryRow::EmptyRow(), 0, "oss://bucket/table/bucket-0", {file});
    auto split_result = builder.RawConvertible(true).Build();
    ASSERT_TRUE(split_result.ok()) << split_result.status().ToString();
    std::shared_ptr<paimon::Split> split = std::move(split_result).value();
    const auto plan = std::make_shared<paimon::PlanImpl>(
        101, std::vector<std::shared_ptr<paimon::Split>>{split});
    ObExtTableHostApi host = {};
    std::string tasks_json;
    ASSERT_EQ(OB_EXT_SUCCESS, ScanTaskProducer::Produce(
        plan, paimon::GetDefaultPool(), schema, {}, false, &host, tasks_json));
    rapidjson::Document result;
    result.Parse(tasks_json.data(), tasks_json.size());
    ASSERT_FALSE(result.HasParseError());
    const auto &files = result[OB_EXT_K_TASKS][0][OB_EXT_K_OB_FILE_SCAN][OB_EXT_K_FILES];
    ASSERT_EQ(1U, files.Size());
    EXPECT_FALSE(files[0].HasMember(OB_EXT_K_OB_FILE_SCAN_CACHE_VERSION));
  }
}

TEST(ObExtScanTaskProducerTest, FormatsDatePartitionAsSqlDate)
{
  struct DatePartitionCase
  {
    std::optional<int32_t> days;
    bool valid;
    std::optional<std::string> expected;
  };
  const std::vector<DatePartitionCase> samples = {
      {9131, true, "1995-01-01"}, {-1, true, "1969-12-31"},
      {11016, true, "2000-02-29"}, {-719162, true, "0001-01-01"},
      {2932896, true, "9999-12-31"}, {std::nullopt, true, std::nullopt},
      {-719528, false, std::nullopt}, {2932897, false, std::nullopt},
  };
  for (const auto &sample : samples) {
    for (const char *legacy_option : {"true", "false"}) {
      auto schema_result = paimon::TableSchema::Create(
          0, arrow::schema({arrow::field("dt", arrow::date32())}), {"dt"}, {},
          {{paimon::Options::PARTITION_GENERATE_LEGACY_NAME, legacy_option}});
      ASSERT_TRUE(schema_result.ok()) << schema_result.status().ToString();
      std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
      auto file_result = paimon::DataFileMeta::ForAppend(
          "a.parquet", 10, 1, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
          paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt,
          std::nullopt);
      ASSERT_TRUE(file_result.ok());
      auto pool = paimon::GetDefaultPool();
      paimon::BinaryRow partition(1);
      paimon::BinaryRowWriter writer(&partition, 0, pool.get());
      if (sample.days.has_value()) {
        writer.WriteInt(0, *sample.days);
      } else {
        writer.SetNullAt(0);
      }
      writer.Complete();
      // The misleading directory name must not influence the DATE value.
      paimon::DataSplitImpl::Builder split_builder(
          partition, 0, "oss://bucket/table/dt=invalid/bucket-0", {file_result.value()});
      auto split_result = split_builder.RawConvertible(true).Build();
      ASSERT_TRUE(split_result.ok());
      auto plan = std::make_shared<paimon::PlanImpl>(
          std::optional<int64_t>(0),
          std::vector<std::shared_ptr<paimon::Split>>{std::move(split_result).value()});
      ObExtTableHostApi host = {};
      std::string tasks_json;
      const int ret = ScanTaskProducer::Produce(plan, pool, schema, {}, false, &host, tasks_json);
      if (!sample.valid) {
        EXPECT_EQ(OB_EXT_INVALID_DATA, ret);
        EXPECT_TRUE(tasks_json.empty());
        continue;
      }
      ASSERT_EQ(OB_EXT_SUCCESS, ret);
      rapidjson::Document result;
      result.Parse(tasks_json.data(), tasks_json.size());
      ASSERT_FALSE(result.HasParseError());
      const auto &values = result[OB_EXT_K_TASKS][0][OB_EXT_K_PARTITION_VALUES];
      ASSERT_EQ(1U, values.Size());
      if (sample.expected.has_value()) {
        EXPECT_STREQ(sample.expected->c_str(), values[0][OB_EXT_K_VALUE].GetString());
      } else {
        EXPECT_TRUE(values[0][OB_EXT_K_VALUE].IsNull());
      }
    }
  }
}

TEST(ObExtScanTaskProducerTest, MixedPartitionTypesUseMetadataForExternalFiles)
{
  const std::vector<std::string> keys = {"num", "str", "dt", "flag", "tiny", "small", "big"};
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("str", arrow::utf8()), arrow::field("big", arrow::int64()),
                        arrow::field("flag", arrow::boolean()), arrow::field("num", arrow::int32()),
                        arrow::field("dt", arrow::date32()), arrow::field("tiny", arrow::int8()),
                        arrow::field("small", arrow::int16())}),
      keys, {}, {{paimon::Options::PARTITION_DEFAULT_NAME, "0"}});
  ASSERT_TRUE(schema_result.ok()) << schema_result.status().ToString();
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
  for (int scenario : {0, 1, 2}) {
    const bool nulls = scenario == 2;
    auto pool = paimon::GetDefaultPool();
    paimon::BinaryRow partition(static_cast<int32_t>(keys.size()));
    paimon::BinaryRowWriter writer(&partition, 0, pool.get());
    if (nulls) {
      for (size_t i = 0; i < keys.size(); ++i) {
        writer.SetNullAt(static_cast<int32_t>(i));
      }
    } else {
      writer.WriteInt(0, 0);  // Equals the configured default partition name.
      writer.WriteString(1, paimon::BinaryString::FromString(" ", pool.get()));
      writer.WriteInt(2, 9131);
      writer.WriteBoolean(3, scenario == 1);
      writer.WriteByte(4, -7);
      writer.WriteShort(5, -32000);
      writer.WriteLong(6, 9223372036854775807LL);
    }
    writer.Complete();
    auto file = paimon::DataFileMeta::ForAppend(
        "a.parquet", 10, 1, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
        paimon::FileSource::Append(), std::nullopt,
        std::optional<std::string>("/external/no-partition/a.parquet"), std::nullopt, std::nullopt);
    ASSERT_TRUE(file.ok());
    paimon::DataSplitImpl::Builder builder(partition, 0, "/fixture/bucket-0", {file.value()});
    auto split = builder.RawConvertible(true).Build();
    ASSERT_TRUE(split.ok());
    auto plan = std::make_shared<paimon::PlanImpl>(
        std::optional<int64_t>(0),
        std::vector<std::shared_ptr<paimon::Split>>{std::move(split).value()});
    ObExtTableHostApi host = {};
    std::string tasks_json;
    ASSERT_EQ(OB_EXT_SUCCESS, ScanTaskProducer::Produce(
        plan, pool, schema, {}, false, &host, tasks_json));
    rapidjson::Document result;
    result.Parse(tasks_json.data(), tasks_json.size());
    ASSERT_FALSE(result.HasParseError());
    const auto &values = result[OB_EXT_K_TASKS][0][OB_EXT_K_PARTITION_VALUES];
    ASSERT_EQ(keys.size(), values.Size());
    const std::vector<std::string> expected = {
        "0", " ", "1995-01-01", scenario == 1 ? "1" : "0", "-7", "-32000",
        "9223372036854775807"};
    for (size_t i = 0; i < keys.size(); ++i) {
      EXPECT_EQ(schema->GetField(keys[i]).value().Id(), values[i][OB_EXT_K_FIELD_ID].GetInt());
      if (nulls) {
        EXPECT_TRUE(values[i][OB_EXT_K_VALUE].IsNull());
      } else {
        ASSERT_TRUE(values[i][OB_EXT_K_VALUE].IsString());
        EXPECT_EQ(expected[i], values[i][OB_EXT_K_VALUE].GetString());
      }
    }
  }
}

TEST(ObExtScanTaskProducerTest, UnsupportedPartitionTypeFailsExplicitly)
{
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("f", arrow::float32())}), {"f"}, {}, {});
  ASSERT_TRUE(schema_result.ok());
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
  auto pool = paimon::GetDefaultPool();
  paimon::BinaryRow partition(1);
  paimon::BinaryRowWriter writer(&partition, 0, pool.get());
  writer.WriteFloat(0, 1.5f);
  writer.Complete();
  auto file = paimon::DataFileMeta::ForAppend(
      "a.parquet", 10, 1, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
      paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
  ASSERT_TRUE(file.ok());
  paimon::DataSplitImpl::Builder builder(partition, 0, "/fixture/bucket-0", {file.value()});
  auto split = builder.RawConvertible(true).Build();
  ASSERT_TRUE(split.ok());
  auto plan = std::make_shared<paimon::PlanImpl>(
      std::optional<int64_t>(0),
      std::vector<std::shared_ptr<paimon::Split>>{std::move(split).value()});
  ObExtTableHostApi host = {};
  std::string tasks_json;
  EXPECT_EQ(OB_EXT_NOT_SUPPORTED, ScanTaskProducer::Produce(
      plan, pool, schema, {}, false, &host, tasks_json));
  EXPECT_TRUE(tasks_json.empty());
}

INSTANTIATE_TEST_SUITE_P(Native, NativeFileFormatTest, ::testing::Values("parquet", "orc"));

TEST(ObExtScanTaskProducerTest, DeleteRowsKeepPluginTask)
{
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("id", arrow::int64())}), {}, {}, {});
  ASSERT_TRUE(schema_result.ok()) << schema_result.status().ToString();
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
  auto file_result = paimon::DataFileMeta::ForAppend(
      "a.parquet", 10, 3, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
      paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
  ASSERT_TRUE(file_result.ok()) << file_result.status().ToString();
  auto file = std::move(file_result).value();
  file->delete_row_count = 1;
  paimon::DataSplitImpl::Builder split_builder(
      paimon::BinaryRow::EmptyRow(), 0, "oss://bucket/table/bucket-0", {file});
  auto split_result = split_builder.RawConvertible(true).Build();
  ASSERT_TRUE(split_result.ok()) << split_result.status().ToString();
  std::shared_ptr<paimon::Split> split = std::move(split_result).value();
  std::shared_ptr<paimon::Plan> plan = std::make_shared<paimon::PlanImpl>(
      std::optional<int64_t>(0), std::vector<std::shared_ptr<paimon::Split>>{split});

  ObExtTableHostApi host = {};
  std::string tasks_json;
  ASSERT_EQ(OB_EXT_SUCCESS,
            ScanTaskProducer::Produce(
                plan, paimon::GetDefaultPool(), schema, {}, false, &host, tasks_json));
  rapidjson::Document result;
  result.Parse(tasks_json.data(), tasks_json.size());
  ASSERT_FALSE(result.HasParseError());
  const rapidjson::Value &tasks = result[OB_EXT_K_TASKS];
  ASSERT_EQ(1U, tasks.Size());
  EXPECT_TRUE(tasks[0].HasMember(OB_EXT_K_PLUGIN_SPLIT));
  EXPECT_FALSE(tasks[0].HasMember(OB_EXT_K_OB_FILE_SCAN));
}

namespace {
void ProduceAndParseSingleSplit(
    const std::shared_ptr<paimon::TableSchema> &schema,
    const std::shared_ptr<paimon::Split> &split,
    const std::map<std::string, std::string> &option_overrides,
    rapidjson::Document &result)
{
  auto plan = std::make_shared<paimon::PlanImpl>(
      std::optional<int64_t>(0),
      std::vector<std::shared_ptr<paimon::Split>>{split});
  ObExtTableHostApi host = {};
  std::string tasks_json;
  ASSERT_EQ(OB_EXT_SUCCESS,
            ScanTaskProducer::Produce(
                plan, paimon::GetDefaultPool(), schema, option_overrides, false, &host, tasks_json));
  result.Parse(tasks_json.data(), tasks_json.size());
  ASSERT_FALSE(result.HasParseError());
  ASSERT_EQ(1U, result[OB_EXT_K_TASKS].Size());
}
}  // namespace

TEST(ObExtScanTaskProducerTest, ZeroRowAppendParquetEmitsExactRowCount)
{
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("id", arrow::int64())}), {}, {}, {});
  ASSERT_TRUE(schema_result.ok());
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
  auto file = paimon::DataFileMeta::ForAppend(
      "empty.parquet", 128, 0, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
      paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
  ASSERT_TRUE(file.ok());
  auto split = paimon::DataSplitImpl::Builder(
      paimon::BinaryRow::EmptyRow(), 0, "oss://bucket/table/bucket-0", {file.value()})
      .RawConvertible(true)
      .Build();
  ASSERT_TRUE(split.ok());

  rapidjson::Document result;
  ProduceAndParseSingleSplit(schema, split.value(), {}, result);
  const auto &ob_file_scan = result[OB_EXT_K_TASKS][0][OB_EXT_K_OB_FILE_SCAN];
  ASSERT_TRUE(ob_file_scan.HasMember(OB_EXT_K_OB_FILE_SCAN_EXACT_ROW_COUNT));
  EXPECT_TRUE(ob_file_scan[OB_EXT_K_OB_FILE_SCAN_EXACT_ROW_COUNT].GetBool());
  EXPECT_EQ(0, ob_file_scan[OB_EXT_K_FILES][0][OB_EXT_K_ROW_COUNT].GetInt64());
}

TEST(ObExtScanTaskProducerTest, ContradictoryZeroBytePositiveRowsFallsBackToSdk)
{
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("id", arrow::int64())}), {}, {}, {});
  ASSERT_TRUE(schema_result.ok());
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
  auto file = paimon::DataFileMeta::ForAppend(
      "bad.parquet", 0, 5, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
      paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
  ASSERT_TRUE(file.ok());
  auto split = paimon::DataSplitImpl::Builder(
      paimon::BinaryRow::EmptyRow(), 0, "oss://bucket/table/bucket-0", {file.value()})
      .RawConvertible(true)
      .Build();
  ASSERT_TRUE(split.ok());

  rapidjson::Document result;
  ProduceAndParseSingleSplit(schema, split.value(), {}, result);
  const auto &task = result[OB_EXT_K_TASKS][0];
  EXPECT_TRUE(task.HasMember(OB_EXT_K_PLUGIN_SPLIT));
  EXPECT_FALSE(task.HasMember(OB_EXT_K_OB_FILE_SCAN));
}

TEST(ObExtScanTaskProducerTest, PrimaryKeyRawConvertibleParquetOmitsExactRowCount)
{
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("id", arrow::int64()), arrow::field("v", arrow::utf8())}),
      {}, {"id"}, {});
  ASSERT_TRUE(schema_result.ok());
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
  auto file_res = paimon::DataFileMeta::ForAppend(
      "pk.parquet", 256, 4, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
      paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
  ASSERT_TRUE(file_res.ok());
  auto file = std::move(file_res).value();
  file->delete_row_count = 0;
  auto split = paimon::DataSplitImpl::Builder(
      paimon::BinaryRow::EmptyRow(), 0, "oss://bucket/table/bucket-0", {file})
      .RawConvertible(true)
      .Build();
  ASSERT_TRUE(split.ok());

  rapidjson::Document result;
  ProduceAndParseSingleSplit(schema, split.value(), {}, result);
  const auto &task = result[OB_EXT_K_TASKS][0];
  ASSERT_TRUE(task.HasMember(OB_EXT_K_OB_FILE_SCAN));
  EXPECT_FALSE(task[OB_EXT_K_OB_FILE_SCAN].HasMember(OB_EXT_K_OB_FILE_SCAN_EXACT_ROW_COUNT));
}

TEST(ObExtScanTaskProducerTest, HistoricalDvUsesNativeScanButBeforeFilesStayOnSdk)
{
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("id", arrow::int64())}), {}, {},
      {{paimon::Options::DELETION_VECTORS_ENABLED, "false"}});
  ASSERT_TRUE(schema_result.ok());
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
  auto file = paimon::DataFileMeta::ForAppend(
      "a.parquet", 256, 4, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
      paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
  ASSERT_TRUE(file.ok());

  {
    auto split = paimon::DataSplitImpl::Builder(
        paimon::BinaryRow::EmptyRow(), 0, "oss://bucket/table/bucket-0", {file.value()})
        .WithDataDeletionFiles({paimon::DeletionFile("dv-0.bin", 0, 12, 1)})
        .RawConvertible(true)
        .Build();
    ASSERT_TRUE(split.ok());
    rapidjson::Document result;
    ProduceAndParseSingleSplit(schema, split.value(), {}, result);
    const auto &task = result[OB_EXT_K_TASKS][0];
    EXPECT_TRUE(task.HasMember(OB_EXT_K_PLUGIN_SPLIT));
    ASSERT_TRUE(task.HasMember(OB_EXT_K_OB_FILE_SCAN));
    const auto &scan = task[OB_EXT_K_OB_FILE_SCAN];
    EXPECT_EQ(2, scan[OB_EXT_K_OB_FILE_SCAN_VERSION].GetInt());
    EXPECT_TRUE(scan[OB_EXT_K_FILES][0].HasMember(OB_EXT_K_PAIMON_DV));
    EXPECT_FALSE(scan.HasMember(OB_EXT_K_OB_FILE_SCAN_EXACT_ROW_COUNT));
  }

  {
    auto before = paimon::DataFileMeta::ForAppend(
        "before.parquet", 128, 2, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
        paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
    ASSERT_TRUE(before.ok());
    auto split = paimon::DataSplitImpl::Builder(
        paimon::BinaryRow::EmptyRow(), 0, "oss://bucket/table/bucket-0", {file.value()})
        .WithBeforeFiles({before.value()})
        .RawConvertible(true)
        .Build();
    ASSERT_TRUE(split.ok());
    rapidjson::Document result;
    ProduceAndParseSingleSplit(schema, split.value(), {}, result);
    const auto &task = result[OB_EXT_K_TASKS][0];
    EXPECT_TRUE(task.HasMember(OB_EXT_K_PLUGIN_SPLIT));
    EXPECT_FALSE(task.HasMember(OB_EXT_K_OB_FILE_SCAN));
  }

  {
    auto split = paimon::DataSplitImpl::Builder(
        paimon::BinaryRow::EmptyRow(), 0, "oss://bucket/table/bucket-0", {file.value()})
        .WithBeforeDeletionFiles({paimon::DeletionFile("dv-before.bin", 0, 12, 1)})
        .RawConvertible(true)
        .Build();
    ASSERT_TRUE(split.ok());
    rapidjson::Document result;
    ProduceAndParseSingleSplit(schema, split.value(), {}, result);
    const auto &task = result[OB_EXT_K_TASKS][0];
    EXPECT_TRUE(task.HasMember(OB_EXT_K_PLUGIN_SPLIT));
    EXPECT_FALSE(task.HasMember(OB_EXT_K_OB_FILE_SCAN));
  }
}

TEST(ObExtScanTaskProducerTest, DvAndDataEvolutionTablesDisableExactRowCount)
{
  const std::vector<const char *> options = {
      paimon::Options::DELETION_VECTORS_ENABLED,
      paimon::Options::DATA_EVOLUTION_ENABLED};
  for (const char *opt : options) {
    SCOPED_TRACE(opt);
    auto schema_result = paimon::TableSchema::Create(
        0, arrow::schema({arrow::field("id", arrow::int64())}), {}, {}, {{opt, "true"}});
    ASSERT_TRUE(schema_result.ok());
    std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
    auto file = paimon::DataFileMeta::ForAppend(
        "a.parquet", 256, 4, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
        paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
    ASSERT_TRUE(file.ok());
    auto split = paimon::DataSplitImpl::Builder(
        paimon::BinaryRow::EmptyRow(), 0, "oss://bucket/table/bucket-0", {file.value()})
        .RawConvertible(true)
        .Build();
    ASSERT_TRUE(split.ok());

    rapidjson::Document result;
    ProduceAndParseSingleSplit(schema, split.value(), {}, result);
    const auto &task = result[OB_EXT_K_TASKS][0];
    EXPECT_TRUE(task.HasMember(OB_EXT_K_PLUGIN_SPLIT));
    if (std::string(opt) == paimon::Options::DELETION_VECTORS_ENABLED) {
      ASSERT_TRUE(task.HasMember(OB_EXT_K_OB_FILE_SCAN));
      const auto &scan = task[OB_EXT_K_OB_FILE_SCAN];
      EXPECT_EQ(1, scan[OB_EXT_K_OB_FILE_SCAN_VERSION].GetInt());
      EXPECT_FALSE(scan.HasMember(OB_EXT_K_OB_FILE_SCAN_EXACT_ROW_COUNT));
    } else {
      EXPECT_FALSE(task.HasMember(OB_EXT_K_OB_FILE_SCAN));
    }
  }
}

namespace {
void AssertSchemaEnabledOverriddenFalseDisablesExactRowCount(const char *option_key)
{
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("id", arrow::int64())}), {}, {}, {{option_key, "true"}});
  ASSERT_TRUE(schema_result.ok());
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
  auto file = paimon::DataFileMeta::ForAppend(
      "a.parquet", 256, 4, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
      paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
  ASSERT_TRUE(file.ok());
  auto split = paimon::DataSplitImpl::Builder(
      paimon::BinaryRow::EmptyRow(), 0, "oss://bucket/table/bucket-0", {file.value()})
      .RawConvertible(true)
      .Build();
  ASSERT_TRUE(split.ok());

  rapidjson::Document result;
  ProduceAndParseSingleSplit(schema, split.value(), {{option_key, "false"}}, result);
  const auto &task = result[OB_EXT_K_TASKS][0];
  ASSERT_TRUE(task.HasMember(OB_EXT_K_OB_FILE_SCAN));
  EXPECT_FALSE(task[OB_EXT_K_OB_FILE_SCAN].HasMember(OB_EXT_K_OB_FILE_SCAN_EXACT_ROW_COUNT));
}
}  // namespace

TEST(ObExtScanTaskProducerTest, SchemaDvEnabledOverriddenFalseDisablesExactRowCount)
{
  AssertSchemaEnabledOverriddenFalseDisablesExactRowCount(
      paimon::Options::DELETION_VECTORS_ENABLED);
}

TEST(ObExtScanTaskProducerTest, SchemaDataEvolutionEnabledOverriddenFalseDisablesExactRowCount)
{
  AssertSchemaEnabledOverriddenFalseDisablesExactRowCount(
      paimon::Options::DATA_EVOLUTION_ENABLED);
}

TEST(ObExtScanTaskProducerTest, NonRawConvertibleSplitKeepsPluginTask)
{
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("id", arrow::int64())}), {}, {}, {});
  ASSERT_TRUE(schema_result.ok()) << schema_result.status().ToString();
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
  auto file_result = paimon::DataFileMeta::ForAppend(
      "a.parquet", 10, 3, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
      paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
  ASSERT_TRUE(file_result.ok()) << file_result.status().ToString();
  paimon::DataSplitImpl::Builder split_builder(
      paimon::BinaryRow::EmptyRow(), 0, "oss://bucket/table/bucket-0",
      {std::move(file_result).value()});
  auto split_result = split_builder.RawConvertible(false).Build();
  ASSERT_TRUE(split_result.ok()) << split_result.status().ToString();
  std::shared_ptr<paimon::Split> split = std::move(split_result).value();
  std::shared_ptr<paimon::Plan> plan = std::make_shared<paimon::PlanImpl>(
      std::optional<int64_t>(0), std::vector<std::shared_ptr<paimon::Split>>{split});

  ObExtTableHostApi host = {};
  std::string tasks_json;
  ASSERT_EQ(OB_EXT_SUCCESS,
            ScanTaskProducer::Produce(
                plan, paimon::GetDefaultPool(), schema, {}, false, &host, tasks_json));
  rapidjson::Document result;
  result.Parse(tasks_json.data(), tasks_json.size());
  ASSERT_FALSE(result.HasParseError());
  const rapidjson::Value &tasks = result[OB_EXT_K_TASKS];
  ASSERT_EQ(1U, tasks.Size());
  EXPECT_TRUE(tasks[0].HasMember(OB_EXT_K_PLUGIN_SPLIT));
  EXPECT_FALSE(tasks[0].HasMember(OB_EXT_K_OB_FILE_SCAN));
}

TEST(ObExtScanTaskProducerTest, UnknownFileRowCountKeepsPluginTask)
{
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("id", arrow::int64())}), {}, {}, {});
  ASSERT_TRUE(schema_result.ok()) << schema_result.status().ToString();
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
  auto file_result = paimon::DataFileMeta::ForAppend(
      "a.parquet", 10, 3, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
      paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
  ASSERT_TRUE(file_result.ok()) << file_result.status().ToString();
  auto file = std::move(file_result).value();
  file->row_count = -1;
  paimon::DataSplitImpl::Builder split_builder(
      paimon::BinaryRow::EmptyRow(), 0, "oss://bucket/table/bucket-0", {file});
  auto split_result = split_builder.RawConvertible(true).Build();
  ASSERT_TRUE(split_result.ok()) << split_result.status().ToString();
  std::shared_ptr<paimon::Split> split = std::move(split_result).value();
  std::shared_ptr<paimon::Plan> plan = std::make_shared<paimon::PlanImpl>(
      std::optional<int64_t>(0), std::vector<std::shared_ptr<paimon::Split>>{split});

  ObExtTableHostApi host = {};
  std::string tasks_json;
  ASSERT_EQ(OB_EXT_SUCCESS,
            ScanTaskProducer::Produce(
                plan, paimon::GetDefaultPool(), schema, {}, false, &host, tasks_json));
  rapidjson::Document result;
  result.Parse(tasks_json.data(), tasks_json.size());
  ASSERT_FALSE(result.HasParseError());
  const rapidjson::Value &tasks = result[OB_EXT_K_TASKS];
  ASSERT_EQ(1U, tasks.Size());
  EXPECT_TRUE(tasks[0].HasMember(OB_EXT_K_PLUGIN_SPLIT));
  EXPECT_FALSE(tasks[0].HasMember(OB_EXT_K_OB_FILE_SCAN));
}

class NativePlanEligibilityTest : public ::testing::TestWithParam<const char *>
{};

TEST_P(NativePlanEligibilityTest, RoutesEachOriginalSplitIndependently)
{
  const std::string scenario = GetParam();
  std::map<std::string, std::string> options;
  if (scenario == "dv" || scenario == "dv_bitmap64" || scenario == "dv_block_sample") {
    options["deletion-vectors.enabled"] = "true";
    if (scenario == "dv_bitmap64") {
      options["deletion-vectors.bitmap64"] = "true";
    }
  } else if (scenario == "data_evolution") {
    options["data-evolution.enabled"] = "true";
  }
  const std::vector<std::string> primary_keys = scenario == "pk"
      ? std::vector<std::string>{"id"} : std::vector<std::string>{};
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("id", arrow::int64())}), {}, primary_keys, {});
  ASSERT_TRUE(schema_result.ok()) << schema_result.status().ToString();
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
  std::vector<std::shared_ptr<paimon::Split>> splits;
  for (int i = 0; i < 2; ++i) {
    std::string name = i == 1 && scenario == "mixed_format" ? "b.orc" : "a.parquet";
    if (i == 1 && scenario == "unsupported_format") {
      name = "b.avro";
    }
    auto file_result = paimon::DataFileMeta::ForAppend(
        name, 10, 3, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
        paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
    ASSERT_TRUE(file_result.ok()) << file_result.status().ToString();
    auto file = std::move(file_result).value();
    if (i == 1) {
      if (scenario == "schema_mismatch") {
        file->schema_id = 1;
      } else if (scenario == "delete_rows") {
        file->delete_row_count = 1;
      } else if (scenario == "unknown_rows") {
        file->row_count = -1;
      } else if (scenario == "unknown_size") {
        file->file_size = -1;
      }
    }
    const bool raw = !(i == 1 && scenario == "non_raw");
    paimon::DataSplitImpl::Builder builder(
        paimon::BinaryRow::EmptyRow(), i, "/fixture/bucket-" + std::to_string(i), {file});
    auto split_result = builder.RawConvertible(raw).Build();
    ASSERT_TRUE(split_result.ok()) << split_result.status().ToString();
    std::shared_ptr<paimon::DataSplit> data_split = std::move(split_result).value();
    ASSERT_EQ(raw, data_split->RawConvertible());
    if (i == 1 && scenario == "indexed") {
      splits.push_back(std::make_shared<paimon::IndexedSplitImpl>(
          std::dynamic_pointer_cast<paimon::DataSplitImpl>(data_split),
          std::vector<paimon::Range>{paimon::Range(0, 0)}));
    } else {
      splits.push_back(data_split);
    }
  }
  auto plan = std::make_shared<paimon::PlanImpl>(std::optional<int64_t>(0), splits);
  ObExtTableHostApi host = {};
  std::string tasks_json;
  const int expected_ret = scenario == "unknown_size" ? OB_EXT_INVALID_DATA : OB_EXT_SUCCESS;
  const bool block_sample =
      scenario == "dv_block_sample" || scenario == "block_sample_no_dv";
  ASSERT_EQ(expected_ret, ScanTaskProducer::Produce(
      plan, paimon::GetDefaultPool(), schema, options, true, &host, tasks_json,
      scenario == "force_sdk", block_sample));
  if (scenario == "unknown_size") {
    EXPECT_TRUE(tasks_json.empty());
    return;
  }
  rapidjson::Document result;
  result.Parse(tasks_json.data(), tasks_json.size());
  ASSERT_FALSE(result.HasParseError());
  EXPECT_TRUE(result[OB_EXT_K_PARTITION_FILTER_APPLIED].GetBool());
  const auto &tasks = result[OB_EXT_K_TASKS];
  ASSERT_EQ(2U, tasks.Size());
  for (rapidjson::SizeType i = 0; i < tasks.Size(); ++i) {
    const auto &task = tasks[i];
    EXPECT_GT(task[OB_EXT_K_PLUGIN_SPLIT].GetStringLength(), 0U);
    ASSERT_TRUE(task[OB_EXT_K_BYTE_SIZE].IsInt64());
    EXPECT_EQ(10, task[OB_EXT_K_BYTE_SIZE].GetInt64());
    if (i == 1 && scenario == "indexed") {
      EXPECT_EQ(-1, task[OB_EXT_K_ROW_COUNT].GetInt64());
    }
    const bool table_fallback = scenario == "force_sdk" || scenario == "dv_bitmap64"
        || scenario == "dv_block_sample" || scenario == "data_evolution";
    const bool native = !table_fallback
        && (i == 0 || scenario == "all_raw" || scenario == "pk" || scenario == "mixed_format"
            || scenario == "dv" || scenario == "block_sample_no_dv");
    ASSERT_EQ(native, task.HasMember(OB_EXT_K_OB_FILE_SCAN));
    if (scenario == "dv" || scenario == "block_sample_no_dv") {
      // Neither split has a deletion file.
      EXPECT_EQ(1, task[OB_EXT_K_OB_FILE_SCAN][OB_EXT_K_OB_FILE_SCAN_VERSION].GetInt());
      if (scenario == "dv") {
        EXPECT_FALSE(task[OB_EXT_K_OB_FILE_SCAN].HasMember(OB_EXT_K_OB_FILE_SCAN_EXACT_ROW_COUNT));
      }
    }
  }
}

INSTANTIATE_TEST_SUITE_P(Native, NativePlanEligibilityTest, ::testing::Values(
    "all_raw", "force_sdk", "pk", "dv", "dv_bitmap64", "dv_block_sample", "block_sample_no_dv",
    "data_evolution", "non_raw", "indexed", "schema_mismatch", "delete_rows", "unknown_rows",
    "unknown_size", "unsupported_format", "mixed_format"));

TEST(ObExtScanTaskProducerTest, ValidatesDataAndIndexedSplitFileBytes)
{
  struct ByteCase
  {
    int64_t first;
    int64_t second;
    int64_t expected;
  };
  const ByteCase cases[] = {
      {10, 20, 30}, {0, 0, 0}, {-1, 10, -1}, {10, -1, -1}, {INT64_MAX, 1, -1}};
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("id", arrow::int64())}), {}, {}, {});
  ASSERT_TRUE(schema_result.ok()) << schema_result.status().ToString();
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
  for (bool indexed : {false, true}) {
    SCOPED_TRACE(indexed);
    for (const auto &item : cases) {
      SCOPED_TRACE(item.first);
      SCOPED_TRACE(item.second);
      auto first = paimon::DataFileMeta::ForAppend(
          "a.parquet", item.first, 3, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
          paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
      auto second = paimon::DataFileMeta::ForAppend(
          "b.parquet", item.second, 4, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
          paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
      ASSERT_TRUE(first.ok()) << first.status().ToString();
      ASSERT_TRUE(second.ok()) << second.status().ToString();
      paimon::DataSplitImpl::Builder builder(
          paimon::BinaryRow::EmptyRow(), 0, "/fixture/bucket-0", {first.value(), second.value()});
      auto split_result = builder.RawConvertible(false).Build();
      ASSERT_TRUE(split_result.ok()) << split_result.status().ToString();
      std::shared_ptr<paimon::Split> split = split_result.value();
      if (indexed) {
        split = std::make_shared<paimon::IndexedSplitImpl>(
            split_result.value(), std::vector<paimon::Range>{paimon::Range(0, 0)});
      }
      auto plan = std::make_shared<paimon::PlanImpl>(
          std::optional<int64_t>(0), std::vector<std::shared_ptr<paimon::Split>>{split});
      ObExtTableHostApi host = {};
      std::string json = "stale tasks";
      const int expected_ret = item.expected < 0 ? OB_EXT_INVALID_DATA : OB_EXT_SUCCESS;
      ASSERT_EQ(expected_ret, ScanTaskProducer::Produce(
          plan, paimon::GetDefaultPool(), schema, {}, false, &host, json));
      if (item.expected < 0) {
        EXPECT_TRUE(json.empty());
      } else {
        rapidjson::Document result;
        result.Parse(json.data(), json.size());
        ASSERT_FALSE(result.HasParseError());
        ASSERT_EQ(1U, result[OB_EXT_K_TASKS].Size());
        const auto &task = result[OB_EXT_K_TASKS][0];
        EXPECT_EQ(item.expected, task[OB_EXT_K_BYTE_SIZE].GetInt64());
        EXPECT_EQ(indexed ? -1 : 7, task[OB_EXT_K_ROW_COUNT].GetInt64());
      }
    }
  }
}

class PrimaryKeyQualificationTest : public ::testing::TestWithParam<const char *>
{};

TEST_P(PrimaryKeyQualificationTest, IsAtomicPerSplit)
{
  for (const std::string scenario : {"valid", "valid_orc", "mixed_orc", "unknown_delete",
                                     "delete_rows", "streaming", "schema", "non_raw",
                                     "native_dv", "native_orc_dv", "bitmap64_dv",
                                     "block_sample_dv", "block_sample_orc_dv"}) {
    SCOPED_TRACE(scenario);
    auto schema_result = paimon::TableSchema::Create(
        0, arrow::schema({arrow::field("id", arrow::int64())}), {}, {"id"},
        {{"merge-engine", GetParam()}});
    ASSERT_TRUE(schema_result.ok());
    std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
    const bool orc_split = scenario == "valid_orc" || scenario == "native_orc_dv"
        || scenario == "block_sample_orc_dv";
    const bool block_sample =
        scenario == "block_sample_dv" || scenario == "block_sample_orc_dv";
    const bool has_dv_files = scenario == "native_dv" || scenario == "native_orc_dv"
        || scenario == "bitmap64_dv" || block_sample;
    std::vector<std::shared_ptr<paimon::Split>> splits;
    for (int i = 0; i < 2; ++i) {
      std::vector<std::shared_ptr<paimon::DataFileMeta>> files;
      for (int f = 0; f < 2; ++f) {
        const char *file_name = "a.parquet";
        if (i == 1 && (orc_split || (f == 1 && scenario == "mixed_orc"))) {
          file_name = "b.orc";
        }
        auto file = paimon::DataFileMeta::ForAppend(
            file_name,
            10, 3, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
            paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
        ASSERT_TRUE(file.ok());
        file.value()->delete_row_count = 0;
        if (i == 1 && f == 1) {
          if (scenario == "unknown_delete") {
            file.value()->delete_row_count = std::nullopt;
          }
          if (scenario == "delete_rows") {
            file.value()->delete_row_count = 1;
          }
          if (scenario == "schema") {
            file.value()->schema_id = 1;
          }
        }
        files.push_back(file.value());
      }
      paimon::DataSplitImpl::Builder builder(
          paimon::BinaryRow::EmptyRow(), i, "/fixture/bucket-" + std::to_string(i),
          std::move(files));
      if (i == 1 && has_dv_files) {
        builder.WithDataDeletionFiles(
            {std::nullopt, paimon::DeletionFile("file:/fixture/index", 1, 22, 1)});
      }
      // Model the SDK decision; this tests plugin qualification, not SDK planning.
      auto split = builder.RawConvertible(!(i == 1 && scenario == "non_raw"))
          .IsStreaming(i == 1 && scenario == "streaming").Build();
      ASSERT_TRUE(split.ok());
      splits.push_back(split.value());
    }
    std::map<std::string, std::string> options;
    const bool native_dv = scenario == "native_dv" || scenario == "native_orc_dv";
    if (has_dv_files) {
      options["deletion-vectors.enabled"] = "true";
    }
    if (scenario == "bitmap64_dv") {
      options["deletion-vectors.bitmap64"] = "true";
    }
    auto plan = std::make_shared<paimon::PlanImpl>(std::optional<int64_t>(3), splits);
    ObExtTableHostApi host = {};
    std::string json;
    ASSERT_EQ(OB_EXT_SUCCESS, ScanTaskProducer::Produce(
        plan, paimon::GetDefaultPool(), schema, options, false, &host, json, false, block_sample));
    rapidjson::Document result;
    result.Parse(json.data(), json.size());
    ASSERT_FALSE(result.HasParseError());
    const auto &tasks = result[OB_EXT_K_TASKS];
    ASSERT_EQ(2U, tasks.Size());
    const bool expect_split0_native = scenario != "bitmap64_dv" && !block_sample;
    const bool expect_split1_native =
        scenario == "valid" || scenario == "valid_orc" || native_dv;
    EXPECT_EQ(expect_split0_native, tasks[0].HasMember(OB_EXT_K_OB_FILE_SCAN)) << scenario;
    ASSERT_EQ(expect_split1_native, tasks[1].HasMember(OB_EXT_K_OB_FILE_SCAN)) << scenario;
    if (expect_split1_native) {
      const auto &scan = tasks[1][OB_EXT_K_OB_FILE_SCAN];
      EXPECT_STREQ(orc_split ? "orc" : "parquet", scan[OB_EXT_K_OB_FILE_SCAN_FORMAT].GetString());
      EXPECT_EQ(native_dv ? 2 : 1, scan[OB_EXT_K_OB_FILE_SCAN_VERSION].GetInt());
      if (native_dv) {
        const auto &files = scan[OB_EXT_K_FILES];
        EXPECT_FALSE(files[0].HasMember(OB_EXT_K_PAIMON_DV));
        ASSERT_TRUE(files[1].HasMember(OB_EXT_K_PAIMON_DV));
        const auto &dv = files[1][OB_EXT_K_PAIMON_DV];
        EXPECT_STREQ("file:///fixture/index", dv[OB_EXT_K_OB_FILE_SCAN_PATH].GetString());
        EXPECT_EQ(1, dv[OB_EXT_K_OFFSET].GetInt64());
        EXPECT_EQ(22, dv[OB_EXT_K_LENGTH].GetInt64());
        EXPECT_EQ(1, dv[OB_EXT_K_CARDINALITY].GetInt64());
      }
    }
    EXPECT_GT(tasks[1][OB_EXT_K_PLUGIN_SPLIT].GetStringLength(), 0U);
  }
}

INSTANTIATE_TEST_SUITE_P(MergeEngines, PrimaryKeyQualificationTest, ::testing::Values(
    "deduplicate", "first-row", "partial-update", "aggregation"));

TEST(ObExtScanTaskProducerTest, RawConvertibleSurvivesFallbackWrapper)
{
  for (bool raw : {false, true}) {
    auto file = paimon::DataFileMeta::ForAppend(
        "fixture.parquet", 10, 3, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
        paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
    ASSERT_TRUE(file.ok());
    paimon::DataSplitImpl::Builder builder(
        paimon::BinaryRow::EmptyRow(), 0, "/fixture/bucket-0", {file.value()});
    auto result = builder.RawConvertible(raw).Build();
    ASSERT_TRUE(result.ok());
    std::shared_ptr<paimon::DataSplit> split = std::move(result).value();
    paimon::FallbackDataSplit wrapper(split, true);
    const paimon::DataSplit &public_split = wrapper;
    EXPECT_EQ(raw, public_split.RawConvertible());
    ASSERT_EQ(1U, public_split.GetFileList().size());
    EXPECT_EQ("/fixture/bucket-0/fixture.parquet", public_split.GetFileList()[0].file_path);
  }
}

TEST(ObExtScanTaskProducerTest, HistoricalDvSplitFallsBackWhenDvDisallowed)
{
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("id", arrow::int64())}), {}, {"id"},
      {{"deletion-vectors.enabled", "false"}});
  ASSERT_TRUE(schema_result.ok());
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());

  std::vector<std::shared_ptr<paimon::Split>> splits;
  for (int i = 0; i < 2; ++i) {
    auto file = paimon::DataFileMeta::ForAppend(
        "a.parquet", 10, 3, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
        paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
    ASSERT_TRUE(file.ok());
    file.value()->delete_row_count = 0;
    paimon::DataSplitImpl::Builder builder(
        paimon::BinaryRow::EmptyRow(), i, "/fixture/bucket-" + std::to_string(i), {file.value()});
    if (i == 1) {
      builder.WithDataDeletionFiles({paimon::DeletionFile("file:/fixture/index", 1, 22, 1)});
    }
    auto split = builder.RawConvertible(true).Build();
    ASSERT_TRUE(split.ok());
    splits.push_back(split.value());
  }
  auto plan = std::make_shared<paimon::PlanImpl>(std::optional<int64_t>(1), splits);
  ObExtTableHostApi host = {};

  for (const bool via_block_sample : {false, true}) {
    SCOPED_TRACE(via_block_sample);
    std::map<std::string, std::string> options;
    if (!via_block_sample) {
      options["deletion-vectors.bitmap64"] = "true";
    }
    std::string json;
    ASSERT_EQ(OB_EXT_SUCCESS, ScanTaskProducer::Produce(
        plan, paimon::GetDefaultPool(), schema, options, false, &host, json, false,
        via_block_sample));
    rapidjson::Document result;
    result.Parse(json.data(), json.size());
    ASSERT_FALSE(result.HasParseError());
    const auto &tasks = result[OB_EXT_K_TASKS];
    ASSERT_EQ(2U, tasks.Size());
    ASSERT_TRUE(tasks[0].HasMember(OB_EXT_K_OB_FILE_SCAN));
    EXPECT_EQ(1, tasks[0][OB_EXT_K_OB_FILE_SCAN][OB_EXT_K_OB_FILE_SCAN_VERSION].GetInt());
    EXPECT_FALSE(tasks[1].HasMember(OB_EXT_K_OB_FILE_SCAN));
  }
}

TEST(ObExtScanTaskProducerTest, AppendOnlyDeletionVectorsAndOptionalCardinality)
{
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("id", arrow::int64())}), {}, {},
      {{"deletion-vectors.enabled", "true"}});
  ASSERT_TRUE(schema_result.ok());
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());

  std::vector<std::shared_ptr<paimon::Split>> splits;
  for (int i = 0; i < 2; ++i) {
    auto file = paimon::DataFileMeta::ForAppend(
        i == 0 ? "a.parquet" : "b.orc", 10, 3, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
        paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
    ASSERT_TRUE(file.ok());
    paimon::DataSplitImpl::Builder builder(
        paimon::BinaryRow::EmptyRow(), i, "/fixture/bucket-" + std::to_string(i), {file.value()});
    builder.WithDataDeletionFiles({i == 0
        ? paimon::DeletionFile("file:/fixture/index", 1, 22, 1)
        : paimon::DeletionFile("oss://bucket/index", 2, 22, std::nullopt)});
    auto split = builder.RawConvertible(true).Build();
    ASSERT_TRUE(split.ok());
    splits.push_back(split.value());
  }
  auto plan = std::make_shared<paimon::PlanImpl>(std::optional<int64_t>(1), splits);
  ObExtTableHostApi host = {};

  std::string json;
  ASSERT_EQ(OB_EXT_SUCCESS, ScanTaskProducer::Produce(
      plan, paimon::GetDefaultPool(), schema, {}, false, &host, json));
  rapidjson::Document result;
  result.Parse(json.data(), json.size());
  ASSERT_FALSE(result.HasParseError());
  const auto &tasks = result[OB_EXT_K_TASKS];
  ASSERT_EQ(2U, tasks.Size());
  ASSERT_TRUE(tasks[0].HasMember(OB_EXT_K_OB_FILE_SCAN));
  ASSERT_TRUE(tasks[1].HasMember(OB_EXT_K_OB_FILE_SCAN));
  EXPECT_EQ(2, tasks[0][OB_EXT_K_OB_FILE_SCAN][OB_EXT_K_OB_FILE_SCAN_VERSION].GetInt());
  EXPECT_EQ(2, tasks[1][OB_EXT_K_OB_FILE_SCAN][OB_EXT_K_OB_FILE_SCAN_VERSION].GetInt());
  const auto &dv0 = tasks[0][OB_EXT_K_OB_FILE_SCAN][OB_EXT_K_FILES][0][OB_EXT_K_PAIMON_DV];
  EXPECT_STREQ("file:///fixture/index", dv0[OB_EXT_K_OB_FILE_SCAN_PATH].GetString());
  ASSERT_TRUE(dv0.HasMember(OB_EXT_K_CARDINALITY));
  EXPECT_EQ(1, dv0[OB_EXT_K_CARDINALITY].GetInt64());
  const auto &dv1 = tasks[1][OB_EXT_K_OB_FILE_SCAN][OB_EXT_K_FILES][0][OB_EXT_K_PAIMON_DV];
  EXPECT_STREQ("oss://bucket/index", dv1[OB_EXT_K_OB_FILE_SCAN_PATH].GetString());
  EXPECT_FALSE(dv1.HasMember(OB_EXT_K_CARDINALITY));

  // Block sampling on a DV-enabled append-only table falls back all splits to SDK.
  std::string sample_json;
  ASSERT_EQ(OB_EXT_SUCCESS, ScanTaskProducer::Produce(
      plan, paimon::GetDefaultPool(), schema, {}, false, &host, sample_json, false, true));
  rapidjson::Document sample_result;
  sample_result.Parse(sample_json.data(), sample_json.size());
  ASSERT_FALSE(sample_result.HasParseError());
  EXPECT_FALSE(sample_result[OB_EXT_K_TASKS][0].HasMember(OB_EXT_K_OB_FILE_SCAN));
  EXPECT_FALSE(sample_result[OB_EXT_K_TASKS][1].HasMember(OB_EXT_K_OB_FILE_SCAN));
}

TEST(ObExtScanTaskProducerTest, OptionOverridesControlBitmap64Gating)
{
  auto make_plan = [](std::shared_ptr<paimon::Plan> &out_plan) {
    auto file = paimon::DataFileMeta::ForAppend(
        "a.parquet", 10, 3, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
        paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
    ASSERT_TRUE(file.ok());
    file.value()->delete_row_count = 0;
    paimon::DataSplitImpl::Builder builder(
        paimon::BinaryRow::EmptyRow(), 0, "/fixture/bucket-0", {file.value()});
    builder.WithDataDeletionFiles({paimon::DeletionFile("file:/fixture/index", 1, 22, 1)});
    auto split = builder.RawConvertible(true).Build();
    ASSERT_TRUE(split.ok());
    out_plan = std::make_shared<paimon::PlanImpl>(
        std::optional<int64_t>(1), std::vector<std::shared_ptr<paimon::Split>>{split.value()});
  };
  std::shared_ptr<paimon::Plan> plan;
  make_plan(plan);
  ObExtTableHostApi host = {};

  for (const bool schema_bitmap64 : {false, true}) {
    SCOPED_TRACE(schema_bitmap64);
    auto schema_result = paimon::TableSchema::Create(
        0, arrow::schema({arrow::field("id", arrow::int64())}), {}, {"id"},
        {{"deletion-vectors.enabled", "true"},
         {"deletion-vectors.bitmap64", schema_bitmap64 ? "true" : "false"}});
    ASSERT_TRUE(schema_result.ok());
    std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
    std::map<std::string, std::string> overrides = {
        {"deletion-vectors.bitmap64", schema_bitmap64 ? "false" : "true"}};
    std::string json;
    ASSERT_EQ(OB_EXT_SUCCESS, ScanTaskProducer::Produce(
        plan, paimon::GetDefaultPool(), schema, overrides, false, &host, json));
    rapidjson::Document result;
    result.Parse(json.data(), json.size());
    ASSERT_FALSE(result.HasParseError());
    const auto &task = result[OB_EXT_K_TASKS][0];
    EXPECT_EQ(schema_bitmap64, task.HasMember(OB_EXT_K_OB_FILE_SCAN));
    if (schema_bitmap64) {
      EXPECT_EQ(2, task[OB_EXT_K_OB_FILE_SCAN][OB_EXT_K_OB_FILE_SCAN_VERSION].GetInt());
    }
  }
}

TEST(ObExtScanTaskProducerTest, RejectsInvalidDeletionVectorMetadataPerSplit)
{
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("id", arrow::int64())}), {}, {"id"},
      {{"deletion-vectors.enabled", "true"}});
  ASSERT_TRUE(schema_result.ok());
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());

  const char *scenarios[] = {
      "empty_path", "negative_offset", "length_too_small", "length_too_large",
      "offset_overflow", "negative_cardinality", "cardinality_gt_rows", "count_mismatch"};
  for (const std::string scenario : scenarios) {
    SCOPED_TRACE(scenario);
    std::vector<std::shared_ptr<paimon::Split>> splits;
    for (int i = 0; i < 2; ++i) {
      std::vector<std::shared_ptr<paimon::DataFileMeta>> files;
      for (int f = 0; f < (i == 1 ? 2 : 1); ++f) {
        auto file = paimon::DataFileMeta::ForAppend(
            f == 0 ? "a.parquet" : "b.parquet", 10, 3, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
            paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt);
        ASSERT_TRUE(file.ok());
        file.value()->delete_row_count = 0;
        files.push_back(file.value());
      }
      paimon::DataSplitImpl::Builder builder(
          paimon::BinaryRow::EmptyRow(), i, "/fixture/bucket-" + std::to_string(i),
          std::move(files));
      if (i == 1) {
        if (scenario == "count_mismatch") {
          builder.WithDataDeletionFiles({paimon::DeletionFile("file:/fixture/index", 1, 22, 1)});
        } else {
          paimon::DeletionFile bad("file:/fixture/index", 1, 22, 1);
          if (scenario == "empty_path") {
            bad.path.clear();
          } else if (scenario == "negative_offset") {
            bad.offset = -1;
          } else if (scenario == "length_too_small") {
            bad.length = 4;
          } else if (scenario == "length_too_large") {
            bad.length = static_cast<int64_t>(std::numeric_limits<int32_t>::max()) + 1;
          } else if (scenario == "offset_overflow") {
            bad.offset = std::numeric_limits<int64_t>::max() - 20;
            bad.length = 22;
          } else if (scenario == "negative_cardinality") {
            bad.cardinality = -1;
          } else if (scenario == "cardinality_gt_rows") {
            bad.cardinality = 4;
          }
          builder.WithDataDeletionFiles({std::nullopt, bad});
        }
      }
      auto split = builder.RawConvertible(true).Build();
      ASSERT_TRUE(split.ok());
      splits.push_back(split.value());
    }
    auto plan = std::make_shared<paimon::PlanImpl>(std::optional<int64_t>(1), splits);
    ObExtTableHostApi host = {};
    std::string json;
    ASSERT_EQ(OB_EXT_SUCCESS, ScanTaskProducer::Produce(
        plan, paimon::GetDefaultPool(), schema, {}, false, &host, json));
    rapidjson::Document result;
    result.Parse(json.data(), json.size());
    ASSERT_FALSE(result.HasParseError());
    const auto &tasks = result[OB_EXT_K_TASKS];
    ASSERT_EQ(2U, tasks.Size());
    EXPECT_TRUE(tasks[0].HasMember(OB_EXT_K_OB_FILE_SCAN)) << scenario;
    EXPECT_FALSE(tasks[1].HasMember(OB_EXT_K_OB_FILE_SCAN)) << scenario;
  }
}

TEST(ObExtScanTaskProducerTest, PopulationPrecedesPruning)
{
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("id", arrow::int64())}), {}, {}, {});
  ASSERT_TRUE(schema_result.ok());
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
  auto a = paimon::DataFileMeta::ForAppend(
      "first.parquet", 100, 10, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
      paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt).value();
  auto b = paimon::DataFileMeta::ForAppend(
      "second.parquet", 200, 20, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
      paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt).value();
  a->delete_row_count = 0;
  b->delete_row_count = 0;
  auto first = paimon::DataSplitImpl::Builder(paimon::BinaryRow::EmptyRow(), 0, "file:///bucket-0", {a})
      .WithSnapshot(7).RawConvertible(true).Build().value();
  auto second = paimon::DataSplitImpl::Builder(paimon::BinaryRow::EmptyRow(), 0, "file:///bucket-0", {b})
      .WithSnapshot(7).RawConvertible(true).Build().value();
  auto full = std::make_shared<paimon::PlanImpl>(
      std::optional<int64_t>(7), std::vector<std::shared_ptr<paimon::Split>>{first, second});
  auto pruned = std::make_shared<paimon::PlanImpl>(
      std::optional<int64_t>(7), std::vector<std::shared_ptr<paimon::Split>>{second});
  ObExtTableHostApi host{};
  ScanStatistics stats;
  stats.population = full;
  stats.snapshot_id = 7;
  stats.snapshot_time_us = 1700000000000LL;
  stats.branch = "main";
  std::string json;
  rapidjson::Document result;
  ASSERT_EQ(OB_EXT_SUCCESS, ScanTaskProducer::Produce(pruned, paimon::GetDefaultPool(), schema, {},
      false, &host, json, false, false, stats));
  result.Parse(json.c_str());
  ASSERT_FALSE(result.HasParseError());
  const auto &summary = result[OB_EXT_K_PLAN_SUMMARY];
  EXPECT_EQ(7, summary[OB_EXT_K_SNAPSHOT_ID].GetInt64());
  EXPECT_EQ(1700000000000LL, summary["snapshot_time_us"].GetInt64());
  EXPECT_EQ(2, summary[OB_EXT_K_TOTAL_FILE_COUNT].GetInt64());
  EXPECT_EQ(30, summary[OB_EXT_K_EXACT_MERGED_ROWS].GetInt64());
  EXPECT_EQ(0, summary[OB_EXT_K_UNMERGED_RAW_ROWS].GetInt64());
  EXPECT_EQ(300, summary["partition_total_bytes"].GetInt64());
  EXPECT_EQ(1, summary[OB_EXT_K_RETAINED_FILE_COUNT].GetInt64());
  EXPECT_EQ(200, summary[OB_EXT_K_RETAINED_TOTAL_BYTES].GetInt64());
  EXPECT_FALSE(summary[OB_EXT_K_IS_PK_TABLE].GetBool());
  EXPECT_TRUE(summary[OB_EXT_K_IS_NATIVE_DIRECT_READ].GetBool());
  EXPECT_FALSE(summary[OB_EXT_K_PLUGIN_SAMPLED].GetBool());
  EXPECT_EQ(7, result[OB_EXT_K_CATALOG_CONTEXT]["snapshot_id"].GetInt64());
  EXPECT_STREQ("main", result[OB_EXT_K_CATALOG_CONTEXT]["branch"].GetString());

  stats.snapshot_id = 8;
  EXPECT_EQ(OB_EXT_INVALID_DATA, ScanTaskProducer::Produce(full, paimon::GetDefaultPool(), schema, {},
      false, &host, json, false, false, stats));
  EXPECT_TRUE(json.empty());
}

TEST(ObExtScanTaskProducerTest, ManifestColumnsEmitNullCountAndNumericBounds)
{
  auto pool = paimon::GetDefaultPool();
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("id", arrow::int64()), arrow::field("name", arrow::utf8())}),
      {}, {}, {});
  ASSERT_TRUE(schema_result.ok());
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());

  auto make_stats = [&](std::optional<int64_t> min_id, std::optional<int64_t> max_id,
                        int64_t id_nulls, int64_t name_nulls) {
    paimon::BinaryRow lo(2), hi(2);
    paimon::BinaryRowWriter lo_w(&lo, 0, pool.get());
    paimon::BinaryRowWriter hi_w(&hi, 0, pool.get());
    if (min_id.has_value()) { lo_w.WriteLong(0, *min_id); } else { lo_w.SetNullAt(0); }
    if (max_id.has_value()) { hi_w.WriteLong(0, *max_id); } else { hi_w.SetNullAt(0); }
    lo_w.WriteString(1, paimon::BinaryString::FromString("a", pool.get()));
    hi_w.WriteString(1, paimon::BinaryString::FromString("z", pool.get()));
    lo_w.Complete();
    hi_w.Complete();
    return paimon::SimpleStats(
        lo, hi, paimon::BinaryArray::FromLongArray({id_nulls, name_nulls}, pool.get()));
  };

  auto f1 = paimon::DataFileMeta::ForAppend(
      "f1.parquet", 100, 10, make_stats(10, 50, 2, 4), 0, 0, 0,
      paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt).value();
  auto f2 = paimon::DataFileMeta::ForAppend(
      "f2.parquet", 120, 5, make_stats(std::nullopt, std::nullopt, 5, 1), 0, 0, 0,
      paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt).value();
  f1->delete_row_count = 0;
  f2->delete_row_count = 0;
  auto split = paimon::DataSplitImpl::Builder(paimon::BinaryRow::EmptyRow(), 0, "file:///bucket-0", {f1, f2})
      .WithSnapshot(3).RawConvertible(true).Build().value();
  auto plan = std::make_shared<paimon::PlanImpl>(
      std::optional<int64_t>(3), std::vector<std::shared_ptr<paimon::Split>>{split});
  ObExtTableHostApi host{};
  ScanStatistics stats;
  stats.population = plan;
  stats.snapshot_id = 3;
  stats.branch = "main";
  std::string json;
  ASSERT_EQ(OB_EXT_SUCCESS, ScanTaskProducer::Produce(
      plan, pool, schema, {}, false, &host, json, false, false, stats));
  rapidjson::Document result;
  result.Parse(json.c_str());
  ASSERT_FALSE(result.HasParseError());
  const auto &summary = result[OB_EXT_K_PLAN_SUMMARY];
  EXPECT_EQ(15, summary[OB_EXT_K_EXACT_MERGED_ROWS].GetInt64());
  ASSERT_TRUE(summary.HasMember("manifest_columns"));
  const auto &cols = summary["manifest_columns"];
  ASSERT_EQ(2U, cols.Size());
  EXPECT_EQ(0, cols[0]["field_id"].GetInt());
  EXPECT_EQ(7, cols[0]["null_count"].GetInt64());
  EXPECT_STREQ("10", cols[0]["min"].GetString());
  EXPECT_STREQ("50", cols[0]["max"].GetString());
  EXPECT_EQ(1, cols[1]["field_id"].GetInt());
  EXPECT_EQ(5, cols[1]["null_count"].GetInt64());
  EXPECT_FALSE(cols[1].HasMember("min"));
  EXPECT_FALSE(cols[1].HasMember("max"));
}

TEST(ObExtScanTaskProducerTest, PrimaryKeyTableEmitsUniqueNonnullAndSkipsManifestColumns)
{
  auto schema_result = paimon::TableSchema::Create(
      0, arrow::schema({arrow::field("id", arrow::int64(), false)}), {}, {"id"}, {});
  ASSERT_TRUE(schema_result.ok());
  std::shared_ptr<paimon::TableSchema> schema(std::move(schema_result).value());
  auto file = paimon::DataFileMeta::ForAppend(
      "pk.parquet", 150, 15, paimon::SimpleStats::EmptyStats(), 0, 0, 0,
      paimon::FileSource::Append(), std::nullopt, std::nullopt, std::nullopt, std::nullopt).value();
  file->delete_row_count = 0;
  auto split = paimon::DataSplitImpl::Builder(paimon::BinaryRow::EmptyRow(), 0, "file:///bucket-0", {file})
      .WithSnapshot(5).RawConvertible(false).Build().value();
  auto plan = std::make_shared<paimon::PlanImpl>(
      std::optional<int64_t>(5), std::vector<std::shared_ptr<paimon::Split>>{split});
  ObExtTableHostApi host{};
  ScanStatistics stats;
  stats.population = plan;
  stats.snapshot_id = 5;
  stats.branch = "main";
  std::string json;
  ASSERT_EQ(OB_EXT_SUCCESS, ScanTaskProducer::Produce(
      plan, paimon::GetDefaultPool(), schema, {}, false, &host, json, false, false, stats));
  rapidjson::Document result;
  result.Parse(json.c_str());
  ASSERT_FALSE(result.HasParseError());
  const auto &summary = result[OB_EXT_K_PLAN_SUMMARY];
  EXPECT_TRUE(summary[OB_EXT_K_IS_PK_TABLE].GetBool());
  EXPECT_EQ(0, summary["unique_nonnull_field_id"].GetInt64());
  EXPECT_FALSE(summary.HasMember("manifest_columns"));
}

}  // namespace
}  // namespace ob_ext_paimon
