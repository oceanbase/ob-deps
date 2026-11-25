/*
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>
#include <unordered_map>

#include "arrow/api.h"
#include "arrow/c/abi.h"
#include "arrow/c/bridge.h"
#include "ob_external_table_protocol.h"
#include "paimon/common/utils/arrow/mem_utils.h"
#include "paimon/common/utils/arrow/status_utils.h"
#include "paimon/reader/batch_reader.h"
#include "paimon/status.h"

namespace paimon {
// Private OB reader protocol. This is never a physical field or a merge key.
constexpr const char* kObFileUrlOption = "ob.internal.file-url";
static const char* const kObFileUrlField = OB_EXT_FILE_URL_FIELD;
inline bool ObFileUrlRequested(const std::map<std::string, std::string>& options) {
    auto it = options.find(kObFileUrlOption);
    return it != options.end() && it->second == "true";
}

// Arrow buffers free through a raw MemoryPool pointer. Keep the adapter alive
// with every source buffer, including buffers retained by an async value_ctx_
// or an exported batch after its reader has closed.
inline std::shared_ptr<arrow::Array> ObHoldSourcePool(
    const std::shared_ptr<arrow::Array>& array,
    const std::shared_ptr<arrow::MemoryPool>& pool) {
    auto data = array->data()->Copy();
    for (auto& buffer : data->buffers) {
        if (buffer) {
            auto owner = std::make_shared<std::pair<std::shared_ptr<arrow::MemoryPool>,
                                                    std::shared_ptr<arrow::Buffer>>>(pool, buffer);
            buffer = std::shared_ptr<arrow::Buffer>(owner, buffer.get());
        }
    }
    return arrow::MakeArray(std::move(data));
}

struct ObFileUrlSources {
    std::vector<std::string> paths;
    std::unordered_map<std::string, int32_t> ids;
};

// With a constant source this wraps a raw file reader. With source IDs it wraps
// a merge projection. The dictionary owns each path once per reader.
class ObFileUrlReader : public BatchReader {
 public:
    ObFileUrlReader(std::unique_ptr<BatchReader>&& reader,
                    std::vector<std::string> paths, bool has_ids,
                    const std::shared_ptr<MemoryPool>& pool)
        : reader_(std::move(reader)), paths_(std::move(paths)), has_ids_(has_ids),
          arrow_pool_(GetArrowPool(pool)) {}

    Result<ReadBatch> NextBatch() override {
        PAIMON_ASSIGN_OR_RAISE(ReadBatch batch, reader_->NextBatch());
        return Transform(std::move(batch));
    }
    Result<ReadBatchWithBitmap> NextBatchWithBitmap() override {
        PAIMON_ASSIGN_OR_RAISE(ReadBatchWithBitmap batch, reader_->NextBatchWithBitmap());
        PAIMON_ASSIGN_OR_RAISE(batch.first, Transform(std::move(batch.first)));
        return std::move(batch);
    }
    std::shared_ptr<Metrics> GetReaderMetrics() const override { return reader_->GetReaderMetrics(); }
    void Close() override { reader_->Close(); }

 private:
    Result<ReadBatch> Transform(ReadBatch&& batch) {
        if (IsEofBatch(batch)) return std::move(batch);
        PAIMON_ASSIGN_OR_RAISE_FROM_ARROW(std::shared_ptr<arrow::Array> array,
                                          arrow::ImportArray(batch.first.get(), batch.second.get()));
        auto input = std::dynamic_pointer_cast<arrow::StructArray>(array);
        if (!input || input->null_count() != 0) return Status::Invalid("invalid source batch");
        if (!dictionary_) {
            arrow::StringBuilder builder(arrow_pool_.get());
            for (const auto& path : paths_) {
                if (path.empty()) return Status::Invalid("empty source file path");
                // Match the native descriptor's local-file URI spelling.
                std::string url = path;
                if (url.compare(0, 6, "file:/") == 0 && url.compare(0, 7, "file://") != 0)
                    url.insert(5, "//");
                PAIMON_RETURN_NOT_OK_FROM_ARROW(builder.Append(url));
            }
            PAIMON_RETURN_NOT_OK_FROM_ARROW(builder.Finish(&dictionary_));
            dictionary_ = ObHoldSourcePool(dictionary_, arrow_pool_);
        }
        auto fields = input->struct_type()->fields();
        auto columns = input->fields();
        std::shared_ptr<arrow::Array> ids;
        if (has_ids_) {
            if (fields.empty() || fields.back()->name() != kObFileUrlField ||
                fields.back()->type()->id() != arrow::Type::INT32) {
                return Status::Invalid("source ID missing from merge projection");
            }
            ids = columns.back();
            fields.pop_back();
            columns.pop_back();
        } else {
            arrow::Int32Scalar zero(0);
            PAIMON_ASSIGN_OR_RAISE_FROM_ARROW(ids, arrow::MakeArrayFromScalar(zero, input->length(), arrow_pool_.get()));
            ids = ObHoldSourcePool(ids, arrow_pool_);
        }
        PAIMON_ASSIGN_OR_RAISE_FROM_ARROW(std::shared_ptr<arrow::Array> source,
            arrow::DictionaryArray::FromArrays(arrow::dictionary(arrow::int32(), arrow::utf8()),
                                               ids, dictionary_));
        fields.push_back(arrow::field(kObFileUrlField, source->type(), false));
        columns.push_back(source);
        PAIMON_ASSIGN_OR_RAISE_FROM_ARROW(std::shared_ptr<arrow::StructArray> output,
                                          arrow::StructArray::Make(columns, fields));
        PAIMON_RETURN_NOT_OK_FROM_ARROW(arrow::ExportArray(*output, batch.first.get(), batch.second.get()));
        return std::move(batch);
    }
    std::unique_ptr<BatchReader> reader_;
    std::vector<std::string> paths_;
    bool has_ids_;
    std::shared_ptr<arrow::MemoryPool> arrow_pool_;
    std::shared_ptr<arrow::Array> dictionary_;
};
}  // namespace paimon
