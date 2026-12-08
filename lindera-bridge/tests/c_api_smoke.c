#define _POSIX_C_SOURCE 200112L
#include "ob_lindera.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static ObLinderaError error;
static int fail_next_allocation;
static size_t frees;
static size_t retries_reported;

#define CHECK(expr) do {                                                          \
  if (!(expr)) {                                                                  \
    fprintf(stderr, "line %d: %s; bridge error: %s\n", __LINE__, #expr, error.message); \
    exit(EXIT_FAILURE);                                                           \
  }                                                                               \
} while (0)

static void *allocate(size_t size, size_t alignment)
{
  void *ptr = NULL;
  if (fail_next_allocation) {
    fail_next_allocation = 0;
    return NULL;
  }
  return posix_memalign(&ptr, alignment, size) == 0 ? ptr : NULL;
}

static void release(void *ptr)
{
  ++frees;
  free(ptr);
}

static void log_allocation_failure(size_t size, size_t alignment)
{
  ++retries_reported;
  fprintf(stderr, "allocation retry: %zu bytes, alignment %zu\n", size, alignment);
}

static void check_preset(ObLinderaWorker *worker, const char *input, const char *const *words,
                         const size_t *positions, size_t count)
{
  ObLinderaResult result;
  CHECK(ob_lindera_tokenize(worker, (const uint8_t *)input, strlen(input), &result, &error)
        == OB_LINDERA_OK);
  CHECK(result.count == count);
  size_t offset = 0;
  for (size_t i = 0; i < count; ++i) {
    const ObLinderaToken token = result.tokens[i];
    const size_t length = strlen(words[i]);
    CHECK(token.offset == offset && token.length == length && token.position == positions[i]);
    CHECK(offset + length <= result.text_length);
    CHECK(memcmp(result.text + offset, words[i], length) == 0);
    offset += length;
  }
  CHECK(offset == result.text_length);
}

static ObLinderaWorkerOptions preset_options(int32_t language)
{
  if (language == OB_LINDERA_JAPANESE) {
    const ObLinderaWorkerOptions options = {
      .normalize_cjk_width = 1,
      .mode = OB_LINDERA_MODE_DECOMPOSE,
      .discard_punctuation = OB_LINDERA_JAPANESE,
      .decompound_mode = OB_LINDERA_NONE,
      .stop_tags = OB_LINDERA_JAPANESE,
      .output_form = OB_LINDERA_BASE_FORM,
      .stop_words = OB_LINDERA_JAPANESE,
      .katakana_stem = 1,
    };
    return options;
  }
  const ObLinderaWorkerOptions options = {
    .normalize_cjk_width = 0,
    .mode = OB_LINDERA_MODE_NORMAL,
    .discard_punctuation = OB_LINDERA_KOREAN,
    .decompound_mode = OB_LINDERA_DECOMPOUND_DISCARD,
    .stop_tags = OB_LINDERA_KOREAN,
    .output_form = OB_LINDERA_READING,
    .stop_words = OB_LINDERA_NONE,
    .katakana_stem = 0,
  };
  return options;
}

static void check_worker_options(int32_t language, const ObLinderaSegmenter *segmenter)
{
  ObLinderaWorkerOptions options = {0};
  ObLinderaWorker *worker = NULL;
  const size_t positions[] = {0, 1, 2, 3, 4};

  CHECK(ob_lindera_worker_create(segmenter, NULL, &worker, &error)
        == OB_LINDERA_INVALID_ARGUMENT);
  CHECK(worker == NULL && error.message[0]);

  if (language == OB_LINDERA_JAPANESE) {
    const char *input = "関西国際空港限定トートバッグ";
    const char *surface[] = {"関西国際空港", "限定", "トートバッグ"};
    const char *reading[] = {"カンサイ", "コクサイ", "クウコウ", "ゲンテイ", "トートバッグ"};
    CHECK(ob_lindera_worker_create(segmenter, &options, &worker, &error) == OB_LINDERA_OK);
    check_preset(worker, input, surface, positions, 3);
    CHECK(ob_lindera_worker_destroy(worker, &error) == OB_LINDERA_OK);

    options.mode = OB_LINDERA_MODE_DECOMPOSE;
    options.output_form = OB_LINDERA_READING;
    CHECK(ob_lindera_worker_create(segmenter, &options, &worker, &error) == OB_LINDERA_OK);
    check_preset(worker, input, reading, positions, 5);
    CHECK(ob_lindera_worker_destroy(worker, &error) == OB_LINDERA_OK);
    options.decompound_mode = OB_LINDERA_DECOMPOUND_DISCARD;
  } else {
    const char *surface[] = {"무궁화", "서울"};
    options = preset_options(language);
    options.decompound_mode = OB_LINDERA_NONE;
    options.output_form = OB_LINDERA_SURFACE;
    options.stop_tags = OB_LINDERA_NONE;
    CHECK(ob_lindera_worker_create(segmenter, &options, &worker, &error) == OB_LINDERA_OK);
    check_preset(worker, "무궁화, 서울", surface, positions, 2);
    CHECK(ob_lindera_worker_destroy(worker, &error) == OB_LINDERA_OK);
    options.output_form = OB_LINDERA_BASE_FORM;
  }
  CHECK(ob_lindera_worker_create(segmenter, &options, &worker, &error)
        == OB_LINDERA_INVALID_ARGUMENT);
  CHECK(worker == NULL && error.message[0]);
  options = preset_options(language);
  options.mode = -1;
  CHECK(ob_lindera_worker_create(segmenter, &options, &worker, &error)
        == OB_LINDERA_INVALID_ARGUMENT);
  CHECK(worker == NULL && error.message[0]);
}

