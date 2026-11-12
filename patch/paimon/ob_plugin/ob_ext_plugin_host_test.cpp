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
#include <cstring>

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
}  // namespace ob_ext_paimon
