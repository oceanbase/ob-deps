#ifndef OB_LINDERA_H
#define OB_LINDERA_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ObLinderaSegmenter ObLinderaSegmenter;
typedef struct ObLinderaWorker ObLinderaWorker;

enum {
  OB_LINDERA_OK = 0,
  OB_LINDERA_INVALID_ARGUMENT = 1,
  OB_LINDERA_NOT_INITIALIZED = 2,
  OB_LINDERA_ALREADY_INITIALIZED = 3,
  OB_LINDERA_IO_ERROR = 4,
  OB_LINDERA_DICTIONARY_ERROR = 5,
  OB_LINDERA_ANALYSIS_ERROR = 6,
  OB_LINDERA_PANIC = 7
};

enum {
  OB_LINDERA_JAPANESE = 1,
  OB_LINDERA_KOREAN = 2
};

enum { OB_LINDERA_NONE = 0 };
enum { OB_LINDERA_MODE_NORMAL = 0, OB_LINDERA_MODE_DECOMPOSE = 1 };
enum { OB_LINDERA_DECOMPOUND_DISCARD = 1 };
enum { OB_LINDERA_SURFACE = 0, OB_LINDERA_BASE_FORM = 1, OB_LINDERA_READING = 2 };

/* The segmenter supplies the language. Zero initialization selects NORMAL mode,
 * SURFACE output and no filters. Language-specific filters require the matching dictionary. */
typedef struct {
  int32_t normalize_cjk_width;  /* 0 or 1 */
  int32_t mode;                 /* MODE_NORMAL or MODE_DECOMPOSE */
  int32_t discard_punctuation;  /* NONE, JAPANESE or KOREAN */
  int32_t decompound_mode;      /* NONE or DECOMPOUND_DISCARD (Korean) */
  int32_t stop_tags;            /* NONE, JAPANESE or KOREAN */
  int32_t output_form;          /* SURFACE, BASE_FORM (Japanese) or READING */
  int32_t stop_words;           /* NONE or JAPANESE */
  int32_t katakana_stem;        /* 0 or 1 (Japanese) */
} ObLinderaWorkerOptions;

typedef struct {
  char message[256];
} ObLinderaError;

typedef struct {
  size_t offset;    /* Byte offset into ObLinderaResult.text. */
  size_t length;    /* UTF-8 byte length. */
  size_t position;  /* Zero-based absolute token position. */
} ObLinderaToken;

typedef struct {
  const uint8_t *text;
  size_t text_length;
  const ObLinderaToken *tokens;
  size_t count;
} ObLinderaResult;

typedef void *(*ObLinderaAllocFn)(size_t size, size_t alignment);
typedef void (*ObLinderaFreeFn)(void *allocation);
typedef void (*ObLinderaAllocFailureFn)(size_t size, size_t alignment);

/* Register once before loading a dictionary. All callbacks must be thread-safe,
 * remain valid for the process lifetime, and never throw or re-enter the bridge.
 * alloc returns aligned storage or NULL. The bridge retries every 10 ms and calls
 * on_failure every 10 s of continuous failure on the allocating thread.
 * Each API accepts an optional caller-owned error buffer. */
int32_t ob_lindera_register_allocator(ObLinderaAllocFn alloc, ObLinderaFreeFn free_fn,
                                     ObLinderaAllocFailureFn on_failure, ObLinderaError *error);

/* path is a NUL-terminated UTF-8 directory: IPADIC for JAPANESE, ko-dic for KOREAN.
 * On error, *out is NULL. */
int32_t ob_lindera_segmenter_load(int32_t language, const char *path,
                                 ObLinderaSegmenter **out, ObLinderaError *error);

/* Multiple callers may create workers from the same segmenter concurrently,
 * each retaining its dictionary. On error, *out is NULL.
 * NULL or invalid options return OB_LINDERA_INVALID_ARGUMENT. */
int32_t ob_lindera_worker_create(const ObLinderaSegmenter *segmenter,
                                const ObLinderaWorkerOptions *options,
                                ObLinderaWorker **out, ObLinderaError *error);

/* Use a worker exclusively. input may be NULL when length is zero.
 * The worker owns the result until its next tokenize call (including failure)
 * or destruction. Input and output storage must not overlap prior results.
 * On error, *out is empty. After PANIC, destroy and recreate this worker. */
int32_t ob_lindera_tokenize(ObLinderaWorker *worker, const uint8_t *input, size_t length,
                           ObLinderaResult *out, ObLinderaError *error);

/* Destroy each handle once, after all calls using that handle finish. NULL is accepted. */
int32_t ob_lindera_worker_destroy(ObLinderaWorker *worker, ObLinderaError *error);
int32_t ob_lindera_segmenter_destroy(ObLinderaSegmenter *segmenter, ObLinderaError *error);

#ifdef __cplusplus
}
#endif

#endif
