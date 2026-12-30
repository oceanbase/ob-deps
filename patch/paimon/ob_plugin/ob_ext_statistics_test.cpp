// Copyright 2026-present Alibaba Inc.
// SPDX-License-Identifier: Apache-2.0
#include "ob_ext_statistics.h"
#include "paimon/ob_external_table_plugin.h"

#include <gtest/gtest.h>
#include <rapidjson/document.h>
#include <string>
#include <utility>
#include <vector>
#include <algorithm>
#include <map>
#include <cstring>
#include <cstdlib>

namespace ob_ext_paimon {
namespace {

const char *kSparkStatistics = R"({"snapshotId":1,"schemaId":0,"mergedRecordCount":8,
  "mergedRecordSize":928,"colStats":{
    "id":{"colId":0,"distinctCount":8,"min":"1","max":"8","nullCount":0,"avgLen":8,"maxLen":8},
    "value":{"colId":1,"distinctCount":3,"min":"1","max":"3","nullCount":2,"avgLen":4,"maxLen":4}}})";

TEST(ObExtStatisticsTest, DecodesSparkStatisticsByFieldId)
{
  StatisticsFile stats;
  ASSERT_EQ(OB_EXT_SUCCESS, DecodeStatisticsFile(kSparkStatistics, stats));
  EXPECT_EQ(1, stats.snapshot_id);
  EXPECT_EQ(0, stats.schema_id);
  EXPECT_EQ(8, stats.row_count);
  ASSERT_EQ(2, stats.columns.size());
  EXPECT_EQ(1, stats.columns[1].field_id);
  EXPECT_EQ(2, stats.columns[1].null_count);
  EXPECT_EQ(3, stats.columns[1].ndv);
}

TEST(ObExtStatisticsTest, RejectsMalformedEnvelopeAndDuplicateIdentity)
{
  const char *invalid[] = {
    "{}", "[]", "broken", R"({"snapshotId":1,"schemaId":0,"mergedRecordCount":-1})",
    R"({"snapshotId":1,"schemaId":0,"mergedRecordCount":8.0})",
    R"({"snapshotId":1,"schemaId":0,"mergedRecordCount":9223372036854775808})",
    R"({"snapshotId":1,"schemaId":0,"mergedRecordCount":8,"colStats":[]})",
    R"({"snapshotId":1,"schemaId":0,"mergedRecordCount":8,"colStats":{"a":{"colId":0},"b":{"colId":0}}})",
    R"({"snapshotId":1,"schemaId":0,"mergedRecordCount":8,"colStats":{"a":{"colId":2147483648}}})"};
  StatisticsFile stats;
  for (const char *json : invalid) {
    SCOPED_TRACE(json);
    ASSERT_EQ(OB_EXT_SUCCESS, DecodeStatisticsFile(kSparkStatistics, stats));
    EXPECT_NE(OB_EXT_SUCCESS, DecodeStatisticsFile(json, stats));
    EXPECT_EQ(-1, stats.row_count);
    EXPECT_TRUE(stats.columns.empty());
  }
}

TEST(ObExtStatisticsTest, DistinguishesKnownZeroAndUnknownMetrics)
{
  StatisticsFile stats;
  ASSERT_EQ(OB_EXT_SUCCESS, DecodeStatisticsFile(
      R"({"snapshotId":1,"schemaId":0,"mergedRecordCount":3,"colStats":{
      "allnull":{"colId":0,"nullCount":3,"distinctCount":0},
      "missing":{"colId":1},"badnull":{"colId":2,"nullCount":4,"distinctCount":2},
      "badndv":{"colId":3,"nullCount":2,"distinctCount":2}}})", stats));
  ASSERT_EQ(4, stats.columns.size());
  EXPECT_EQ(0, stats.columns[0].ndv);
  EXPECT_EQ(3, stats.columns[0].null_count);
  EXPECT_EQ(-1, stats.columns[1].ndv);
  EXPECT_EQ(-1, stats.columns[1].null_count);
  EXPECT_EQ(-1, stats.columns[2].null_count);
  EXPECT_EQ(2, stats.columns[2].ndv);
  EXPECT_EQ(2, stats.columns[3].null_count);
  EXPECT_EQ(-1, stats.columns[3].ndv);
  ASSERT_EQ(OB_EXT_SUCCESS, DecodeStatisticsFile(
      R"({"snapshotId":1,"schemaId":0,"mergedRecordCount":0})", stats));
  EXPECT_EQ(0, stats.row_count);
}

