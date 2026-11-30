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

#include "ob_ext_plugin_host.h"
#include "ob_external_table_plugin.h"

#include "gtest/gtest.h"
#include "paimon/executor.h"
#include "paimon/fs/file_system.h"
#include "paimon/memory/memory_pool.h"
#include "rapidjson/document.h"
#include "rapidjson/writer.h"
#include <cstring>
#include <filesystem>
#include <fstream>

namespace ob_ext_paimon {

TEST(ObExtPluginHostTest, ExecutorThreadCount) {
  ObExtTableHostApi host{};
  auto executor = make_executor(&host);
  EXPECT_EQ(1u, executor->GetThreadNum());
  int32_t count = 8;
  host.ctx = &count;
  host.executor.exec_thread_count = [](void* ctx) { return *static_cast<int32_t*>(ctx); };
  EXPECT_EQ(8u, executor->GetThreadNum());
  count = 0;
  EXPECT_EQ(1u, executor->GetThreadNum());
  count = -1;
  EXPECT_EQ(1u, executor->GetThreadNum());
}


TEST(ObExtPluginHostTest, ExecutorOwnership) {
  ObExtTableHostApi host{};
  auto executor = make_executor(&host);
  int runs = 0;
  executor->Add([&] { ++runs; });
  EXPECT_EQ(1, runs);
  host.executor.exec_submit = [](void*, void (*)(void*), void*) -> int32_t { return -1; };
  auto token = std::make_shared<int>(0);
  std::weak_ptr<int> weak = token;
  executor->Add([&, token] { ++runs; });
  token.reset();
  EXPECT_TRUE(weak.expired());
  EXPECT_EQ(2, runs);
  struct Pending { void (*fn)(void*) = nullptr; void* arg = nullptr; } pending;
  host.ctx = &pending;
  host.executor.exec_submit = [](void* ctx, void (*fn)(void*), void* arg) -> int32_t {
    auto& task = *static_cast<Pending*>(ctx);
    task.fn = fn;
    task.arg = arg;
    return 0;
  };
  token = std::make_shared<int>(0);
  weak = token;
  executor->Add([&, token] { ++runs; });
  token.reset();
  EXPECT_FALSE(weak.expired());
  EXPECT_EQ(2, runs);
  pending.fn(pending.arg);
  EXPECT_TRUE(weak.expired());
  EXPECT_EQ(3, runs);
  host.executor.exec_submit = [](void*, void (*fn)(void*), void* arg) -> int32_t {
    fn(arg);
    return 0;
  };
  executor->Add([&] { ++runs; });
  EXPECT_EQ(4, runs);
}

struct ControlledFile {
  int64_t size = 4294967313LL;
  int64_t result = 0;
  int64_t request = 0;
  int64_t offset = 0;
  int64_t pos = 7;
  int calls = 0;
  int closes = 0;
  bool fail_restore = false;
  bool copy_data = false;
  ObExtTableHostApi host{};

