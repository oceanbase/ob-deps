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

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <locale>
#include <optional>
#include <set>
#include <sstream>
#include <utility>
#include <vector>

#include "arrow/type.h"
#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"

#include "ob_ext_plugin_host.h"
#include "paimon/common/utils/data_converter_utils.h"
#include "paimon/common/utils/string_utils.h"
#include "paimon/core/schema/table_schema.h"
#include "paimon/core/table/source/data_split_impl.h"
#include "paimon/core/table/source/fallback_data_split.h"
#include "paimon/defs.h"
#include "paimon/global_index/indexed_split.h"
#include "paimon/ob_external_table_plugin.h"
#include "paimon/table/source/data_split.h"
#include "paimon/table/source/plan.h"
#include "paimon/table/source/split.h"

namespace ob_ext_paimon
{
namespace
{

struct ObFileScanEntry
{
  std::string file_path;
  int64_t byte_size = 0;
  // Exact manifest row count for this physical file. A plugin split may contain
  // multiple files, so this preserves cardinality when OB lowers the split into
  // file-level optimizer tasks. -1 means not populated or validated.
  int64_t row_count_ = -1;
  int64_t cache_version = 0;
  std::optional<paimon::DeletionFile> deletion_file;
};

struct PartitionValue
{
  int32_t field_id = -1;
  std::optional<std::string> value;
};

struct ObFileScanDescriptor
{
  std::string file_format;
  std::vector<ObFileScanEntry> files;
  bool has_dv = false;
};

const char kBase64Alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string Base64Encode(const char *data, int32_t len)
{
  std::string output;
  if (data == nullptr || len <= 0) {
    return output;
  }
  output.reserve(((static_cast<size_t>(len) + 2) / 3) * 4);
  const unsigned char *bytes = reinterpret_cast<const unsigned char *>(data);
  for (int32_t i = 0; i < len; i += 3) {
    const uint32_t b0 = bytes[i];
    const uint32_t b1 = i + 1 < len ? bytes[i + 1] : 0;
    const uint32_t b2 = i + 2 < len ? bytes[i + 2] : 0;
    const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
    output.push_back(kBase64Alphabet[(triple >> 18) & 0x3f]);
    output.push_back(kBase64Alphabet[(triple >> 12) & 0x3f]);
    output.push_back(i + 1 < len ? kBase64Alphabet[(triple >> 6) & 0x3f] : '=');
    output.push_back(i + 2 < len ? kBase64Alphabet[triple & 0x3f] : '=');
  }
  return output;
}

bool IsOptionDisabled(const std::map<std::string, std::string> &options, const char *key)
{
  const auto iter = options.find(key);
  if (iter == options.end()) {
    return true;
  }
  const auto parsed = paimon::StringUtils::StringToValue<bool>(iter->second);
  return parsed.has_value() && !parsed.value();
}

bool HasDeletionFiles(const std::vector<std::optional<paimon::DeletionFile>> &deletion_files)
{
  return std::any_of(
      deletion_files.begin(), deletion_files.end(),
      [](const std::optional<paimon::DeletionFile> &file) { return file.has_value(); });
}

bool DetectObFileFormat(const std::string &file_path, std::string &file_format)
{
  if (paimon::StringUtils::EndsWith(file_path, ".parquet")) {
    file_format = "parquet";
    return true;
  }
  if (paimon::StringUtils::EndsWith(file_path, ".orc")) {
    file_format = "orc";
    return true;
  }
  return false;
}

int BuildTaskPartitionValues(
    const std::shared_ptr<paimon::Split> &split,
    const paimon::TableSchema &schema,
    std::vector<PartitionValue> &values)
{
  int ret = OB_EXT_SUCCESS;
  values.clear();
  const auto &keys = schema.PartitionKeys();
  if (!keys.empty()) {
    std::shared_ptr<paimon::DataSplit> data_split =
        std::dynamic_pointer_cast<paimon::DataSplit>(split);
    const auto indexed_split = std::dynamic_pointer_cast<paimon::IndexedSplit>(split);
    if (data_split == nullptr && indexed_split != nullptr) {
      data_split = indexed_split->GetDataSplit();
    }
    auto fallback = std::dynamic_pointer_cast<paimon::FallbackDataSplit>(data_split);
    while (fallback != nullptr) {
      data_split = fallback->GetSplit();
      fallback = std::dynamic_pointer_cast<paimon::FallbackDataSplit>(data_split);
    }
    const auto concrete = std::dynamic_pointer_cast<paimon::DataSplitImpl>(data_split);
    if (concrete == nullptr || concrete->GetFileList().empty()
        || concrete->Partition().GetFieldCount() != static_cast<int32_t>(keys.size())) {
      ret = OB_EXT_INVALID_DATA;
    } else {
      // The split's partition row is authoritative. Directory names can be
      // ambiguous or absent entirely for external files.
      const auto &partition = concrete->Partition();
      values.reserve(keys.size());
      for (size_t i = 0; ret == OB_EXT_SUCCESS && i < keys.size(); ++i) {
        const auto field = schema.GetField(keys[i]);
        if (!field.ok()) {
          ret = OB_EXT_INVALID_DATA;
        } else {
          const auto type = field.value().Type()->id();
          // This per-field converter does not replace NULL or whitespace with
          // the default directory name. Dates use SQL text in both naming modes.
          auto converter = paimon::DataConverterUtils::CreateBinaryRowFieldToStringConverter(
              type, /*legacy_partition_name_enabled=*/false);
          if (!converter.ok()) {
            ret = OB_EXT_NOT_SUPPORTED;
          } else {
            PartitionValue value;
            value.field_id = field.value().Id();
            if (!partition.IsNullAt(static_cast<int32_t>(i))) {
              auto converted = converter.value()(partition, static_cast<int32_t>(i));
              if (!converted.ok()) {
                ret = OB_EXT_INVALID_DATA;
              } else {
                // OB maps BOOL to TINYINT; its string-to-integer cast does
                // not accept Paimon's "true" and "false" spellings.
                auto text = type == arrow::Type::BOOL
                    ? (partition.GetBoolean(static_cast<int32_t>(i)) ? std::string("1") : std::string("0"))
                    : std::move(converted).value();
                // Preserve the existing supported DATE range, 0001..9999.
                if (type == arrow::Type::DATE32
                    && (text.size() != 10 || text.substr(0, 4) == "0000")) {
                  ret = OB_EXT_INVALID_DATA;
                } else {
                  value.value = std::move(text);
                }
              }
            }
            if (ret == OB_EXT_SUCCESS) {
              values.emplace_back(std::move(value));
            }
          }
        }
      }
    }
  }
  if (ret != OB_EXT_SUCCESS) {
    values.clear();
  }
  return ret;
}

void AppendPartitionValuesJson(
    const std::vector<PartitionValue> &values,
    rapidjson::Value &task,
    rapidjson::Document::AllocatorType &allocator)
{
  rapidjson::Value partition_values(rapidjson::kArrayType);
  for (const auto &partition : values) {
    rapidjson::Value entry(rapidjson::kObjectType);
    entry.AddMember(rapidjson::StringRef(OB_EXT_K_FIELD_ID), partition.field_id, allocator);
    rapidjson::Value value(rapidjson::kNullType);
    if (partition.value.has_value()) {
      value.SetString(
          partition.value->c_str(),
          static_cast<rapidjson::SizeType>(partition.value->size()),
          allocator);
    }
    entry.AddMember(rapidjson::StringRef(OB_EXT_K_VALUE), value, allocator);
    partition_values.PushBack(entry, allocator);
  }
  task.AddMember(rapidjson::StringRef(OB_EXT_K_PARTITION_VALUES), partition_values, allocator);
}

std::string NormalizeFileUri(std::string path)
{
  if (path.compare(0, 6, "file:/") == 0 && path.compare(0, 7, "file://") != 0) {
    path.insert(5, "//");
  }
  return path;
}

bool BuildObFileScanDescriptor(
    const std::shared_ptr<paimon::Split> &split,
    const paimon::TableSchema &schema,
    ObFileScanDescriptor &descriptor,
    const char *&fallback_reason)
{
  fallback_reason = nullptr;
  if (std::dynamic_pointer_cast<paimon::IndexedSplit>(split) != nullptr) {
    fallback_reason = "indexed_split";
    return false;
  }

  const auto data_split = std::dynamic_pointer_cast<paimon::DataSplit>(split);
  if (data_split == nullptr) {
    fallback_reason = "not_data_split";
    return false;
  }
  // The public DataSplit API has no streaming flag. Only the pinned SDK's own
  // DataSplitImpl qualifies; fallback-branch wrappers and unknown splits stay SDK.
  const auto impl = std::dynamic_pointer_cast<paimon::DataSplitImpl>(data_split);
  if (impl == nullptr || impl->IsStreaming()) {
    fallback_reason = impl == nullptr ? "unknown_split_semantics" : "streaming_split";
    return false;
  }
  // For a non-streaming split, trust the SDK merge decision for all merge engines.
  // Native format, schema and delete-row compatibility still need validation below.
  if (!data_split->RawConvertible()) {
    fallback_reason = "not_raw_convertible";
    return false;
  }
  const auto file_list = data_split->GetFileList();
  if (file_list.empty()) {
    fallback_reason = "empty_file_list";
    return false;
  }
  if (!impl->BeforeFiles().empty()) {
    fallback_reason = "before_files";
    return false;
  }
  if (HasDeletionFiles(impl->BeforeDeletionFiles())) {
    fallback_reason = "deletion_files";
    return false;
  }

  const auto &deletions = impl->DeletionFiles();
  if (!deletions.empty() && deletions.size() != file_list.size()) {
    fallback_reason = "invalid_deletion_file_count";
    return false;
  }
  descriptor.files.reserve(file_list.size());
  for (size_t i = 0; i < file_list.size(); ++i) {
    const auto &file_meta = file_list[i];
    if (file_meta.file_path.empty() || file_meta.file_size < 0 || file_meta.row_count < 0 ||
        (file_meta.file_size == 0 && file_meta.row_count > 0)) {
      fallback_reason = "invalid_file_metadata";
      return false;
    }
    if (file_meta.schema_id != schema.Id()) {
      fallback_reason = "file_schema_mismatch";
      return false;
    }
    if (!schema.PrimaryKeys().empty() && !file_meta.delete_row_count.has_value()) {
      fallback_reason = "unknown_delete_count";
      return false;
    }
    // OB file scan does not support delete rows.
    if (file_meta.delete_row_count.has_value() && file_meta.delete_row_count.value() != 0) {
      fallback_reason = "delete_rows";
      return false;
    }

    std::string file_format;
    if (!DetectObFileFormat(file_meta.file_path, file_format)) {
      fallback_reason = "unknown_file_format";
      return false;
    }
    if (descriptor.file_format.empty()) {
      descriptor.file_format = std::move(file_format);
    } else if (descriptor.file_format != file_format) {
      fallback_reason = "mixed_file_format";
      return false;
    }
    // Paimon data files are immutable. Their creation timestamp is persisted
    // in the manifest and survives snapshots retaining the same file. Use it
    // as an opaque cache token, without converting it to an OSS mtime or the
    // current plan's snapshot id. Missing/non-positive timestamps retain OB's
    // storage-stat path. File paths distinguish files created in the same ms.
    const int64_t creation_time = file_meta.creation_time.GetMillisecond();
    auto dv = deletions.empty() ? std::nullopt : deletions[i];
    if (dv) {
      if (descriptor.file_format != "parquet" && descriptor.file_format != "orc") {
        fallback_reason = "unsupported_deletion_vector";
        return false;
      }
      if (dv->path.empty() || dv->offset < 0 || dv->length <= 4 || dv->length > INT32_MAX
          || dv->offset > INT64_MAX - dv->length - 8
          || (dv->cardinality
              && (*dv->cardinality < 0 || *dv->cardinality > file_meta.row_count))) {
        fallback_reason = "invalid_deletion_vector";
        return false;
      }
      dv->path = NormalizeFileUri(dv->path);
      descriptor.has_dv = true;
    }
    descriptor.files.push_back({NormalizeFileUri(file_meta.file_path), file_meta.file_size,
                                file_meta.row_count, creation_time > 0 ? creation_time : 0,
                                std::move(dv)});
  }
  return true;
}

int AppendTaskPartitionValues(
    const std::shared_ptr<paimon::Split> &split,
    const paimon::TableSchema &schema,
    rapidjson::Value &task,
    rapidjson::Document::AllocatorType &allocator)
{
  std::vector<PartitionValue> values;
  const int ret = BuildTaskPartitionValues(split, schema, values);
  if (ret == OB_EXT_SUCCESS) {
    AppendPartitionValuesJson(values, task, allocator);
  }
  return ret;
}

struct NativeScanPolicy
{
  const char *reason = nullptr;
  bool allow_dv = false;
  bool allow_exact_row_count = false;
};

NativeScanPolicy GetNativeScanPolicy(const paimon::TableSchema &schema,
                                     const std::map<std::string, std::string> &option_overrides,
                                     bool force_sdk, bool block_sample)
{
  NativeScanPolicy policy;
  auto effective_options = schema.Options();
  for (const auto &[key, value] : option_overrides) {
    effective_options[key] = value;
  }
  const bool dv_enabled =
      !IsOptionDisabled(effective_options, paimon::Options::DELETION_VECTORS_ENABLED);
  const bool bitmap64_disabled =
      IsOptionDisabled(effective_options, paimon::Options::DELETION_VECTOR_BITMAP64);
  // Paimon C++ SDK does not support bitmap64 deletion vectors yet; fall back to SDK.
  // Block sampling reads selected pages in a different row coordinate system; keep
  // DV-enabled tables on the baseline SDK path during block sampling.
  policy.allow_dv = !block_sample && bitmap64_disabled;
  policy.allow_exact_row_count =
      !dv_enabled && schema.PrimaryKeys().empty() &&
      IsOptionDisabled(schema.Options(), paimon::Options::DELETION_VECTORS_ENABLED) &&
      IsOptionDisabled(schema.Options(), paimon::Options::DATA_EVOLUTION_ENABLED);
  if (force_sdk) {
    policy.reason = "force_sdk_reader";
  } else if (!IsOptionDisabled(effective_options,
                               paimon::Options::DATA_EVOLUTION_ENABLED)) {
    policy.reason = "data_evolution_table";
  } else if (!policy.allow_dv && dv_enabled) {
    policy.reason =
        !bitmap64_disabled ? "deletion_vectors_bitmap64" : "block_sample_deletion_vectors";
  } else if (!schema.PrimaryKeys().empty()) {
    // Native reads by case-insensitive name, skipping PK physical internal
    // columns. Reject ambiguous names instead of silently selecting another
    // physical field.
    std::set<std::string> names;
    for (const auto &field : schema.Fields()) {
      const std::string name = paimon::StringUtils::ToLowerCase(field.Name());
      if (!names.insert(name).second || name == "_sequence_number" ||
          name == "_value_kind" || name.compare(0, 5, "_key_") == 0) {
        policy.reason = "ambiguous_physical_columns";
        break;
      }
    }
  }
  return policy;
}

void AppendObFileScanDescriptors(
    const std::vector<std::shared_ptr<paimon::Split>> &splits,
    const paimon::TableSchema &schema,
    const std::map<std::string, std::string> &option_overrides,
    rapidjson::Value &tasks,
    rapidjson::Document::AllocatorType &allocator,
    bool force_sdk,
    bool block_sample,
    const ObExtTableHostApi *host)
{
  const auto policy = GetNativeScanPolicy(schema, option_overrides, force_sdk, block_sample);
  for (size_t i = 0; i < splits.size(); ++i) {
    const auto &split = splits[i];
    const auto data_split = std::dynamic_pointer_cast<paimon::DataSplit>(split);
    const char *raw = data_split == nullptr          ? "unknown"
                      : data_split->RawConvertible() ? "raw"
                                                     : "nonraw";
    ObFileScanDescriptor descriptor;
    const char *reason = policy.reason;
    bool native = reason == nullptr
        && BuildObFileScanDescriptor(split, schema, descriptor, reason);
    if (native && descriptor.has_dv && !policy.allow_dv) {
      native = false;
      reason = "unsupported_deletion_vector";
    }
    const bool exact_row_count =
        native && policy.allow_exact_row_count && !descriptor.has_dv && descriptor.file_format == "parquet";
    OBEXT_LOG_TRACE(
        host,
        "plugin split plan: schema_id=%ld "
        "parent_split_id=%ld "
        "raw=%s eligible=%d reason=%s reader=%s exact_row_count=%d child_count=%ld",
        schema.Id(), static_cast<int64_t>(i), raw,
        native, native ? "eligible" : reason,
        native ? descriptor.file_format.c_str() : "sdk",
        exact_row_count ? 1 : 0,
        native ? static_cast<int64_t>(descriptor.files.size()) : 1L);
    // Qualification is atomic for the entire original split, including all
    // files.
    if (!native) {
      continue;
    }
    rapidjson::Value ob_file_scan(rapidjson::kObjectType);
    ob_file_scan.AddMember(
        rapidjson::StringRef(OB_EXT_K_OB_FILE_SCAN_VERSION), descriptor.has_dv ? 2 : 1, allocator);
    ob_file_scan.AddMember(
        rapidjson::StringRef(OB_EXT_K_OB_FILE_SCAN_FORMAT),
        rapidjson::Value(
            descriptor.file_format.c_str(),
            static_cast<rapidjson::SizeType>(descriptor.file_format.size()),
            allocator),
        allocator);
    if (exact_row_count) {
      ob_file_scan.AddMember(
          rapidjson::StringRef(OB_EXT_K_OB_FILE_SCAN_EXACT_ROW_COUNT), true, allocator);
    }

    rapidjson::Value files(rapidjson::kArrayType);
    for (const auto &file : descriptor.files) {
      rapidjson::Value file_value(rapidjson::kObjectType);
      file_value.AddMember(
          rapidjson::StringRef(OB_EXT_K_OB_FILE_SCAN_PATH),
          rapidjson::Value(
              file.file_path.c_str(),
              static_cast<rapidjson::SizeType>(file.file_path.size()),
              allocator),
          allocator);
      file_value.AddMember(
          rapidjson::StringRef(OB_EXT_K_OB_FILE_SCAN_BYTE_SIZE), file.byte_size, allocator);
      file_value.AddMember(
          rapidjson::StringRef(OB_EXT_K_ROW_COUNT), file.row_count_, allocator);
      if (file.cache_version > 0) {
        file_value.AddMember(
            rapidjson::StringRef(OB_EXT_K_OB_FILE_SCAN_CACHE_VERSION), file.cache_version, allocator);
      }
      if (file.deletion_file) {
        const auto &dv = *file.deletion_file;
        rapidjson::Value ref(rapidjson::kObjectType);
        ref.AddMember(
            rapidjson::StringRef(OB_EXT_K_OB_FILE_SCAN_PATH),
            rapidjson::Value(
                dv.path.c_str(),
                static_cast<rapidjson::SizeType>(dv.path.size()),
                allocator),
            allocator);
        ref.AddMember(rapidjson::StringRef(OB_EXT_K_OFFSET), dv.offset, allocator);
        ref.AddMember(rapidjson::StringRef(OB_EXT_K_LENGTH), dv.length, allocator);
        if (dv.cardinality) {
          ref.AddMember(rapidjson::StringRef(OB_EXT_K_CARDINALITY), *dv.cardinality, allocator);
        }
        file_value.AddMember(rapidjson::StringRef(OB_EXT_K_PAIMON_DV), ref, allocator);
      }
      files.PushBack(file_value, allocator);
    }
    ob_file_scan.AddMember(rapidjson::StringRef(OB_EXT_K_FILES), files, allocator);
    tasks[static_cast<rapidjson::SizeType>(i)].AddMember(
        rapidjson::StringRef(OB_EXT_K_OB_FILE_SCAN),
        ob_file_scan,
        allocator);
  }
}

struct ManifestColumn
{
  int64_t nulls = 0;
  bool nulls_known = true;
  bool bounds_known = true;
  bool has_bounds = false;
  long double lower = 0;
  long double upper = 0;
};

using Splits = std::vector<std::shared_ptr<paimon::Split>>;

struct PlanSummary
{
  bool pk = false;
  bool sdk_route = false;
  bool unknown_file_rows = false;
  bool use_manifest_columns = false;
  int64_t exact_rows = 0;
  int64_t unmerged_rows = 0;
  int64_t total_files = 0;
  int64_t total_bytes = 0;
  int64_t retained_files = 0;
  int64_t retained_bytes = 0;
  int64_t sample_blocks = 0;
  std::vector<ManifestColumn> manifest_columns;