TEST(ObExtStatisticsTest, MapsSchemaByIdAndNeverImportsPhysicalSize)
{
  StatisticsFile stats;
  ASSERT_EQ(OB_EXT_SUCCESS, DecodeStatisticsFile(kSparkStatistics, stats));
  const std::string schema = R"({"columns":[
    {"field_id":1,"name":"renamed","ext_type":"INT"},
    {"field_id":0,"name":"id","ext_type":"BIGINT"}]})";
  const std::string context = R"({"schema_id":0,"snapshot_id":2,"branch":"main"})";
  std::string output;
  ASSERT_EQ(OB_EXT_SUCCESS, BuildStatisticsJson(stats, schema, context, output));
  rapidjson::Document doc;
  doc.Parse(output.data(), output.size());
  ASSERT_FALSE(doc.HasParseError());
  EXPECT_EQ(8, doc[OB_EXT_K_ROW_COUNT].GetInt64());
  EXPECT_EQ(2, doc[OB_EXT_K_CATALOG_CONTEXT]["snapshot_id"].GetInt64());
  EXPECT_FALSE(doc[OB_EXT_K_STAT_ESTIMATE_ONLY].GetBool());
  EXPECT_FALSE(doc.HasMember(OB_EXT_K_BYTE_SIZE));
  ASSERT_EQ(2, doc[OB_EXT_K_COLUMNS].Size());
  EXPECT_STREQ("BIGINT", doc[OB_EXT_K_COLUMNS][0][OB_EXT_K_EXT_TYPE].GetString());
  EXPECT_STREQ("INT", doc[OB_EXT_K_COLUMNS][1][OB_EXT_K_EXT_TYPE].GetString());
  EXPECT_TRUE(doc[OB_EXT_K_COLUMNS][1][OB_EXT_K_STAT_NDV_IS_APPROXIMATE].GetBool());
  EXPECT_EQ(OB_EXT_INVALID_DATA, BuildStatisticsJson(stats, schema, "{}", output));
  EXPECT_TRUE(output.empty());
}

TEST(ObExtStatisticsTest, RegistersCallbacksForCurrentAbiOnly)
{
  const auto *api = ob_ext_table_plugin_get_api(OB_EXT_TABLE_PLUGIN_ABI_VERSION);
  ASSERT_NE(nullptr, api);
  ASSERT_NE(nullptr, api->plugin_version);
  EXPECT_STREQ("0.1.6", api->plugin_version());
  EXPECT_NE(nullptr, api->fetch_statistics);
  EXPECT_NE(nullptr, api->stats_destroy);
  EXPECT_EQ(nullptr, ob_ext_table_plugin_get_api(3));
  EXPECT_EQ(nullptr, ob_ext_table_plugin_get_api(2));
  EXPECT_EQ(nullptr, ob_ext_table_plugin_get_api(1));
  EXPECT_EQ(nullptr, ob_ext_table_plugin_get_api(0));
  EXPECT_EQ(nullptr, ob_ext_table_plugin_get_api(OB_EXT_TABLE_PLUGIN_ABI_VERSION + 1));
}

struct StatisticsHost {
  struct Stream { const std::string *data; size_t offset = 0; };
  ObExtTableHostApi host{};
  std::map<std::string, std::string> files;
  std::string uri;
  int opens = 0;
  int closes = 0;
  int allocations = 0;
  int frees = 0;