static void check_language(int32_t language, const char *path, const char *word)
{
  ObLinderaSegmenter *segmenter = NULL;
  ObLinderaWorker *worker = NULL;
  ObLinderaResult result;
  const ObLinderaWorkerOptions preset = preset_options(language);
  const size_t word_len = strlen(word);
  char input[64];
  const int input_len = snprintf(input, sizeof(input), "%s %s", word, word);
  CHECK(input_len > 0 && (size_t)input_len < sizeof(input));
  CHECK(ob_lindera_segmenter_load(language, path, &segmenter, &error) == OB_LINDERA_OK);
  CHECK(ob_lindera_worker_create(segmenter, &preset, &worker, &error) == OB_LINDERA_OK);
  check_worker_options(language, segmenter);
  CHECK(ob_lindera_segmenter_destroy(segmenter, &error) == OB_LINDERA_OK);
  CHECK(ob_lindera_tokenize(worker, (const uint8_t *)input, (size_t)input_len,
                            &result, &error) == OB_LINDERA_OK);
  memset(input, 0, sizeof(input));
  CHECK(result.count == 2 && result.text_length == 2 * word_len);
  for (size_t i = 0; i < result.count; ++i) {
    const ObLinderaToken token = result.tokens[i];
    CHECK(token.position == i && token.offset == i * word_len && token.length == word_len);
    CHECK(memcmp(result.text + token.offset, word, word_len) == 0);
    printf("%.*s@%zu ", (int)token.length, (const char *)result.text + token.offset, token.position);
  }
  puts("");
  const uint8_t invalid[] = {0xff};
  CHECK(ob_lindera_tokenize(worker, invalid, sizeof(invalid), &result, &error)
        == OB_LINDERA_INVALID_ARGUMENT);
  CHECK(error.message[0] && !result.count && !result.tokens && !result.text && !result.text_length);
  CHECK(ob_lindera_tokenize(worker, NULL, 0, &result, &error) == OB_LINDERA_OK);
  CHECK(!result.count && !result.text && !error.message[0]);
  CHECK(ob_lindera_tokenize(worker, (const uint8_t *)word, word_len, &result, &error)
        == OB_LINDERA_OK);
  CHECK(result.count == 1 && result.tokens[0].position == 0);
  if (language == OB_LINDERA_JAPANESE) {
    const char *words[] = {"東京", "サーバ", "ガス"};
    const size_t positions[] = {0, 2, 3};
    check_preset(worker, "東京のｻｰﾊﾞｰ。カﾞｽ", words, positions, 3);
  } else {
    const char *words[] = {"무궁", "화", "꽃", "서울"};
    const size_t positions[] = {0, 1, 2, 4};
    check_preset(worker, "무궁화꽃이 서울", words, positions, 4);
    const char *interpunct_words[] = {"서울", "부산"};
    const size_t interpunct_positions[] = {0, 1};
    check_preset(worker, "서울ㆍ부산", interpunct_words, interpunct_positions, 2);
  }
  const char *math_words[] = {"foo", "bar"};
  const size_t math_positions[] = {0, 1};
  check_preset(worker, "×foo÷bar", math_words, math_positions, 2);
  CHECK(ob_lindera_worker_destroy(worker, &error) == OB_LINDERA_OK);
}

int main(int argc, char **argv)
{
  if (argc != 3) {
    fprintf(stderr, "usage: %s IPADIC_DIRECTORY KO_DIC_DIRECTORY\n", argv[0]);
    return EXIT_FAILURE;
  }
  ObLinderaSegmenter *segmenter = NULL;
  CHECK(ob_lindera_segmenter_load(OB_LINDERA_JAPANESE, argv[1], &segmenter, &error)
        == OB_LINDERA_NOT_INITIALIZED);
  CHECK(ob_lindera_register_allocator(allocate, release, log_allocation_failure, &error)
        == OB_LINDERA_OK);
  CHECK(ob_lindera_register_allocator(allocate, release, log_allocation_failure, &error)
        == OB_LINDERA_ALREADY_INITIALIZED);
  fail_next_allocation = 1;
  check_language(OB_LINDERA_JAPANESE, argv[1], "東京");
  check_language(OB_LINDERA_KOREAN, argv[2], "서울");
  CHECK(ob_lindera_segmenter_load(OB_LINDERA_KOREAN, argv[1], &segmenter, &error)
        == OB_LINDERA_DICTIONARY_ERROR);
  CHECK(!segmenter && error.message[0]);
  CHECK(!fail_next_allocation && frees > 0 && !retries_reported);
  CHECK(ob_lindera_worker_destroy(NULL, NULL) == OB_LINDERA_OK);
  CHECK(ob_lindera_segmenter_destroy(NULL, NULL) == OB_LINDERA_OK);
  return EXIT_SUCCESS;
}