  int Prepare(const ScanStatistics &stats, const paimon::TableSchema &schema,
              const std::map<std::string, std::string> &options, bool force_sdk);
  int CollectPopulation(const Splits &population, const paimon::TableSchema &schema);
  void AppendSummary(const ScanStatistics &stats, const paimon::TableSchema *schema,
                     const rapidjson::Value &tasks, rapidjson::Document &doc) const;
};

}  // namespace

int ScanTaskProducer::Produce(
    const std::shared_ptr<paimon::Plan> &plan,
    const std::shared_ptr<paimon::MemoryPool> &pool,
    const std::shared_ptr<paimon::TableSchema> &schema,
    const std::map<std::string, std::string> &option_overrides,
    bool partition_filter_applied,
    const ObExtTableHostApi *host,
    std::string &tasks_json,
    bool force_sdk,
    bool block_sample,
    const ScanStatistics &stats)
{
  int ret = OB_EXT_SUCCESS;
  tasks_json.clear();
  rapidjson::Document doc;
  doc.SetObject();
  rapidjson::Document::AllocatorType &allocator = doc.GetAllocator();
  rapidjson::Value tasks(rapidjson::kArrayType);
  PlanSummary summary;
  Splits splits;
  if (!plan || (stats.population && stats.snapshot_id >= 0
      && (plan->SnapshotId() != stats.snapshot_id
          || stats.population->SnapshotId() != stats.snapshot_id))) {
    ret = OB_EXT_INVALID_DATA;
  } else {
    splits = plan->Splits();
  }
  if (ret == OB_EXT_SUCCESS) {
    if (schema == nullptr) {
      if (!splits.empty() || (stats.population && !stats.population->Splits().empty())) {
        ret = OB_EXT_INVALID_DATA;
      }
    } else if (stats.population) {
      ret = summary.Prepare(stats, *schema, option_overrides, force_sdk);
    }
  }
  for (auto iter = splits.begin(); ret == OB_EXT_SUCCESS && iter != splits.end(); ++iter) {
    const auto &split = *iter;
    auto bytes_result = paimon::Split::Serialize(split, pool);
    if (!bytes_result.ok()) {
      OBEXT_LOG_WARN(
          host, "plan_create: Split::Serialize: %s", bytes_result.status().ToString().c_str());
      ret = status_to_errno(bytes_result.status());
    } else {
      const std::string serialized_split = std::move(bytes_result).value();
      const std::string plugin_split = Base64Encode(
          serialized_split.data(), static_cast<int32_t>(serialized_split.size()));

      rapidjson::Value task(rapidjson::kObjectType);
      // Feed OB's optimizer real per-task stats (cardinality / auto-dop depend on
      // them; -1 collapses the row estimate to 1 and serializes PX plans).
      // Both supported split types carry data-file sizes from the manifest.
      // An indexed split keeps its unknown row estimate: the underlying file
      // row count does not describe the rows selected by the index.
      int64_t row_count = -1;
      int64_t byte_size = -1;
      std::shared_ptr<paimon::DataSplit> data_split =
          std::dynamic_pointer_cast<paimon::DataSplit>(split);
      const bool collect_row_count = data_split != nullptr;
      if (data_split == nullptr) {
        const auto indexed_split = std::dynamic_pointer_cast<paimon::IndexedSplit>(split);
        if (indexed_split != nullptr) {
          data_split = indexed_split->GetDataSplit();
        }
      }
      if (data_split == nullptr) {
        ret = OB_EXT_INVALID_DATA;
        OBEXT_LOG_WARN(host, "plan_create: split has no data-file metadata, ret=%d", ret);
      } else {
        const auto files = data_split->GetFileList();
        row_count = collect_row_count ? 0 : -1;
        summary.retained_files += files.size();
        byte_size = 0;
        for (size_t i = 0; ret == OB_EXT_SUCCESS && i < files.size(); ++i) {
          const auto &file_meta = files[i];
          if (file_meta.file_size < 0 || file_meta.file_size > INT64_MAX - byte_size) {
            ret = OB_EXT_INVALID_DATA;
            OBEXT_LOG_WARN(host, "plan_create: invalid or overflowing data-file size, ret=%d", ret);
          } else {
            byte_size += file_meta.file_size;
            if (collect_row_count) {
              row_count += file_meta.row_count;
            }
          }
        }
      }
      if (ret == OB_EXT_SUCCESS && byte_size > INT64_MAX - summary.retained_bytes) {
        ret = OB_EXT_INVALID_DATA;
      }
      if (ret == OB_EXT_SUCCESS) {
        summary.retained_bytes += byte_size;
        task.AddMember(rapidjson::StringRef(OB_EXT_K_ROW_COUNT), row_count, allocator);
        task.AddMember(rapidjson::StringRef(OB_EXT_K_BYTE_SIZE), byte_size, allocator);
        task.AddMember(
            rapidjson::StringRef(OB_EXT_K_FILES),
            rapidjson::Value(rapidjson::kArrayType),
            allocator);
        task.AddMember(rapidjson::StringRef(OB_EXT_K_SPLITTABLE), false, allocator);
        task.AddMember(
            rapidjson::StringRef(OB_EXT_K_PLUGIN_SPLIT),
            rapidjson::Value(
                plugin_split.c_str(),
                static_cast<rapidjson::SizeType>(plugin_split.size()),
                allocator),
            allocator);
        if (OB_EXT_SUCCESS !=
            (ret = AppendTaskPartitionValues(split, *schema, task, allocator))) {
          OBEXT_LOG_WARN(host, "plan_create: invalid task partition values");
        } else {
          tasks.PushBack(task, allocator);
        }
      }
    }
  }
  if (ret == OB_EXT_SUCCESS) {
    if (!splits.empty()) {
      AppendObFileScanDescriptors(
          splits, *schema, option_overrides, tasks, allocator, force_sdk, block_sample, host);
    }
    if (stats.population) {
      summary.AppendSummary(stats, schema.get(), tasks, doc);
    }
    doc.AddMember(
        rapidjson::StringRef(OB_EXT_K_PARTITION_FILTER_APPLIED),
        partition_filter_applied,
        allocator);
    doc.AddMember(rapidjson::StringRef(OB_EXT_K_TASKS), tasks, allocator);
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    doc.Accept(writer);
    tasks_json.assign(buffer.GetString(), buffer.GetSize());
  }
  return ret;
}

namespace
{

bool ManifestNumber(const paimon::BinaryRow &row, int index, arrow::Type::type type,
                    long double &number)
{
  switch (type) {
    case arrow::Type::INT8: number = row.GetByte(index); break;
    case arrow::Type::INT16: number = row.GetShort(index); break;
    case arrow::Type::INT32: number = row.GetInt(index); break;
    case arrow::Type::INT64: number = row.GetLong(index); break;
    case arrow::Type::FLOAT: number = row.GetFloat(index); break;
    case arrow::Type::DOUBLE: number = row.GetDouble(index); break;
    default: return false;
  }
  return std::isfinite(number);
}

void MergeManifestFile(const paimon::DataFileMeta &file, const paimon::TableSchema &schema,
                       std::vector<ManifestColumn> &columns)
{
  if (file.row_count == 0) {
    return;
  }
  const auto &fields = schema.Fields();
  const auto &stats = file.value_stats;
  for (size_t i = 0; i < fields.size(); ++i) {
    auto &c = columns[i];
    if (!c.bounds_known && !c.nulls_known) {
      continue;
    }
    int index = static_cast<int>(i);
    if (file.value_stats_cols) {
      const auto &names = *file.value_stats_cols;
      auto it = std::find(names.begin(), names.end(), fields[i].Name());
      index = it == names.end() ? -1 : static_cast<int>(it - names.begin());
    }
    if (file.schema_id != schema.Id() || index < 0) {
      c.bounds_known = c.nulls_known = false;
      continue;
    }
    const auto &nulls = stats.NullCounts();
    const auto count = index < nulls.Size() && !nulls.IsNullAt(index) ? nulls.GetLong(index) : -1;
    if (count < 0 || count > file.row_count || count > INT64_MAX - c.nulls) {
      c.nulls_known = false;
    } else {
      c.nulls += count;
    }
    if (file.row_count >= 0 && count == file.row_count) {
      continue;
    }
    const auto &lo = stats.MinValues();
    const auto &hi = stats.MaxValues();
    long double minimum = 0;
    long double maximum = 0;
    if (index >= lo.GetFieldCount() || index >= hi.GetFieldCount()
        || lo.IsNullAt(index) || hi.IsNullAt(index)
        || !ManifestNumber(lo, index, fields[i].Type()->id(), minimum)
        || !ManifestNumber(hi, index, fields[i].Type()->id(), maximum)
        || minimum > maximum) {
      c.bounds_known = false;
    } else {
      c.lower = c.has_bounds ? std::min(c.lower, minimum) : minimum;
      c.upper = c.has_bounds ? std::max(c.upper, maximum) : maximum;
      c.has_bounds = true;
    }
  }
}

rapidjson::Value ManifestValue(long double number, rapidjson::Document::AllocatorType &allocator)
{
  std::ostringstream text;
  text.imbue(std::locale::classic());
  text << std::setprecision(std::numeric_limits<long double>::max_digits10) << number;
  return rapidjson::Value(text.str().c_str(), allocator);
}

void WriteManifestColumns(const paimon::TableSchema &schema,
                          const std::vector<ManifestColumn> &columns,
                          rapidjson::Value &summary,
                          rapidjson::Document::AllocatorType &allocator)
{
  rapidjson::Value values(rapidjson::kArrayType);
  for (size_t i = 0; i < columns.size(); ++i) {
    const auto &c = columns[i];
    if (!c.nulls_known && !(c.has_bounds && c.bounds_known)) {
      continue;
    }
    rapidjson::Value item(rapidjson::kObjectType);
    item.AddMember("field_id", schema.Fields()[i].Id(), allocator);
    if (c.nulls_known) {
      item.AddMember("null_count", c.nulls, allocator);
    }
    if (c.bounds_known && c.has_bounds) {
      item.AddMember("min", ManifestValue(c.lower, allocator), allocator);
      item.AddMember("max", ManifestValue(c.upper, allocator), allocator);
    }
    values.PushBack(item, allocator);
  }
  summary.AddMember("manifest_columns", values, allocator);
}

int PlanSummary::Prepare(const ScanStatistics &stats, const paimon::TableSchema &schema,
                         const std::map<std::string, std::string> &options, bool force_sdk)
{
  const auto &population = stats.population->Splits();
  pk = !schema.PrimaryKeys().empty();
  // Manifest column stats are only exact for non-PK append tables with no
  // deletion vectors where all population splits can be read directly.
  const auto policy = GetNativeScanPolicy(schema, options, force_sdk, true);
  sdk_route = pk || policy.reason != nullptr;
  if (!sdk_route) {
    for (const auto &split : population) {
      ObFileScanDescriptor descriptor;
      const char *reason = nullptr;
      if (!BuildObFileScanDescriptor(split, schema, descriptor, reason) || descriptor.has_dv) {
        sdk_route = true;
        break;
      }
    }
  }
  sample_blocks = static_cast<int64_t>(population.size());
  return CollectPopulation(population, schema);
}

int PlanSummary::CollectPopulation(const Splits &population, const paimon::TableSchema &schema)
{
  int ret = OB_EXT_SUCCESS;
  use_manifest_columns = !sdk_route && !population.empty();
  if (use_manifest_columns) {
    manifest_columns.resize(schema.Fields().size());
  }
  for (const auto &split : population) {
    auto data = std::dynamic_pointer_cast<paimon::DataSplit>(split);
    if (!data) {
      auto indexed = std::dynamic_pointer_cast<paimon::IndexedSplit>(split);
      if (indexed) {
        data = indexed->GetDataSplit();
      }
    }
    if (!data) {
      ret = OB_EXT_INVALID_DATA;
      break;
    }
    const auto files = data->GetFileList();
    int64_t raw_rows = 0;
    total_files += files.size();
    for (const auto &file : files) {
      if (raw_rows < 0 || file.row_count < 0 || file.row_count > INT64_MAX - raw_rows) {
        raw_rows = -1;
      } else {
        raw_rows += file.row_count;
      }
      if (file.file_size < 0 || file.file_size > INT64_MAX - total_bytes) {
        ret = OB_EXT_INVALID_DATA;
        break;
      }
      total_bytes += file.file_size;
    }
    if (ret != OB_EXT_SUCCESS) {
      break;
    }
    const auto impl = std::dynamic_pointer_cast<paimon::DataSplitImpl>(split);
    std::optional<int64_t> merged;
    if (impl && raw_rows >= 0) {
      auto count = impl->MergedRowCount();
      if (!count.ok()) {
        ret = status_to_errno(count.status());
        break;
      }
      merged = count.value();
    }
    if (use_manifest_columns) {
      if (!impl || !merged || *merged != raw_rows || impl->IsStreaming()
          || !impl->BeforeFiles().empty()) {
        use_manifest_columns = false;
      } else {
        for (const auto &file : impl->DataFiles()) {
          MergeManifestFile(*file, schema, manifest_columns);
        }
      }
    }
    const int64_t count = merged.value_or(raw_rows);
    if (count < 0 || count > INT64_MAX - exact_rows - unmerged_rows) {
      unknown_file_rows = true;
    } else if (merged.has_value()) {
      exact_rows += count;
    } else {
      unmerged_rows += count;
    }
  }
  return ret;
}

void PlanSummary::AppendSummary(const ScanStatistics &stats, const paimon::TableSchema *schema,
                                const rapidjson::Value &tasks, rapidjson::Document &doc) const
{
  auto &allocator = doc.GetAllocator();
  bool native = !sdk_route;
  for (const auto &task : tasks.GetArray()) {
    native &= task.HasMember(OB_EXT_K_OB_FILE_SCAN);
  }
  rapidjson::Value summary(rapidjson::kObjectType);
  if (stats.snapshot_id >= 0 && schema != nullptr) {
    rapidjson::Value context(rapidjson::kObjectType);
    context.AddMember("schema_id", schema->Id(), allocator);
    context.AddMember("snapshot_id", stats.snapshot_id, allocator);
    context.AddMember("branch", rapidjson::Value(stats.branch.data(), stats.branch.size(), allocator),
                      allocator);
    doc.AddMember(rapidjson::StringRef(OB_EXT_K_CATALOG_CONTEXT), context, allocator);
    summary.AddMember("snapshot_time_us", stats.snapshot_time_us, allocator);
  }
  if (use_manifest_columns && schema != nullptr) {
    WriteManifestColumns(*schema, manifest_columns, summary, allocator);
  }
  summary.AddMember("snapshot_id", stats.snapshot_id, allocator);
  summary.AddMember("unknown_file_rows", unknown_file_rows, allocator);
  summary.AddMember("exact_merged_rows", exact_rows, allocator);
  summary.AddMember("unmerged_raw_rows", unmerged_rows, allocator);
  summary.AddMember("total_file_count", total_files, allocator);
  summary.AddMember("partition_total_bytes", total_bytes, allocator);
  summary.AddMember("est_sample_blocks", sample_blocks, allocator);
  summary.AddMember("retained_file_count", retained_files, allocator);
  summary.AddMember("retained_total_bytes", retained_bytes, allocator);
  summary.AddMember("is_pk_table", pk, allocator);
  summary.AddMember("is_native_direct_read", native, allocator);
  if (pk && schema != nullptr && stats.snapshot_id >= 0 && schema->PrimaryKeys().size() == 1) {
    for (const auto &field : schema->Fields()) {
      if (field.Name() == schema->PrimaryKeys().front() && !field.Nullable()) {
        summary.AddMember("unique_nonnull_field_id", field.Id(), allocator);
      }
    }
  }
  summary.AddMember("supports_file_sample", false, allocator);
  summary.AddMember("supports_block_sample", false, allocator);
  summary.AddMember("supports_fast_sample", false, allocator);
  summary.AddMember("supports_row_sample", false, allocator);
  summary.AddMember("supports_limit_pushdown", true, allocator);
  summary.AddMember("plugin_sampled", false, allocator);
  doc.AddMember(rapidjson::StringRef(OB_EXT_K_PLAN_SUMMARY), summary, allocator);
}

}  // namespace
}  // namespace ob_ext_paimon