  StatisticsHost()
  {
    static int sequence = 0;
    uri = "file:///statistics-callback-" + std::to_string(++sequence);
    host.ctx = this;
    host.mem.mem_alloc = Alloc;
    host.mem.mem_free = Free;
    host.io.file_open = Open;
    host.io.file_length = Length;
    host.io.file_read = Read;
    host.io.file_close = Close;
    host.io.file_status = Status;
    host.log = Log;
    files[uri + "/snapshot/snapshot-1"] = Snapshot(1, "APPEND", 8);
    files[uri + "/snapshot/snapshot-2"] = Snapshot(2, "ANALYZE", 0);
    files[uri + "/statistics/stat-fixture"] = kSparkStatistics;
    files[uri + "/schema/schema-0"] = R"({"version":3,"id":0,"fields":[
      {"id":0,"name":"id","type":"BIGINT"},{"id":1,"name":"value","type":"INT"}],
      "highestFieldId":1,"partitionKeys":[],"primaryKeys":[],
      "options":{"bucket":"-1","file.format":"parquet"},"timeMillis":1})";
  }

  static void *Alloc(void *ctx, int64_t size, int64_t alignment)
  {
    void *buffer = nullptr;
    if (posix_memalign(&buffer, alignment > 0 ? alignment : 8, size > 0 ? size : 1) == 0) {
      ++static_cast<StatisticsHost *>(ctx)->allocations;
    }
    return buffer;
  }

  static void Free(void *ctx, void *buffer, int64_t)
  {
    ++static_cast<StatisticsHost *>(ctx)->frees;
    std::free(buffer);
  }

  static void *Open(void *ctx, const char *path)
  {
    auto *self = static_cast<StatisticsHost *>(ctx);
    const auto found = self->files.find(path);
    Stream *result = nullptr;
    if (found != self->files.end()) {
      ++self->opens;
      result = new Stream{&found->second, 0};
    }
    return result;
  }

  static int64_t Length(void *, void *stream)
  {
    return static_cast<Stream *>(stream)->data->size();
  }

  static int64_t Read(void *, void *stream, char *buffer, int64_t size)
  {
    auto *input = static_cast<Stream *>(stream);
    const size_t count = std::min(static_cast<size_t>(size), input->data->size() - input->offset);
    std::memcpy(buffer, input->data->data() + input->offset, count);
    input->offset += count;
    return count;
  }

  static void Close(void *ctx, void *stream)
  {
    ++static_cast<StatisticsHost *>(ctx)->closes;
    delete static_cast<Stream *>(stream);
  }

  static int32_t Status(void *ctx, const char *path, int64_t *size,
                        int64_t *mtime, int32_t *is_dir)
  {
    auto *self = static_cast<StatisticsHost *>(ctx);
    const auto found = self->files.find(path);
    int32_t ret = OB_EXT_FILE_NOT_EXIST;
    if (found != self->files.end()) {
      *size = found->second.size();
      *mtime = 1;
      *is_dir = 0;
      ret = OB_EXT_SUCCESS;
    }
    return ret;
  }

  static void Log(void *, int32_t, const char *, int32_t, const char *, const char *)
  {
  }

  std::string Snapshot(int64_t id, const char *kind, int64_t delta,
                       const std::string &statistics = "stat-fixture", int64_t schema = 0, int64_t rows = 8)
  {
    std::string ret = "{\"version\":3,\"id\":" + std::to_string(id)
        + ",\"schemaId\":" + std::to_string(schema)
        + ",\"baseManifestList\":\"base\",\"deltaManifestList\":\"delta\","
          "\"commitUser\":\"test\",\"commitIdentifier\":1,\"commitKind\":\"" + kind
        + "\",\"timeMillis\":1,\"totalRecordCount\":" + std::to_string(rows)
        + ",\"deltaRecordCount\":" + std::to_string(delta);
    if (!statistics.empty()) {
      ret += ",\"statistics\":\"" + statistics + "\"";
    }
    ret += "}";
    return ret;
  }

  int Fetch(const char *filter, std::string &output, int64_t target = 2, const std::string &branch = "main")
  {
    const auto *api = ob_ext_table_plugin_get_api(OB_EXT_TABLE_PLUGIN_ABI_VERSION);
    char *buffer = nullptr;
    int32_t len = 0;
    const std::string options = R"({"version":1,"catalog_context":{"schema_id":0,"snapshot_id":)"
        + std::to_string(target) + R"(,"branch":")" + branch + R"("}})";
    const int ret = api->fetch_statistics(uri.c_str(), options.c_str(), filter, &buffer, &len, &host);
    if (ret == OB_EXT_SUCCESS && buffer != nullptr) {
      output.assign(buffer, len);
      EXPECT_EQ('\0', buffer[len]);
    } else {
      EXPECT_EQ(nullptr, buffer);
      EXPECT_EQ(0, len);
    }
    api->stats_destroy(buffer, len, &host);
    EXPECT_EQ(opens, closes);
    EXPECT_EQ(allocations, frees);
    return ret;
  }
};