  ControlledFile() {
    host.ctx = this;
    host.io.file_open = [](void* ctx, const char*) -> void* { return ctx; };
    host.io.file_read = [](void* ctx, void*, char* buf, int64_t size) -> int64_t {
      auto& f = *static_cast<ControlledFile*>(ctx);
      ++f.calls;
      f.request = size;
      if (f.copy_data && f.result > 0) { std::memcpy(buf, "abc", f.result); }
      if (f.result > 0) { f.pos += f.result; }
      return f.result;
    };
    host.io.file_read_at = [](void* ctx, void*, char*, int64_t size, int64_t offset) -> int64_t {
      auto& f = *static_cast<ControlledFile*>(ctx);
      ++f.calls;
      f.request = size;
      f.offset = offset;
      return f.result;
    };
    host.io.file_tell = [](void* ctx, void*) { return static_cast<ControlledFile*>(ctx)->pos; };
    host.io.file_seek = [](void* ctx, void*, int64_t offset, int32_t) -> int32_t {
      auto& f = *static_cast<ControlledFile*>(ctx);
      if (f.fail_restore && offset == 7) { return -1; }
      f.pos = offset;
      return 0;
    };
    host.io.file_length = [](void* ctx, void*) { return static_cast<ControlledFile*>(ctx)->size; };
    host.io.file_close = [](void* ctx, void*) { ++static_cast<ControlledFile*>(ctx)->closes; };
    host.io.file_status = [](void* ctx, const char*, int64_t* size,
                             int64_t* mtime, int32_t* dir) -> int32_t {
      *size = static_cast<ControlledFile*>(ctx)->size;
      *mtime = 1;
      *dir = 0;
      return 0;
    };
  }
};

TEST(ObExtPluginHostTest, SignedReadWidthAndErrors) {
  ControlledFile f;
  auto fs = make_file_system(&f.host, nullptr);
  auto opened = fs->Open("fixture");
  ASSERT_TRUE(opened.ok());
  auto stream = std::move(opened).value();
  char buf = 0;  // Width callbacks inspect numbers without touching the buffer.
  EXPECT_FALSE(stream->Read(&buf, -1).ok());
  EXPECT_FALSE(stream->Read(&buf, -1, 0).ok());
  EXPECT_FALSE(stream->Read(&buf, 1, -1).ok());
  EXPECT_EQ(0, f.calls);
  ASSERT_TRUE(stream->Read(&buf, 0).ok());
  EXPECT_EQ(0, stream->Read(&buf, 1).value());
  f.result = 4294967301LL;
  EXPECT_EQ(4294967301LL, stream->Read(&buf, 4294967313LL).value());
  EXPECT_EQ(4294967313LL, f.request);
  const int64_t saved = f.pos;
  EXPECT_EQ(4294967301LL, stream->Read(&buf, 4294967313LL, 4294967321LL).value());
  EXPECT_EQ(4294967321LL, f.offset);
  EXPECT_EQ(saved, f.pos);
  EXPECT_EQ(4294967313LL, stream->Length().value());
  EXPECT_EQ(4294967313LL, fs->GetFileStatus("fixture").value()->GetLen());
  f.result = 2;
  EXPECT_EQ(2, stream->Read(&buf, 8).value());
  f.result = -1;
  EXPECT_FALSE(stream->Read(&buf, 8).ok());
  EXPECT_FALSE(stream->Read(&buf, 8, 0).ok());
  f.result = 9;
  EXPECT_FALSE(stream->Read(&buf, 8).ok());
  EXPECT_FALSE(stream->Read(&buf, 8, 0).ok());
  f.size = -1;
  EXPECT_FALSE(stream->Length().ok());
  EXPECT_FALSE(fs->GetFileStatus("fixture").ok());
  EXPECT_TRUE(stream->Close().ok());
  EXPECT_FALSE(stream->Read(&buf, 0).ok());
  stream.reset();
  EXPECT_EQ(1, f.closes);
}

TEST(ObExtPluginHostTest, PositionedRestoreAndAsync) {
  ControlledFile f;
  f.host.io.file_read_at = nullptr;
  auto fs = make_file_system(&f.host, nullptr);
  auto opened = fs->Open("fixture");
  ASSERT_TRUE(opened.ok());
  auto stream = std::move(opened).value();
  char buf = 0;
  f.result = 2;
  EXPECT_EQ(2, stream->Read(&buf, 4, 19).value());
  EXPECT_EQ(7, f.pos);
  f.result = -1;
  EXPECT_FALSE(stream->Read(&buf, 4, 19).ok());
  EXPECT_EQ(7, f.pos);
  f.result = 2;
  f.fail_restore = true;
  EXPECT_FALSE(stream->Read(&buf, 4, 19).ok());
  f.fail_restore = false;
  int callbacks = 0;
  f.result = 0;
  stream->ReadAsync(&buf, 0, 0, [&](paimon::Status st) { EXPECT_TRUE(st.ok()); ++callbacks; });
  stream->ReadAsync(&buf, -1, 0, [&](paimon::Status st) { EXPECT_FALSE(st.ok()); ++callbacks; });
  stream->ReadAsync(&buf, 1, -1, [&](paimon::Status st) { EXPECT_FALSE(st.ok()); ++callbacks; });
  EXPECT_EQ(3, callbacks);
  f.host.io.file_read_at = [](void* ctx, void*, char*, int64_t size, int64_t offset) -> int64_t {
    auto& f = *static_cast<ControlledFile*>(ctx);
    f.request = size;
    f.offset = offset;
    return size;
  };
  stream->ReadAsync(&buf, 4294967313LL, 4294967321LL,
                    [&](paimon::Status st) { EXPECT_TRUE(st.ok()); ++callbacks; });
  EXPECT_EQ(4294967313LL, f.request);
  EXPECT_EQ(4294967321LL, f.offset);
  EXPECT_EQ(4, callbacks);
}

TEST(ObExtPluginHostTest, WholeFileShortReadAndEmpty) {
  ControlledFile f;
  auto fs = make_file_system(&f.host, nullptr);
  std::string content;
  f.size = 8;
  f.result = 3;
  f.copy_data = true;
  EXPECT_TRUE(fs->ReadFile("fixture", &content).ok());
  EXPECT_EQ("abc", content);
  f.size = 0;
  EXPECT_TRUE(fs->ReadFile("fixture", &content).ok());
  EXPECT_TRUE(content.empty());
  f.size = 8;
  f.result = -1;
  EXPECT_FALSE(fs->ReadFile("fixture", &content).ok());
}

TEST(ObExtPluginHostTest, HostReallocFailurePreservesAllocation) {
  struct Allocation {
    char data[16] = {};
    int64_t bytes = 0;
    int frees = 0;
  } allocation;
  ObExtTableHostApi host{};
  host.ctx = &allocation;
  host.mem.mem_alloc = [](void* ctx, int64_t size, int64_t) -> void* {
    auto& a = *static_cast<Allocation*>(ctx);
    if (size != 16) { return nullptr; }
    a.bytes = size;
    return a.data;
  };
  host.mem.mem_realloc = [](void*, void*, int64_t, int64_t, int64_t) -> void* {
    return nullptr;
  };
  host.mem.mem_free = [](void* ctx, void* ptr, int64_t size) {
    auto& a = *static_cast<Allocation*>(ctx);
    EXPECT_EQ(a.data, ptr);
    EXPECT_EQ(16, size);
    a.bytes = 0;
    ++a.frees;
  };
  host.mem.mem_bytes_allocated = [](void* ctx) { return static_cast<Allocation*>(ctx)->bytes; };
  auto pool = make_memory_pool(&host);
  void* original = pool->Malloc(16);
  ASSERT_NE(nullptr, original);
  static_cast<char*>(original)[0] = 42;
  EXPECT_EQ(nullptr, pool->Realloc(original, 16, 64));
  EXPECT_EQ(42, static_cast<char*>(original)[0]);
  EXPECT_EQ(16u, pool->CurrentUsage());
  pool->Free(original, 16);
  EXPECT_EQ(0u, pool->CurrentUsage());
  EXPECT_EQ(1, allocation.frees);
}

}  // namespace ob_ext_paimon

