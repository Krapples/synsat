#include "lrup_proof.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace synsat {
namespace {

// Chunks start small (most logs in tests and short solves are tiny) and grow
// to kMaxChunk; a step larger than that gets a chunk of its own.
constexpr std::size_t kFirstChunk = std::size_t{1} << 12;
constexpr std::size_t kMaxChunk = std::size_t{1} << 22;

std::uint64_t get_unsigned(const char* data, std::size_t size, std::size_t& at) {
  std::uint64_t value = 0;
  for (int shift = 0;; shift += 7) {
    if (at >= size) throw std::runtime_error("truncated LRUP log integer");
    const auto byte = static_cast<unsigned char>(data[at++]);
    // Mirrors BinaryReader::unsigned_value: at most 10 bytes, checked before
    // shifting so shift never reaches 64.
    if (shift >= 63 && !(shift == 63 && byte <= 1))
      throw std::overflow_error("LRUP log integer overflows");
    value |= static_cast<std::uint64_t>(byte & 127) << shift;
    if (byte < 128) return value;
  }
}

std::int64_t get_signed(const char* data, std::size_t size, std::size_t& at) {
  const std::uint64_t encoded = get_unsigned(data, size, at);
  const auto magnitude = static_cast<std::int64_t>(encoded >> 1);
  return (encoded & 1) ? -magnitude : magnitude;
}

}  // namespace

LrupLog::LrupLog(std::initializer_list<LrupStep> steps) {
  for (const auto& step : steps) push_back(step);
}

LrupLog LrupLog::from_steps(const std::vector<LrupStep>& steps) {
  LrupLog log;
  for (const auto& step : steps) log.push_back(step);
  return log;
}

LrupLog::LrupLog(const LrupLog& other)
    : steps_(other.steps_), additions_(other.additions_),
      last_is_deletion_(other.last_is_deletion_) {
  chunks_.reserve(other.chunks_.size());
  for (const auto& chunk : other.chunks_) {
    auto& copy = chunks_.emplace_back();
    copy.data = std::make_unique<char[]>(chunk.size);
    if (chunk.size) std::memcpy(copy.data.get(), chunk.data.get(), chunk.size);
    copy.size = copy.capacity = chunk.size;
  }
}

LrupLog& LrupLog::operator=(const LrupLog& other) {
  if (this != &other) *this = LrupLog(other);
  return *this;
}

void LrupLog::push_back(const LrupStep& step) {
  if (step.deletion != 0) {
    if (!step.literals.empty() || !step.hints.empty())
      throw std::invalid_argument("LRUP deletion carries literals or hints");
    add_deletion(step.deletion);
  } else {
    add(step.literals, step.hints);
  }
}

void LrupLog::add_deletion(LrupReference reference) {
  if (reference == 0) throw std::invalid_argument("invalid zero LRUP deletion reference");
  char* out = reserve_step(1);
  *out++ = 'd';
  out = put(out, reference);
  finish_step(out, true);
}

char* LrupLog::reserve_step(std::size_t integers) {
  const std::size_t need = 3 + 10 * integers;
  if (chunks_.empty() || chunks_.back().capacity - chunks_.back().size < need) {
    const std::size_t previous = chunks_.empty() ? 0 : chunks_.back().capacity;
    const std::size_t capacity =
        std::max(need, std::min(kMaxChunk, std::max(kFirstChunk, previous * 2)));
    auto& chunk = chunks_.emplace_back();
    chunk.data = std::make_unique_for_overwrite<char[]>(capacity);
    chunk.capacity = capacity;
  }
  return chunks_.back().data.get() + chunks_.back().size;
}

void LrupLog::finish_step(char* end, bool deletion) {
  auto& chunk = chunks_.back();
  chunk.size = static_cast<std::size_t>(end - chunk.data.get());
  ++steps_;
  if (!deletion) ++additions_;
  last_is_deletion_ = deletion;
}

std::size_t LrupLog::encoded_bytes() const {
  std::size_t bytes = 0;
  for (const auto& chunk : chunks_) bytes += chunk.size;
  return bytes;
}

std::vector<LrupStep> LrupLog::to_steps() const {
  std::vector<LrupStep> steps;
  steps.reserve(steps_);
  for (const auto& step : *this) steps.push_back(step);
  return steps;
}

void LrupLog::clear() {
  chunks_.clear();
  steps_ = additions_ = 0;
  last_is_deletion_ = false;
}

LrupLog::const_iterator LrupLog::begin() const {
  const_iterator it(this, 0);
  it.decode();
  return it;
}

void LrupLog::const_iterator::decode() {
  // Advance to the chunk holding the next step; at the end, compare equal to end().
  while (chunk_ < log_->chunks_.size() && next_ >= log_->chunks_[chunk_].size) {
    ++chunk_;
    next_ = 0;
  }
  if (chunk_ == log_->chunks_.size()) {
    offset_ = 0;
    return;
  }
  const char* data = log_->chunks_[chunk_].data.get();
  const std::size_t chunk_size = log_->chunks_[chunk_].size;
  std::size_t at = next_;
  step_.literals.clear();
  step_.hints.clear();
  step_.deletion = 0;
  if (data[at++] == 'd') {
    step_.deletion = get_signed(data, chunk_size, at);
  } else {
    while (true) {
      const std::int64_t literal = get_signed(data, chunk_size, at);
      if (literal == 0) break;
      step_.literals.push_back(static_cast<int>(literal));
    }
    while (true) {
      const std::int64_t hint = get_signed(data, chunk_size, at);
      if (hint == 0) break;
      step_.hints.push_back(hint);
    }
  }
  next_ = at;
  offset_ = at;
}

bool operator==(const LrupLog& a, const LrupLog& b) {
  if (a.size() != b.size()) return false;
  auto x = a.begin();
  auto y = b.begin();
  for (; x != a.end(); ++x, ++y)
    if (x->literals != y->literals || x->hints != y->hints || x->deletion != y->deletion)
      return false;
  return true;
}

}  // namespace synsat
