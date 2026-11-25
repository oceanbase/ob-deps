/*
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include "arrow/api.h"
#include "arrow/c/abi.h"
#include "arrow/c/bridge.h"
#include "arrow/util/base64.h"
#include "gtest/gtest.h"
#include "paimon/common/utils/scope_guard.h"
#include "paimon/core/io/data_file_meta.h"
#include "paimon/core/table/source/data_split_impl.h"
#include "paimon/defs.h"
#include "paimon/fs/local/local_file_system.h"
#include "paimon/memory/memory_pool.h"
#include "paimon/ob_plugin/ob_ext_plugin_host.h"
#include "paimon/ob_plugin/ob_external_table_plugin.h"
#include "paimon/ob_plugin/ob_file_url_reader.h"
#include "paimon/predicate/literal.h"
#include "paimon/predicate/predicate_builder.h"
#include "paimon/read_context.h"
#include "paimon/scan_context.h"
#include "paimon/table/source/table_read.h"
#include "paimon/table/source/table_scan.h"
#include "paimon/testing/utils/testharness.h"

namespace paimon::test {
class ObFileUrlReadTest : public ::testing::Test {
 protected:
    void SetUp() override {
        LocalFileSystem fs;
        ASSERT_OK(fs.ReadFile(path_ + "/schema/schema-0", &schema_));
        ScanContextBuilder scan(path_);
        scan.SetTableSchema(schema_);
        scan.AddOption(Options::SCAN_SNAPSHOT_ID, "3");
        scan.SetPartitionFilter({{{"p0", "0"}, {"p1", "0"}}});
        ASSERT_OK_AND_ASSIGN(auto ctx, scan.Finish());
        ASSERT_OK_AND_ASSIGN(auto table_scan, TableScan::Create(std::move(ctx)));
        ASSERT_OK_AND_ASSIGN(auto plan, table_scan->CreatePlan());
        ASSERT_EQ(plan->Splits().size(), 1);
        split_ = std::dynamic_pointer_cast<DataSplitImpl>(plan->Splits().front());
        ASSERT_TRUE(split_);
        ASSERT_FALSE(split_->DataFiles().empty());
        ASSERT_FALSE(split_->RawConvertible());
    }

    const std::string path_ = GetDataDir() + "/parquet/pk_table_with_mor.db/pk_table_with_mor";
    std::string schema_;
    std::shared_ptr<DataSplitImpl> split_;
};

class SingleSourceBatchReader : public BatchReader {
 public:
    Result<ReadBatch> NextBatch() override {
        arrow::Int32Builder builder;
        PAIMON_RETURN_NOT_OK_FROM_ARROW(builder.AppendValues({1, 2, 3}));
        std::shared_ptr<arrow::Array> values;
        PAIMON_RETURN_NOT_OK_FROM_ARROW(builder.Finish(&values));
        PAIMON_ASSIGN_OR_RAISE_FROM_ARROW(auto rows,
            arrow::StructArray::Make({values}, {arrow::field("id", arrow::int32())}));
        ReadBatch batch{std::make_unique<ArrowArray>(), std::make_unique<ArrowSchema>()};
        PAIMON_RETURN_NOT_OK_FROM_ARROW(arrow::ExportArray(*rows, batch.first.get(), batch.second.get()));
        return batch;
    }
    std::shared_ptr<Metrics> GetReaderMetrics() const override { return nullptr; }
    void Close() override {}
};

template <typename CData>
struct CountedArrowRelease {
    ~CountedArrowRelease() {
        if (exported.release) exported.release(&exported);
    }

    void Track(CData* data) {
        exported = *data;
        data->private_data = this;
        data->release = [](CData* data) {
            auto& tracked = *static_cast<CountedArrowRelease*>(data->private_data);
            ++tracked.calls;
            tracked.exported.release(&tracked.exported);
            data->release = nullptr;
        };
    }

    CData exported{};
    int calls = 0;
};

template <typename RowFn>
void CollectObFileUrlRows(BatchReader* reader, bool with_url, RowFn&& on_row) {
    for (;;) {
        ASSERT_OK_AND_ASSIGN(auto batch, reader->NextBatch());
        if (BatchReader::IsEofBatch(batch)) break;
        auto imported = arrow::ImportArray(batch.first.get(), batch.second.get());
        ASSERT_TRUE(imported.ok()) << imported.status().ToString();
        auto rows = std::dynamic_pointer_cast<arrow::StructArray>(std::move(imported).ValueUnsafe());
        ASSERT_TRUE(rows);
        auto urls = rows->GetFieldByName(kObFileUrlField);
        if (!with_url) {
            ASSERT_FALSE(urls);
            for (int64_t i = 0; i < rows->length(); ++i) on_row(*rows, i, std::string_view{});
            continue;
        }
        auto dict = std::dynamic_pointer_cast<arrow::DictionaryArray>(urls);
        ASSERT_TRUE(dict);
        auto ids = std::dynamic_pointer_cast<arrow::Int32Array>(dict->indices());
        auto paths = std::dynamic_pointer_cast<arrow::StringArray>(dict->dictionary());
        ASSERT_TRUE(ids && paths);
        for (int64_t i = 0; i < rows->length(); ++i) {
            ASSERT_FALSE(ids->IsNull(i));
            int32_t id = ids->Value(i);
            ASSERT_GE(id, 0);
            ASSERT_LT(id, paths->length());
            on_row(*rows, i, paths->GetView(id));
        }
    }
    reader->Close();
}

void ExpectUrlSuffix(std::string_view actual, const std::string& suffix) {
    ASSERT_GE(actual.size(), suffix.size());
    EXPECT_EQ(actual.substr(actual.size() - suffix.size()), suffix);
}

TEST(ObFileUrlPoolTest, AccountsAndReleasesSourceBuffersAfterReaderClose) {
    std::shared_ptr<MemoryPool> pool = GetMemoryPool();
    EXPECT_EQ(pool->CurrentUsage(), 0);
    auto reader = std::make_unique<ObFileUrlReader>(
        std::make_unique<SingleSourceBatchReader>(), std::vector<std::string>{"file:///first"},
        false, pool);
    ASSERT_OK_AND_ASSIGN(auto batch, reader->NextBatch());
    ASSERT_GT(pool->CurrentUsage(), 0);
    auto imported = arrow::ImportArray(batch.first.get(), batch.second.get());
    ASSERT_TRUE(imported.ok());
    auto rows = std::move(imported).ValueUnsafe();
    reader->Close();
    reader.reset();
    EXPECT_GT(pool->CurrentUsage(), 0);
    rows.reset();
    EXPECT_EQ(pool->CurrentUsage(), 0);

    // The merge producer's value context can outlive its file reader.
    auto adapter = std::shared_ptr<arrow::MemoryPool>(GetArrowPool(pool));
    auto source = arrow::MakeArrayFromScalar(arrow::Int32Scalar(7), 4, adapter.get());
    ASSERT_TRUE(source.ok());
    auto held = ObHoldSourcePool(std::move(source).ValueUnsafe(), adapter);
    adapter.reset();
    EXPECT_GT(pool->CurrentUsage(), 0);
    EXPECT_EQ(std::static_pointer_cast<arrow::Int32Array>(held)->Value(3), 7);
    held.reset();
    EXPECT_EQ(pool->CurrentUsage(), 0);
}

TEST(ObFileUrlPoolTest, ReleasesInputOnDictionaryAllocationFailure) {
    struct TrackedBatchReader : SingleSourceBatchReader {
        Result<ReadBatch> NextBatch() override {
            PAIMON_ASSIGN_OR_RAISE(auto batch, SingleSourceBatchReader::NextBatch());
            array.Track(batch.first.get());
            schema.Track(batch.second.get());
            return batch;
        }
        CountedArrowRelease<ArrowArray> array;
        CountedArrowRelease<ArrowSchema> schema;
    };
    int allocation_attempts = 0;
    ObExtTableHostApi host{};
    host.ctx = &allocation_attempts;
    host.mem.mem_alloc = [](void* ctx, int64_t, int64_t) -> void* {
        ++*static_cast<int*>(ctx);
        return nullptr;
    };
    auto source = std::make_unique<TrackedBatchReader>();
    const auto* tracked = source.get();
    ObFileUrlReader reader(std::move(source), {"file:///first"}, false,
                           ob_ext_paimon::make_memory_pool(&host));
    auto result = reader.NextBatch();
    EXPECT_EQ(result.status().code(), StatusCode::OutOfMemory) << result.status().ToString();
    EXPECT_GT(allocation_attempts, 0);
    EXPECT_EQ(tracked->array.calls, 1);
    EXPECT_EQ(tracked->schema.calls, 1);
}

TEST_F(ObFileUrlReadTest, TestObUrlOnlyProjection) {
    const auto* api = ob_ext_table_plugin_get_api(OB_EXT_TABLE_PLUGIN_ABI_VERSION);
    ASSERT_NE(api, nullptr);
    ObExtTableHostApi host{};
    auto pool = GetDefaultPool();
    host.ctx = pool.get();
    host.mem.mem_alloc = [](void* ctx, int64_t size, int64_t alignment) {
        return static_cast<MemoryPool*>(ctx)->Malloc(size, alignment);
    };
    host.mem.mem_realloc = [](void* ctx, void* ptr, int64_t old_size, int64_t size,
                              int64_t alignment) {
        return static_cast<MemoryPool*>(ctx)->Realloc(ptr, old_size, size, alignment);
    };
    host.mem.mem_free = [](void* ctx, void* ptr, int64_t size) {
        static_cast<MemoryPool*>(ctx)->Free(ptr, size);
    };
    host.io.file_open = [](void*, const char* path) -> void* { return std::fopen(path, "rb"); };
    host.io.file_close = [](void*, void* file) { std::fclose(static_cast<std::FILE*>(file)); };
    host.io.file_read = [](void*, void* file, char* buf, int64_t size) -> int64_t {
        return std::fread(buf, 1, size, static_cast<std::FILE*>(file));
    };
    host.io.file_read_at = [](void*, void* file, char* buf, int64_t size, int64_t offset) -> int64_t {
        return pread(fileno(static_cast<std::FILE*>(file)), buf, size, offset);
    };
    host.io.file_length = [](void*, void* file) -> int64_t {
        struct stat info{};
        return fstat(fileno(static_cast<std::FILE*>(file)), &info) == 0 ? info.st_size : -1;
    };

    const std::string append_path = GetDataDir() + "/parquet/append_09.db/append_09";
    const char* pinned = R"({"catalog_context":{"schema_id":0}})";
    const char* projection = R"({"field_ids":[],"include_file_url":true})";
    auto check_reader = [&](const std::string& path, const char* options, int expected) {
        ObExtTableReaderWorkerStateRef worker = nullptr;
        ObExtTableReaderScanStateRef scan = nullptr;
        ObExtTableReaderTaskStateRef task = nullptr;
        ASSERT_EQ(api->reader_create(&host, path.c_str(), options, projection, &worker, &scan,
                                     &task), OB_EXT_SUCCESS);
        ScopeGuard close([&] { api->reader_close(worker, scan, task); });
        ASSERT_EQ(api->reader_open_scan(worker, scan, nullptr), expected);
        if (expected != OB_EXT_SUCCESS) return;

        const auto& file = split_->DataFiles().front();
        DataSplitImpl::Builder builder(split_->Partition(), split_->Bucket(), split_->BucketPath(),
                                       {file});
        ASSERT_OK_AND_ASSIGN(auto raw_split,
                             builder.WithSnapshot(3).IsStreaming(false).RawConvertible(true).Build());
        ASSERT_OK_AND_ASSIGN(auto bytes, Split::Serialize(raw_split, pool));
        const std::string task_json = R"({"plugin_split":")" + arrow::util::base64_encode(bytes) + "\"}";
        ASSERT_EQ(api->reader_open_task(worker, scan, task, task_json.data(), task_json.size(), 0, 0),
                  OB_EXT_SUCCESS);

        ArrowArray array{};
        ArrowSchema schema{};
        ASSERT_EQ(api->reader_next_batch(worker, task, &array, &schema), OB_EXT_SUCCESS);
        auto imported = arrow::ImportArray(&array, &schema);
        ASSERT_TRUE(imported.ok()) << imported.status().ToString();
        auto rows = std::dynamic_pointer_cast<arrow::StructArray>(std::move(imported).ValueUnsafe());
        ASSERT_TRUE(rows);
        ASSERT_EQ(rows->num_fields(), 3);  // Row kind, first primary key, file URL.
        ASSERT_TRUE(rows->GetFieldByName("k0"));
        auto urls = std::dynamic_pointer_cast<arrow::DictionaryArray>(
            rows->GetFieldByName(OB_EXT_FILE_URL_FIELD));
        ASSERT_TRUE(urls);
        auto paths = std::dynamic_pointer_cast<arrow::StringArray>(urls->dictionary());
        ASSERT_TRUE(paths);
        ASSERT_EQ(paths->length(), 1);
        const auto file_path = std::filesystem::path(split_->BucketPath()) / file->file_name;
        EXPECT_EQ(paths->GetView(0), file_path.lexically_normal().string());
    };
    check_reader(path_, nullptr, OB_EXT_ERR_UNEXPECTED);
    check_reader(append_path, pinned, OB_EXT_NOT_SUPPORTED);
    check_reader(path_, pinned, OB_EXT_SUCCESS);
}

// Both keys occur in both files. The sequence fields select opposite files for the two keys.
TEST_F(ObFileUrlReadTest, TestObExactWinningFileUrl) {
    const std::string file0 = "data-c80ccf0f-6387-4cbc-8889-ade8cef54c43-0.parquet";
    const std::string file1 = "data-c80ccf0f-6387-4cbc-8889-ade8cef54c43-1.parquet";
    using Row = std::tuple<int, double, std::string>;  // k1, v0, winning file.
    for (bool first_row : {false, true}) {
        ReadContextBuilder builder(path_);
        builder.SetTableSchema(schema_);
        builder.SetReadFieldNames({"k0", "k1", "v0"});
        builder.SetOptions({{Options::MERGE_ENGINE, first_row ? "first-row" : "deduplicate"},
                            {Options::READ_BATCH_SIZE, "2"}, {kObFileUrlOption, "true"}});
        builder.SetPredicate(PredicateBuilder::Equal(0, "k0", FieldType::INT, Literal(0)));
        builder.EnablePredicateFilter(true);
        // Exercise both source-ID projection implementations once.
        builder.EnableMultiThreadRowToBatch(first_row);
        builder.SetRowToBatchThreadNumber(2);
        ASSERT_OK_AND_ASSIGN(auto ctx, builder.Finish());
        ASSERT_OK_AND_ASSIGN(auto read, TableRead::Create(std::move(ctx)));
        ASSERT_OK_AND_ASSIGN(auto reader, read->CreateReader(split_));
        std::vector<Row> actual;
        CollectObFileUrlRows(reader.get(), true, [&](const arrow::StructArray& rows, int64_t i,
                                                     std::string_view url) {
            auto key = std::dynamic_pointer_cast<arrow::Int32Array>(rows.GetFieldByName("k1"));
            auto value = std::dynamic_pointer_cast<arrow::DoubleArray>(rows.GetFieldByName("v0"));
            ASSERT_TRUE(key && value);
            actual.emplace_back(key->Value(i), value->Value(i),
                                std::filesystem::path(url).filename().string());
        });
        std::sort(actual.begin(), actual.end());
        const std::vector<Row> expected = first_row
            ? std::vector<Row>{{0, 10.0, file0}, {1, 111.1, file1}}
            : std::vector<Row>{{0, 110.0, file1}, {1, 11.1, file0}};
        EXPECT_EQ(actual, expected);
    }
}

TEST_F(ObFileUrlReadTest, TestObRawFileUrl) {
    // Files 0 and 2 have disjoint key ranges and can be read without merging.
    const std::string file0 = "data-c80ccf0f-6387-4cbc-8889-ade8cef54c43-0.parquet";
    const std::string file2 = "data-c80ccf0f-6387-4cbc-8889-ade8cef54c43-2.parquet";
    std::vector<std::shared_ptr<DataFileMeta>> files;
    for (const auto& file : split_->DataFiles()) {
        if (file->file_name == file0 || file->file_name == file2) files.push_back(file);
    }
    ASSERT_EQ(files.size(), 2);
    DataSplitImpl::Builder raw(split_->Partition(), split_->Bucket(), split_->BucketPath(),
                               std::move(files));
    ASSERT_OK_AND_ASSIGN(auto split, raw.WithSnapshot(3).RawConvertible(true).Build());
    for (bool with_url : {false, true}) {
        ReadContextBuilder builder(path_);
        builder.SetTableSchema(schema_);
        builder.SetReadFieldNames({"k1", "v0"});
        if (with_url) builder.AddOption(kObFileUrlOption, "true");
        builder.SetPredicate(PredicateBuilder::GreaterThan(1, "v0", FieldType::DOUBLE, Literal(11.0)));
        builder.EnablePredicateFilter(true);
        ASSERT_OK_AND_ASSIGN(auto ctx, builder.Finish());
        ASSERT_OK_AND_ASSIGN(auto read, TableRead::Create(std::move(ctx)));
        ASSERT_OK_AND_ASSIGN(auto reader, read->CreateReader(split));
        std::vector<double> values;
        CollectObFileUrlRows(reader.get(), with_url, [&](const arrow::StructArray& rows, int64_t i,
                                                         std::string_view url) {
            auto col = std::dynamic_pointer_cast<arrow::DoubleArray>(rows.GetFieldByName("v0"));
            ASSERT_TRUE(col);
            const double value = col->Value(i);
            values.push_back(value);
            if (with_url) ExpectUrlSuffix(url, value == 140.4 ? file2 : file0);
        });
        std::sort(values.begin(), values.end());
        EXPECT_EQ(values, (std::vector<double>{11.1, 12.2, 13.3, 140.4}));
    }
}

// The snapshot contains physical rows hidden by deletion vectors as well as
// multiple files. Validate visibility and sources for independently identifiable rows.
TEST(ObFileUrlDeletionVectorTest, PreservesVisibleRowSources) {
    const std::string path = paimon::test::GetDataDir() +
        "/orc/pk_table_scan_and_read_dv.db/pk_table_scan_and_read_dv";
    ScanContextBuilder scan_builder(path);
    scan_builder.AddOption(Options::SCAN_SNAPSHOT_ID, "6");
    ASSERT_OK_AND_ASSIGN(auto scan_context, scan_builder.Finish());
    ASSERT_OK_AND_ASSIGN(auto scan, TableScan::Create(std::move(scan_context)));
    ASSERT_OK_AND_ASSIGN(auto plan, scan->CreatePlan());
    const std::map<std::string, std::string> identifiable = {
        {"Alice", "data-fa75c075-d54d-4062-aab9-23c76fe00f96-1.orc"},
        {"Alex", "data-664dc3ad-9ea5-4ea6-9a2e-c5f0b11495af-0.orc"},
        {"Lucy", "data-9a16fb8b-19bb-46ac-a98f-e1621447ec32-0.orc"},
        {"Paul", "data-9a16fb8b-19bb-46ac-a98f-e1621447ec32-0.orc"}};
    const std::vector<std::string> expected = {
        "Alex", "Alice", "Bob", "David", "Emily", "Lucy", "Paul",
        "Two roads diverged in a wood, and I took the one less traveled by, And that has made all the difference."};
    ReadContextBuilder builder(path);
    builder.SetReadFieldNames({"f0", "f3"});
    builder.AddOption(kObFileUrlOption, "true");
    ASSERT_OK_AND_ASSIGN(auto ctx, builder.Finish());
    ASSERT_OK_AND_ASSIGN(auto read, TableRead::Create(std::move(ctx)));
    ASSERT_OK_AND_ASSIGN(auto reader, read->CreateReader(plan->Splits()));
    std::vector<std::string> names;
    CollectObFileUrlRows(reader.get(), true, [&](const arrow::StructArray& rows, int64_t i,
                                                 std::string_view url) {
        auto col = std::dynamic_pointer_cast<arrow::StringArray>(rows.GetFieldByName("f0"));
        ASSERT_TRUE(col);
        names.push_back(col->GetString(i));
        auto it = identifiable.find(names.back());
        if (it != identifiable.end()) ExpectUrlSuffix(url, it->second);
    });
    std::sort(names.begin(), names.end());
    EXPECT_EQ(names, expected);
}

TEST_F(ObFileUrlReadTest, TestObFileUrlRejectsUnsupportedModes) {
    ReadContextBuilder builder(path_);
    builder.SetTableSchema(schema_);
    builder.SetOptions({{Options::MERGE_ENGINE, "partial-update"}, {kObFileUrlOption, "true"}});
    ASSERT_OK_AND_ASSIGN(auto ctx, builder.Finish());
    EXPECT_EQ(TableRead::Create(std::move(ctx)).status().code(), StatusCode::NotImplemented);

    ReadContextBuilder pk(path_);
    pk.SetTableSchema(schema_);
    pk.AddOption(kObFileUrlOption, "true");
    ASSERT_OK_AND_ASSIGN(auto pk_ctx, pk.Finish());
    ASSERT_OK_AND_ASSIGN(auto read, TableRead::Create(std::move(pk_ctx)));
    DataSplitImpl::Builder streaming(split_->Partition(), split_->Bucket(), split_->BucketPath(),
                                     {split_->DataFiles().front()});
    ASSERT_OK_AND_ASSIGN(auto split, streaming.WithSnapshot(3).IsStreaming(true).Build());
    EXPECT_EQ(read->CreateReader(split).status().code(), StatusCode::NotImplemented);

    ReadContextBuilder append(GetDataDir() + "/orc/append_09.db/append_09");
    append.AddOption(kObFileUrlOption, "true");
    ASSERT_OK_AND_ASSIGN(auto append_ctx, append.Finish());
    ASSERT_OK_AND_ASSIGN(auto append_read, TableRead::Create(std::move(append_ctx)));
    EXPECT_EQ(append_read->CreateReader(split).status().code(), StatusCode::NotImplemented);
}

}  // namespace paimon::test