namespace ob_ext_paimon {

TEST(ObExtPluginHostTest, ForceSdkTypeIsRejectedBeforePlanningIo) {
  const ObExtTablePluginApi *api = ob_ext_table_plugin_get_api(OB_EXT_TABLE_PLUGIN_ABI_VERSION);
  ASSERT_NE(nullptr, api);
  ObExtTableHostApi host{};
  int io_calls = 0;
  host.ctx = &io_calls;
  host.io.file_open = [](void *ctx, const char *) -> void * {
    ++*static_cast<int *>(ctx); return nullptr;
  };
  host.io.file_exists = [](void *ctx, const char *) -> int32_t {
    ++*static_cast<int *>(ctx); return OB_EXT_ENTRY_NOT_EXIST;
  };
  host.io.file_status = [](void *ctx, const char *, int64_t *, int64_t *, int32_t *) -> int32_t {
    ++*static_cast<int *>(ctx); return OB_EXT_ENTRY_NOT_EXIST;
  };
  host.io.list_dir = [](void *ctx, const char *, void (*)(void *, const char *, int32_t),
                        void *) -> int32_t {
    ++*static_cast<int *>(ctx); return OB_EXT_ENTRY_NOT_EXIST;
  };
  for (const char *value : {"1", "\"true\"", "null", "[]", "{}"}) {
    const std::string options =
        std::string("{\"ext_options\":{\"paimon.force-sdk-reader\":") + value + "}}";
    char *tasks = nullptr;
    int32_t length = 0;
    EXPECT_EQ(OB_EXT_INVALID_ARGUMENT,
              api->plan_create("/no-table-required", options.c_str(), nullptr, nullptr,
                               -1, 1, &host, &tasks, &length));
    EXPECT_EQ(nullptr, tasks);
    EXPECT_EQ(0, length);
    EXPECT_EQ(0, io_calls);
  }
}

TEST(ObExtPluginHostTest, BlockSampleTypeIsRejectedBeforePlanningIo) {
  const ObExtTablePluginApi *api = ob_ext_table_plugin_get_api(OB_EXT_TABLE_PLUGIN_ABI_VERSION);
  ASSERT_NE(nullptr, api);
  ObExtTableHostApi host{};
  int io_calls = 0;
  host.ctx = &io_calls;
  host.io.file_open = [](void *ctx, const char *) -> void * {
    ++*static_cast<int *>(ctx); return nullptr;
  };
  host.io.file_exists = [](void *ctx, const char *) -> int32_t {
    ++*static_cast<int *>(ctx); return OB_EXT_ENTRY_NOT_EXIST;
  };
  host.io.file_status = [](void *ctx, const char *, int64_t *, int64_t *, int32_t *) -> int32_t {
    ++*static_cast<int *>(ctx); return OB_EXT_ENTRY_NOT_EXIST;
  };
  host.io.list_dir = [](void *ctx, const char *, void (*)(void *, const char *, int32_t),
                        void *) -> int32_t {
    ++*static_cast<int *>(ctx); return OB_EXT_ENTRY_NOT_EXIST;
  };
  for (const char *value : {"1", "\"true\"", "null", "[]", "{}"}) {
    const std::string options = std::string("{\"block_sample\":") + value + "}";
    char *tasks = nullptr;
    int32_t length = 0;
    EXPECT_EQ(OB_EXT_INVALID_ARGUMENT,
              api->plan_create("/no-table-required", options.c_str(), nullptr, nullptr,
                               -1, 1, &host, &tasks, &length));
    EXPECT_EQ(nullptr, tasks);
    EXPECT_EQ(0, length);
    EXPECT_EQ(0, io_calls);
  }
}

TEST(ObExtPluginHostTest, ReaderDoesNotInterpretForceSdkValue) {
  const ObExtTablePluginApi *api = ob_ext_table_plugin_get_api(OB_EXT_TABLE_PLUGIN_ABI_VERSION);
  ASSERT_NE(nullptr, api);
  ObExtTableHostApi host{};
  for (const char *value : {"true", "false", "1", "\"true\"", "null", "[]", "{}"}) {
    const std::string options =
        std::string("{\"ext_options\":{\"paimon.force-sdk-reader\":") + value + "}}";
    ObExtTableReaderWorkerStateRef worker = nullptr;
    ObExtTableReaderScanStateRef scan = nullptr;
    ObExtTableReaderTaskStateRef task = nullptr;
    ASSERT_EQ(OB_EXT_SUCCESS,
              api->reader_create(&host, "/no-table-required", options.c_str(), nullptr,
                                 &worker, &scan, &task));
    api->reader_close(worker, scan, task);
  }
}

namespace {
namespace fs = std::filesystem;

// Use the SDK's real table fixture with an OB-shaped local read-only host.
// The snapshot directory is withheld until the test explicitly publishes it.
class PlanFixture : public ::testing::Test {
 protected:
  fs::path root;
  fs::path table;
  fs::path pending;
  fs::path snapshot_probe;
  ObExtTableHostApi host{};
  bool publish_on_snapshot_probe = false;
  bool publish_new_options_on_schema_open = false;
  int absent_snapshot_probes = 0;
  std::string host_log;
  const ObExtTablePluginApi* api = nullptr;

