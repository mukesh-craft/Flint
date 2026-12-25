// flint_bpe.h - byte-level BPE tokenizer trainer (Batch 8 follow-up).
//
// Trains merges from a corpus file by streaming it line by line
// (the corpus is never resident), then exports GPT-2-style
// vocab.json + merges.txt (and optionally an HF tokenizer.json).
// Byte-level initialization (256 byte tokens, GPT-2
// bytes-to-unicode rendering) means any byte sequence is encodable
// with no unknown-token policy. Training is deterministic: pair
// selection is highest frequency, ties broken by lexicographic
// token-byte order, and no hash iteration order can leak into the
// output (verified byte-identical across runs by the data gate).
// Special tokens are matched longest-first, act as hard boundaries
// and receive the first vocab ids. Output files are written only
// after training completes; on failure they are removed.
#ifndef FLINT_BPE_H
#define FLINT_BPE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int64_t vocab_size;       // specials + 256 + merges_done
    int64_t merges_done;
    uint64_t words_seen;      // pre-tokens emitted (incl. skipped-long)
    uint64_t distinct_words;
    uint64_t skipped_long;    // pre-tokens over max_word_bytes, skipped
} KxBpeTrainStats;

// Train and export. Returns 1 on success, 0 on failure (reason in
// kx_data_last_error()). Caps: max_merges >= 0; min_frequency >= 1;
// max_distinct_words <= 0 selects the default (2,000,000). Specials
// may be NULL (no special tokens). tokenizer_json_path may be NULL.
// Specials must be non-empty and contain no newline (matching is
// per line). stats_out may be NULL.
int kx_bpe_train(const char* corpus_path,
                 const char* vocab_path,
                 const char* merges_path,
                 const char* tokenizer_json_path,
                 int64_t max_merges,
                 int64_t min_frequency,
                 int64_t max_distinct_words,
                 const char* const* specials,
                 int64_t n_specials,
                 KxBpeTrainStats* stats_out);

// Flint-callable form: single default special <|endoftext|>,
// no tokenizer.json export. Returns 1 on success, 0 on failure.
int64_t kx_bpe_train_default(const char* corpus_path,
                             const char* vocab_path,
                             const char* merges_path,
                             int64_t max_merges,
                             int64_t min_frequency);

#ifdef __cplusplus
}
#endif
#endif // FLINT_BPE_H