TEST(ObExtStatisticsTest, RejectsInvalidBranchBeforeReadingSnapshot)
{
  StatisticsHost fixture;
  const auto *api = ob_ext_table_plugin_get_api(OB_EXT_TABLE_PLUGIN_ABI_VERSION);
  ASSERT_NE(nullptr, api);
  char *buffer = nullptr;
  int32_t len = 0;
  EXPECT_EQ(OB_EXT_INVALID_ARGUMENT, api->fetch_statistics(fixture.uri.c_str(),
      R"({"version":1,"catalog_context":{"schema_id":0,"snapshot_id":2,"branch":"../other"}})",
      nullptr, &buffer, &len, &fixture.host));
  EXPECT_EQ(nullptr, buffer);
  EXPECT_EQ(0, len);
  EXPECT_EQ(0, fixture.opens);
}

TEST(ObExtStatisticsTest, CallbackReadsPinnedSnapshotThroughHostIoAndReleasesBuffer)
{
  StatisticsHost fixture;
  std::string output;
  ASSERT_EQ(OB_EXT_SUCCESS, fixture.Fetch(nullptr, output));
  rapidjson::Document doc;
  doc.Parse(output.data(), output.size());
  ASSERT_FALSE(doc.HasParseError());
  EXPECT_EQ(8, doc[OB_EXT_K_ROW_COUNT].GetInt64());
  EXPECT_EQ(2, doc[OB_EXT_K_CATALOG_CONTEXT]["snapshot_id"].GetInt64());
  ASSERT_EQ(2, doc[OB_EXT_K_COLUMNS].Size());
  EXPECT_EQ(3, doc[OB_EXT_K_COLUMNS][1][OB_EXT_K_STAT_NUM_DISTINCT].GetInt64());
  EXPECT_FALSE(doc[OB_EXT_K_STAT_ESTIMATE_ONLY].GetBool());
  EXPECT_EQ(1, fixture.allocations);
}