  static void* Allocate(int64_t size, int64_t alignment) {
    void* ptr = nullptr;
    const size_t align = static_cast<size_t>(std::max<int64_t>(alignment, sizeof(void*)));
    if (posix_memalign(&ptr, align, static_cast<size_t>(std::max<int64_t>(size, 1))) != 0) {
      return nullptr;
    }
    return ptr;
  }

  void SetUp() override {
    const char* tmp = std::getenv("TMPDIR");
    std::string pattern = std::string(tmp ? tmp : "/tmp") + "/obext-plan-XXXXXX";
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    ASSERT_NE(nullptr, mkdtemp(name.data()));
    root = name.data();
    table = root / "table";
    pending = root / "pending-snapshot";
    snapshot_probe = table / "snapshot";
    const char* data = std::getenv("PAIMON_TEST_DATA");
    const fs::path fixture = fs::path(data ? data : "test/test_data") /
        "append_table_with_multiple_file_format.db/append_table_with_multiple_file_format";
    ASSERT_TRUE(fs::exists(fixture));
    fs::copy(fixture, table, fs::copy_options::recursive);
    fs::rename(table / "snapshot", pending);
    fs::remove(pending / "snapshot-2");
    std::ofstream(pending / "LATEST") << "1";
    std::ofstream(pending / "EARLIEST") << "1";
    host.ctx = this;
    host.mem.mem_alloc = [](void*, int64_t size, int64_t alignment) {
      return Allocate(size, alignment);
    };
    host.mem.mem_free = [](void*, void* ptr, int64_t) { std::free(ptr); };
    host.mem.mem_realloc = [](void*, void* ptr, int64_t old_size, int64_t new_size,
                              int64_t alignment) -> void* {
      void* next = Allocate(new_size, alignment);
      if (next != nullptr) {
        if (ptr != nullptr) { std::memcpy(next, ptr, static_cast<size_t>(std::min(old_size, new_size))); }
        std::free(ptr);
      }
      return next;
    };
    host.io.file_open = [](void* ctx, const char* path) -> void* {
      auto& self = *static_cast<PlanFixture*>(ctx);
      FILE* file = std::fopen(path, "rb");
      if (file != nullptr && self.publish_new_options_on_schema_open &&
          fs::path(path) == self.table / "schema/schema-1") {
        self.publish_new_options_on_schema_open = false;
        const fs::path next = self.table / "schema/schema-2";
        fs::copy_file(self.table / "schema/schema-1", next);
        self.SetTableOption("scan.mode", "invalid", next);
      }
      return file;
    };
    host.io.file_read = [](void*, void* stream, char* data, int64_t size) -> int64_t {
      FILE* file = static_cast<FILE*>(stream);
      const size_t n = std::fread(data, 1, static_cast<size_t>(size), file);
      return std::ferror(file) ? -1 : static_cast<int64_t>(n);
    };
    host.io.file_read_at = [](void*, void* stream, char* data, int64_t size, int64_t off) -> int64_t {
      return ::pread(fileno(static_cast<FILE*>(stream)), data, static_cast<size_t>(size), off);
    };
    host.io.file_tell = [](void*, void* stream) -> int64_t { return ftello(static_cast<FILE*>(stream)); };
    host.io.file_seek = [](void*, void* stream, int64_t off, int32_t origin) -> int32_t {
      return fseeko(static_cast<FILE*>(stream), off, origin);
    };
    host.io.file_length = [](void*, void* stream) -> int64_t {
      struct stat st{};
      return fstat(fileno(static_cast<FILE*>(stream)), &st) == 0 ? st.st_size : -1;
    };
    host.io.file_close = [](void*, void* stream) { std::fclose(static_cast<FILE*>(stream)); };
    host.io.file_exists = [](void* ctx, const char* path) -> int32_t {
      auto& self = *static_cast<PlanFixture*>(ctx);
      struct stat st{};
      const int result = ::stat(path, &st);
      if (result != 0 && errno != ENOENT && errno != ENOTDIR) { return -1; }
      const bool exists = result == 0;
      if (!exists && fs::path(path) == self.snapshot_probe) {
        ++self.absent_snapshot_probes;
        if (self.publish_on_snapshot_probe) {
          self.publish_on_snapshot_probe = false;
          std::error_code ec;
          fs::rename(self.pending, self.snapshot_probe, ec);
          if (ec) { return -1; }
        }
      }
      return exists ? 1 : 0;
    };
    host.io.file_status = [](void*, const char* path, int64_t* size, int64_t* mtime,
                             int32_t* is_dir) -> int32_t {
      struct stat st{};
      if (::stat(path, &st) != 0) { return OB_EXT_FILE_NOT_EXIST; }
      *size = st.st_size;
      *mtime = static_cast<int64_t>(st.st_mtime) * 1000;
      *is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
      return 0;
    };
    host.io.list_dir = [](void*, const char* path, void (*cb)(void*, const char*, int32_t),
                          void* ctx) -> int32_t {
      std::error_code ec;
      fs::directory_iterator it(path, ec), end;
      if (ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory) { return 0; }
      if (ec) { return OB_EXT_IO_ERROR; }
      for (; it != end; it.increment(ec)) {
        if (ec) { return OB_EXT_IO_ERROR; }
        const bool is_dir = it->is_directory(ec);
        if (ec) { return OB_EXT_IO_ERROR; }
        const std::string name = it->path().filename().string();
        cb(ctx, name.c_str(), is_dir ? 1 : 0);
      }
      return ec ? OB_EXT_IO_ERROR : 0;
    };
    host.log = [](void* ctx, int32_t, const char*, int32_t, const char*, const char* message) {
      if (message != nullptr) { static_cast<PlanFixture*>(ctx)->host_log += message; }
    };
    api = ob_ext_table_plugin_get_api(OB_EXT_TABLE_PLUGIN_ABI_VERSION);
    ASSERT_NE(nullptr, api);
  }

