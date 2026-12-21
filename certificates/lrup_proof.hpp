#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iosfwd>
#include <iterator>
#include <limits>
#include <memory>
#include <stdexcept>
#include <vector>

namespace synsat {

// Positive references are one-based input clause ordinals. Negative
// references are minus the one-based ordinal of a proof addition.
using LrupReference = std::int64_t;

struct LrupStep {
  std::vector<int> literals;
  std::vector<LrupReference> hints;
  LrupReference deletion = 0;
};

// An append-only LRUP step sequence stored in the binary cube-package step
// encoding: 'a', literals, 0, hints, 0 for an addition and 'd', reference for
// a deletion, each integer a LEB128 varint in binary LRAT's sign encoding.
// A std::vector<LrupStep> costs about 3.5x the encoded size (64-bit hints and
// two allocations per step): a 1.6 GB package held 5.9 GB in the solver and
// 8.3 GB in the lrat_isa adapter, and freeing its 11 million steps took 7 s.
// Steps never straddle chunks, so chunks can be written out as they are.
// Iteration decodes into one reused LrupStep, so a reference from *it is
// valid only until the iterator advances.
class LrupLog {
 public:
  LrupLog() = default;
  LrupLog(std::initializer_list<LrupStep> steps);
  LrupLog(const LrupLog& other);
  LrupLog& operator=(const LrupLog& other);
  LrupLog(LrupLog&&) noexcept = default;
  LrupLog& operator=(LrupLog&&) noexcept = default;
  static LrupLog from_steps(const std::vector<LrupStep>& steps);

  void push_back(const LrupStep& step);
  template <typename Literals, typename Hints>
  void add(const Literals& literals, const Hints& hints) {
    std::size_t count = 0;
    for (auto it = std::begin(literals); it != std::end(literals); ++it) ++count;
    for (auto it = std::begin(hints); it != std::end(hints); ++it) ++count;
    char* out = reserve_step(count);
    *out++ = 'a';
    // A zero would end the list early and misframe every later step.
    for (auto literal : literals) {
      if (literal == 0) throw std::invalid_argument("zero literal in LRUP step");
      out = put(out, static_cast<std::int64_t>(literal));
    }
    *out++ = 0;
    for (auto hint : hints) {
      if (hint == 0) throw std::invalid_argument("zero hint in LRUP step");
      out = put(out, static_cast<std::int64_t>(hint));
    }
    *out++ = 0;
    finish_step(out, false);
  }
  void add_deletion(LrupReference reference);

  std::size_t size() const { return steps_; }
  bool empty() const { return steps_ == 0; }
  std::size_t additions() const { return additions_; }
  bool last_is_deletion() const { return last_is_deletion_; }
  std::size_t encoded_bytes() const;
  // The encoded steps, in order (for writing a binary package directly).
  std::size_t chunk_count() const { return chunks_.size(); }
  const char* chunk_data(std::size_t chunk) const { return chunks_[chunk].data.get(); }
  std::size_t chunk_size(std::size_t chunk) const { return chunks_[chunk].size; }
  std::vector<LrupStep> to_steps() const;
  void clear();

  class const_iterator {
   public:
    using iterator_category = std::input_iterator_tag;
    using value_type = LrupStep;
    using difference_type = std::ptrdiff_t;
    using pointer = const LrupStep*;
    using reference = const LrupStep&;
    const_iterator() = default;
    reference operator*() const { return step_; }
    pointer operator->() const { return &step_; }
    const_iterator& operator++() { decode(); return *this; }
    bool operator==(const const_iterator& other) const {
      return chunk_ == other.chunk_ && offset_ == other.offset_;
    }
    bool operator!=(const const_iterator& other) const { return !(*this == other); }

   private:
    friend class LrupLog;
    const_iterator(const LrupLog* log, std::size_t chunk) : log_(log), chunk_(chunk) {}
    void decode();
    const LrupLog* log_ = nullptr;
    std::size_t chunk_ = 0;
    std::size_t offset_ = 0;  // just past the decoded step (0 at end)
    std::size_t next_ = 0;
    LrupStep step_;
  };
  const_iterator begin() const;
  const_iterator end() const { return const_iterator(this, chunks_.size()); }

 private:
  static char* put(char* out, std::int64_t value) {
    if (value == std::numeric_limits<std::int64_t>::min())
      throw std::overflow_error("LRUP integer is too large for binary encoding");
    std::uint64_t encoded = value >= 0 ? static_cast<std::uint64_t>(value) * 2
                                       : static_cast<std::uint64_t>(-(value + 1)) * 2 + 3;
    while (encoded >= 128) {
      *out++ = static_cast<char>(128 | (encoded & 127));
      encoded >>= 7;
    }
    *out++ = static_cast<char>(encoded);
    return out;
  }
  // Room for one step with `integers` literals and hints (at most 10 bytes
  // each, plus the tag and terminators); returns where to write it.
  char* reserve_step(std::size_t integers);
  void finish_step(char* end, bool deletion);

  struct Chunk {
    std::unique_ptr<char[]> data;
    std::size_t size = 0;
    std::size_t capacity = 0;
  };
  std::vector<Chunk> chunks_;
  std::size_t steps_ = 0;
  std::size_t additions_ = 0;
  bool last_is_deletion_ = false;
};

bool operator==(const LrupLog& a, const LrupLog& b);

void write_lrup_steps(std::ostream& output, std::size_t input_clauses,
                      const std::vector<LrupStep>& steps);
void write_lrup_steps(std::ostream& output, std::size_t input_clauses, const LrupLog& steps);

}  // namespace synsat