TEST(ObExtStatisticsTest, CallbackConvertsDateBoundsFromPaimonStatistics)
{
  StatisticsHost fixture;
  fixture.files[fixture.uri + "/schema/schema-0"] = R"({"version":3,"id":0,"fields":[
    {"id":0,"name":"id","type":"BIGINT"},{"id":1,"name":"ship_date","type":"DATE"}],
    "highestFieldId":1,"partitionKeys":[],"primaryKeys":[],
    "options":{"bucket":"-1","file.format":"parquet"},"timeMillis":1})";
  fixture.files[fixture.uri + "/statistics/stat-fixture"] =
      R"({"snapshotId":1,"schemaId":0,"mergedRecordCount":8,"colStats":{
        "old_name":{"colId":1,"distinctCount":3,"min":"8036","max":"10561","nullCount":2},
        "id":{"colId":0,"min":"8036","max":"10561"}}})";
  std::string output;
  ASSERT_EQ(OB_EXT_SUCCESS, fixture.Fetch(nullptr, output));
  rapidjson::Document doc;
  doc.Parse(output.data(), output.size());
  ASSERT_FALSE(doc.HasParseError());
  const auto &cols = doc[OB_EXT_K_COLUMNS];
  ASSERT_EQ(2U, cols.Size());
  ASSERT_EQ(1, cols[0][OB_EXT_K_FIELD_ID].GetInt());
  ASSERT_TRUE(cols[0].HasMember("min") && cols[0].HasMember("max"));
  EXPECT_STREQ("1992-01-02", cols[0]["min"].GetString());
  EXPECT_STREQ("1998-12-01", cols[0]["max"].GetString());
  EXPECT_EQ(3, cols[0][OB_EXT_K_STAT_NUM_DISTINCT].GetInt64());
  EXPECT_EQ(2, cols[0][OB_EXT_K_STAT_NULL_COUNT].GetInt64());
  EXPECT_STREQ("8036", cols[1]["min"].GetString());
  EXPECT_STREQ("10561", cols[1]["max"].GetString());
}

TEST(ObExtStatisticsTest, DateBoundsAreOptionalAndValidatedAsAPair)
{
  const std::string schema = R"({"columns":[{"field_id":1,"ext_type":"DATE"}]})";
  const std::string context = R"({"schema_id":0,"snapshot_id":2,"branch":"main"})";
  struct Case {
    const char *lower;
    const char *upper;
    const char *expected_lower;
    const char *expected_upper;
    bool historical = false;
  };
  const Case cases[] = {
      {"-1", "0", "1969-12-31", "1970-01-01"},
      {"11016", "2000-02-29", "2000-02-29", "2000-02-29"},
      {"-719162", "2932896", "0001-01-01", "9999-12-31"},
      {"-719163", "0", nullptr, nullptr},
      {"0", "2932897", nullptr, nullptr},
      {"0", "2147483648", nullptr, nullptr},
      {"0", "10561x", nullptr, nullptr},
      {"1999-02-29", "2000-02-29", nullptr, nullptr},
      {"10", "9", nullptr, nullptr},
      {"", "0", nullptr, nullptr},
      {"0", "11016", nullptr, nullptr, true}};
  for (const auto &test : cases) {
    SCOPED_TRACE(std::string(test.lower) + ".." + test.upper);
    StatisticsFile stats;
    stats.row_count = 8;
    stats.estimate_only = test.historical;
    StatisticsColumn date;
    date.field_id = 1;
    date.minimum = test.lower;
    date.maximum = test.upper;
    date.ndv = 1;
    date.null_count = 2;
    stats.columns.push_back(date);
    std::string output;
    ASSERT_EQ(OB_EXT_SUCCESS, BuildStatisticsJson(stats, schema, context, output));
    rapidjson::Document doc;
    doc.Parse(output.data(), output.size());
    ASSERT_FALSE(doc.HasParseError());
    const auto &col = doc[OB_EXT_K_COLUMNS][0];
    EXPECT_EQ(1, col[OB_EXT_K_STAT_NUM_DISTINCT].GetInt64());
    EXPECT_EQ(2, col[OB_EXT_K_STAT_NULL_COUNT].GetInt64());
    ASSERT_EQ(test.expected_lower != nullptr, col.HasMember("min"));
    ASSERT_EQ(test.expected_upper != nullptr, col.HasMember("max"));
    if (test.expected_lower != nullptr) {
      EXPECT_STREQ(test.expected_lower, col["min"].GetString());
      EXPECT_STREQ(test.expected_upper, col["max"].GetString());
    }
  }
}