  void TearDown() override {
    if (!root.empty()) { std::error_code ec; fs::remove_all(root, ec); }
  }

  int Plan(const std::string& path, const char* options, std::string& output) {
    char* json = nullptr;
    int32_t len = 0;
    const int ret = api->plan_create(path.c_str(), options, nullptr, nullptr, -1, 1,
                                     &host, &json, &len);
    if (json != nullptr) {
      output.assign(json, static_cast<size_t>(len));
      api->tasks_destroy(json, len, &host);
    }
    return ret;
  }

  void CheckTaskCount(const std::string& output, bool empty) {
    rapidjson::Document doc;
    doc.Parse(output.c_str());
    ASSERT_FALSE(doc.HasParseError()) << output;
    ASSERT_TRUE(doc.IsObject());
    ASSERT_TRUE(doc.HasMember("tasks"));
    ASSERT_TRUE(doc["tasks"].IsArray());
    EXPECT_EQ(empty, doc["tasks"].Empty()) << output;
  }

  void SetTableOption(const char* key, const char* value,
                      const fs::path& override_schema = {}) {
    const fs::path schema = override_schema.empty() ? table / "schema/schema-1" : override_schema;
    std::ifstream in(schema);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    rapidjson::Document doc;
    doc.Parse(text.c_str());
    ASSERT_FALSE(doc.HasParseError());
    if (!override_schema.empty()) { doc["id"].SetInt64(2); }
    auto& opts = doc["options"];
    auto it = opts.FindMember(key);
    if (it == opts.MemberEnd()) {
      opts.AddMember(rapidjson::Value(key, doc.GetAllocator()),
                     rapidjson::Value(value, doc.GetAllocator()), doc.GetAllocator());
    } else {
      it->value.SetString(value, doc.GetAllocator());
    }
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    doc.Accept(writer);
    std::ofstream(schema) << buffer.GetString();
  }

};

TEST_F(PlanFixture, EmptyTableAndFirstSnapshotRace) {
  std::string output;
  // The first plan uses the observed options; the next sees the new schema.
  publish_new_options_on_schema_open = true;
  ASSERT_EQ(OB_EXT_SUCCESS, Plan(table.string(), "{}", output));
  EXPECT_FALSE(publish_new_options_on_schema_open);
  CheckTaskCount(output, true);
  output.clear();
  EXPECT_NE(OB_EXT_SUCCESS, Plan(table.string(), "{}", output));
  fs::remove(table / "schema/schema-2");
  output.clear();
  ASSERT_EQ(OB_EXT_SUCCESS, Plan(table.string(), "{}", output));
  CheckTaskCount(output, true);
  output.clear();
  ASSERT_EQ(OB_EXT_SUCCESS, Plan(table.string(), R"({"scan.fallback-branch":"dev"})", output));
  CheckTaskCount(output, true);
  publish_on_snapshot_probe = true;
  const int probes_before = absent_snapshot_probes;
  output.clear();
  ASSERT_EQ(OB_EXT_SUCCESS, Plan(table.string(), "{}", output));
  EXPECT_FALSE(publish_on_snapshot_probe);
  EXPECT_GT(absent_snapshot_probes, probes_before);
  EXPECT_TRUE(fs::exists(table / "snapshot/snapshot-1"));
  CheckTaskCount(output, true);
  output.clear();
  ASSERT_EQ(OB_EXT_SUCCESS, Plan(table.string(), "{}", output));
  CheckTaskCount(output, false);
}

TEST_F(PlanFixture, ValidationAndCrossBranchRejection) {
  std::string output;
  EXPECT_NE(OB_EXT_SUCCESS, Plan((root / "missing").string(), "{}", output));
  EXPECT_NE(OB_EXT_SUCCESS, Plan(table.string(), R"({"branch":"missing"})", output));
  EXPECT_NE(OB_EXT_SUCCESS, Plan(table.string(), R"({"scan.mode":"invalid"})", output));
  EXPECT_NE(OB_EXT_SUCCESS, Plan(table.string(), R"({"scan.snapshot-id":"bad"})", output));
  EXPECT_NE(OB_EXT_SUCCESS, Plan(table.string(), R"({"scan.mode":"from-snapshot"})", output));
  // Bucket zero parses but must fail SDK TableScan validation.
  host_log.clear();
  EXPECT_NE(OB_EXT_SUCCESS, Plan(table.string(), R"({"bucket":"0"})", output));
  EXPECT_NE(std::string::npos, host_log.find("plan_create: TableScan::Create"));

  SetTableOption("branch", "dev");
  const fs::path branch = table / "branch/branch-dev";
  fs::create_directories(branch);
  fs::copy(table / "schema", branch / "schema", fs::copy_options::recursive);
  output.clear();
  ASSERT_EQ(OB_EXT_SUCCESS, Plan(table.string(), R"({"branch":"dev"})", output));
  CheckTaskCount(output, true);
  fs::copy(pending, branch / "snapshot", fs::copy_options::recursive);
  host_log.clear();
  output.clear();
  EXPECT_EQ(OB_EXT_NOT_SUPPORTED,
            Plan(table.string(), R"({"catalog_context":{"schema_id":1}})", output));
  EXPECT_NE(std::string::npos, host_log.find("different scan branch"));
  output.clear();
  ASSERT_EQ(OB_EXT_SUCCESS, Plan(table.string(), R"({"branch":"main"})", output));
  CheckTaskCount(output, true);
}

TEST_F(PlanFixture, SelectorsAndTableOptions) {
  std::string output;
  ASSERT_EQ(OB_EXT_SUCCESS, Plan(table.string(), R"({"scan.snapshot-id":"1"})", output));
  CheckTaskCount(output, true);
  output.clear();
  ASSERT_EQ(OB_EXT_SUCCESS, Plan(table.string(),
      R"({"scan.mode":"from-snapshot-full","scan.snapshot-id":"1"})", output));
  CheckTaskCount(output, true);
  publish_on_snapshot_probe = true;
  output.clear();
  EXPECT_NE(OB_EXT_SUCCESS, Plan(table.string(), R"({"scan.timestamp-millis":"9999999999999"})", output));
  EXPECT_FALSE(publish_on_snapshot_probe);
  fs::rename(table / "snapshot", pending);
  SetTableOption("scan.mode", "from-timestamp");
  SetTableOption("scan.timestamp-millis", "9999999999999");
  output.clear();
  EXPECT_NE(OB_EXT_SUCCESS, Plan(table.string(), "{}", output));
  output.clear();
  ASSERT_EQ(OB_EXT_SUCCESS, Plan(table.string(), R"({"scan.mode":"latest-full"})", output));
  CheckTaskCount(output, true);

  const char* data = std::getenv("PAIMON_TEST_DATA");
  const fs::path fixture = fs::path(data ? data : "test/test_data") /
      "orc/append_table_with_tag.db/append_table_with_tag";
  ASSERT_TRUE(fs::exists(fixture / "tag/tag-1"));
  fs::remove_all(table);
  fs::copy(fixture, table, fs::copy_options::recursive);
  fs::remove_all(table / "snapshot");
  output.clear();
  ASSERT_EQ(OB_EXT_SUCCESS, Plan(table.string(), R"({"scan.tag-name":"1"})", output));
  CheckTaskCount(output, false);
}

TEST_F(PlanFixture, BlockSampleForcesSdkForDvEnabledTable) {
  auto count_native_tasks = [](const std::string& output, size_t& total_tasks,
                               size_t& native_tasks) {
    rapidjson::Document doc;
    doc.Parse(output.c_str());
    ASSERT_FALSE(doc.HasParseError()) << output;
    ASSERT_TRUE(doc.IsObject());
    ASSERT_TRUE(doc.HasMember("tasks") && doc["tasks"].IsArray());
    total_tasks = doc["tasks"].Size();
    native_tasks = 0;
    for (const auto& task : doc["tasks"].GetArray()) {
      if (task.HasMember("ob_file_scan") && !task["ob_file_scan"].IsNull()) {
        ++native_tasks;
      }
    }
  };

  fs::rename(pending, table / "snapshot");
  std::string output;
  size_t total = 0;
  size_t native = 0;

  // Non-DV table under block_sample keeps native handoffs unchanged.
  ASSERT_EQ(OB_EXT_SUCCESS, Plan(table.string(), R"({"block_sample":true})", output));
  count_native_tasks(output, total, native);
  ASSERT_GT(total, 0u);
  EXPECT_GT(native, 0u) << output;

  // DV-enabled table keeps native handoffs for normal scans, but routes all splits
  // (including non-DV splits) to SDK under block_sample to match baseline behavior.
  // snapshot-1 is pinned to schema-0, so enable deletion-vectors on schema-0 directly.
  {
    const fs::path schema0 = table / "schema/schema-0";
    std::ifstream in(schema0);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    rapidjson::Document doc;
    doc.Parse(text.c_str());
    ASSERT_FALSE(doc.HasParseError());
    doc["options"].AddMember("deletion-vectors.enabled", "true", doc.GetAllocator());
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    doc.Accept(writer);
    std::ofstream(schema0) << buffer.GetString();
  }
  output.clear();
  ASSERT_EQ(OB_EXT_SUCCESS, Plan(table.string(), R"({"block_sample":false})", output));
  count_native_tasks(output, total, native);
  ASSERT_GT(total, 0u);
  EXPECT_GT(native, 0u) << output;

  output.clear();
  ASSERT_EQ(OB_EXT_SUCCESS, Plan(table.string(), R"({"block_sample":true})", output));
  count_native_tasks(output, total, native);
  ASSERT_GT(total, 0u);
  EXPECT_EQ(0u, native) << output;
}

}  // namespace
}  // namespace ob_ext_paimon