TEST(ObExtStatisticsTest, CallbackUsesInheritedStatisticsAfterWritesOrExpiredHistory)
{
  for (const char *kind : {"APPEND", "OVERWRITE", "COMPACT", "ANALYZE"}) {
    StatisticsHost fixture;
    std::string output;
    fixture.files[fixture.uri + "/snapshot/snapshot-2"] = fixture.Snapshot(2, kind, 0);
    if (std::string(kind) == "ANALYZE") {
      fixture.files.erase(fixture.uri + "/snapshot/snapshot-1");
    }
    ASSERT_EQ(OB_EXT_SUCCESS, fixture.Fetch(nullptr, output));
    rapidjson::Document doc;
    doc.Parse(output.data(), output.size());
    ASSERT_FALSE(doc.HasParseError());
    EXPECT_TRUE(doc[OB_EXT_K_STAT_ESTIMATE_ONLY].GetBool());
    EXPECT_EQ(1, doc[OB_EXT_K_CATALOG_CONTEXT]["snapshot_id"].GetInt64());
    EXPECT_EQ(3, doc[OB_EXT_K_COLUMNS][1][OB_EXT_K_STAT_NUM_DISTINCT].GetInt64());
    EXPECT_FALSE(doc[OB_EXT_K_COLUMNS][1].HasMember("min"));
    EXPECT_FALSE(doc[OB_EXT_K_COLUMNS][1].HasMember("max"));
  }
}

TEST(ObExtStatisticsTest, CallbackFindsNearestStatisticsOnScanBranchAndSchema)
{
  StatisticsHost fixture;
  const std::string root = fixture.uri + "/branch/branch-dev";
  fixture.files[root + "/schema/schema-0"] = fixture.files[fixture.uri + "/schema/schema-0"];
  fixture.files[root + "/snapshot/snapshot-1"] = fixture.Snapshot(1, "APPEND", 8);
  fixture.files[root + "/snapshot/snapshot-2"] = fixture.Snapshot(2, "APPEND", 2, "stat-new", 0, 10);
  fixture.files[root + "/snapshot/snapshot-3"] = fixture.Snapshot(3, "APPEND", 5, "", 0, 15);
  fixture.files[root + "/snapshot/snapshot-4"] = fixture.Snapshot(4, "COMPACT", 0, "", 0, 15);
  fixture.files[fixture.uri + "/statistics/stat-new"] =
      R"({"snapshotId":2,"schemaId":0,"mergedRecordCount":10,"colStats":{"c":{"colId":1,"distinctCount":7}}})";
  std::string output;
  ASSERT_EQ(OB_EXT_SUCCESS, fixture.Fetch(nullptr, output, 4, "dev"));
  rapidjson::Document doc;
  doc.Parse(output.data(), output.size());
  ASSERT_FALSE(doc.HasParseError());
  EXPECT_TRUE(doc[OB_EXT_K_STAT_ESTIMATE_ONLY].GetBool());
  EXPECT_STREQ("dev", doc[OB_EXT_K_CATALOG_CONTEXT]["branch"].GetString());
  EXPECT_EQ(2, doc[OB_EXT_K_CATALOG_CONTEXT]["snapshot_id"].GetInt64());
  EXPECT_EQ(10, doc[OB_EXT_K_ROW_COUNT].GetInt64());
  EXPECT_EQ(7, doc[OB_EXT_K_COLUMNS][0][OB_EXT_K_STAT_NUM_DISTINCT].GetInt64());

  fixture.files[root + "/snapshot/snapshot-3"] = fixture.Snapshot(3, "APPEND", 5, "", 1, 15);
  EXPECT_NE(OB_EXT_SUCCESS, fixture.Fetch(nullptr, output, 4, "dev"));
}

TEST(ObExtStatisticsTest, CallbackAcceptsOldReferenceWithoutReadingInterveningWrites)
{
  StatisticsHost fixture;
  fixture.files[fixture.uri + "/snapshot/snapshot-1000"] = fixture.Snapshot(1000, "APPEND", 1);
  std::string output;
  ASSERT_EQ(OB_EXT_SUCCESS, fixture.Fetch(nullptr, output, 1000));
  rapidjson::Document doc;
  doc.Parse(output.data(), output.size());
  ASSERT_FALSE(doc.HasParseError());
  EXPECT_TRUE(doc[OB_EXT_K_STAT_ESTIMATE_ONLY].GetBool());
}

TEST(ObExtStatisticsTest, CallbackChecksSourceRowsAndRejectsFutureStatistics)
{
  StatisticsHost fixture;
  std::string output;
  const std::string path = fixture.uri + "/statistics/stat-fixture";
  fixture.files[path] = R"({"snapshotId":1,"schemaId":0,"mergedRecordCount":9})";
  EXPECT_EQ(OB_EXT_INVALID_DATA, fixture.Fetch(nullptr, output));
  fixture.files[path] = R"({"snapshotId":1,"schemaId":0,"mergedRecordCount":5})";
  ASSERT_EQ(OB_EXT_SUCCESS, fixture.Fetch(nullptr, output));
  rapidjson::Document doc;
  doc.Parse(output.data(), output.size());
  ASSERT_FALSE(doc.HasParseError());
  EXPECT_FALSE(doc[OB_EXT_K_STAT_ESTIMATE_ONLY].GetBool());
  fixture.files[path] = R"({"snapshotId":3,"schemaId":0,"mergedRecordCount":8})";
  EXPECT_EQ(OB_EXT_NOT_SUPPORTED, fixture.Fetch(nullptr, output));
}

TEST(ObExtStatisticsTest, CallbackReturnsNoStatisticsWhenNoneWereRecorded)
{
  StatisticsHost fixture;
  fixture.files[fixture.uri + "/snapshot/snapshot-1"] = fixture.Snapshot(1, "APPEND", 8, "");
  fixture.files[fixture.uri + "/snapshot/snapshot-2"] = fixture.Snapshot(2, "APPEND", 2, "");
  std::string output;
  EXPECT_EQ(OB_EXT_ENTRY_NOT_EXIST, fixture.Fetch(nullptr, output));
  EXPECT_EQ(0, fixture.allocations);
}

TEST(ObExtStatisticsTest, CallbackRejectsMissingCorruptOrWrongSchemaStatistics)
{
  StatisticsHost fixture;
  std::string output;
  fixture.files.erase(fixture.uri + "/statistics/stat-fixture");
  EXPECT_NE(OB_EXT_SUCCESS, fixture.Fetch(nullptr, output));
  fixture.files[fixture.uri + "/statistics/stat-fixture"] = "broken JSON";
  EXPECT_EQ(OB_EXT_INVALID_DATA, fixture.Fetch(nullptr, output));
  fixture.files[fixture.uri + "/statistics/stat-fixture"] =
      R"({"snapshotId":1,"schemaId":1,"mergedRecordCount":8})";
  EXPECT_EQ(OB_EXT_NOT_SUPPORTED, fixture.Fetch(nullptr, output));
  EXPECT_EQ(0, fixture.allocations);
}

TEST(ObExtStatisticsTest, CallbackRejectsPartitionScopeAndInvalidRequest)
{
  StatisticsHost fixture;
  std::string output;
  EXPECT_EQ(OB_EXT_NOT_SUPPORTED, fixture.Fetch("{}", output));
  const auto *api = ob_ext_table_plugin_get_api(OB_EXT_TABLE_PLUGIN_ABI_VERSION);
  char *buffer = nullptr;
  int32_t len = 0;
  EXPECT_EQ(OB_EXT_INVALID_ARGUMENT, api->fetch_statistics(
      fixture.uri.c_str(), "{}", nullptr, &buffer, &len, &fixture.host));
  EXPECT_EQ(nullptr, buffer);
  EXPECT_EQ(0, len);
  EXPECT_EQ(0, fixture.opens);
}

}  // namespace
}  // namespace ob_ext_paimon
