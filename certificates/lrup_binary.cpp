#include "lrup_binary.hpp"

#include <charconv>
#include <cstdint>
#include <istream>
#include <limits>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace synsat {
namespace {

std::uint64_t encode_integer(std::int64_t value) {
  if (value >= 0) return static_cast<std::uint64_t>(value) * 2;
  const std::uint64_t magnitude = static_cast<std::uint64_t>(-(value + 1)) + 1;
  if (magnitude > (std::numeric_limits<std::uint64_t>::max() - 1) / 2)
    throw std::runtime_error("LRUP integer is too large for binary encoding");
  return magnitude * 2 + 1;
}

void append_varint(std::vector<char>& buffer, std::int64_t value) {
  std::uint64_t encoded = encode_integer(value);
  while (encoded >= 128) {
    buffer.push_back(static_cast<char>(128 | (encoded & 127)));
    encoded >>= 7;
  }
  buffer.push_back(static_cast<char>(encoded));
}

bool next_token(std::string_view& fields, std::string_view& result) {
  const auto start = fields.find_first_not_of(" \t\r");
  if (start == std::string_view::npos) {
    fields = {};
    result = {};
    return false;
  }
  fields.remove_prefix(start);
  const auto end = fields.find_first_of(" \t\r");
  result = fields.substr(0, end);
  fields.remove_prefix(end == std::string_view::npos ? fields.size() : end);
  return true;
}

bool parse_integer(std::string_view token, std::int64_t& result) {
  if (token.empty()) return false;
  const auto parsed = std::from_chars(token.data(), token.data() + token.size(), result);
  return parsed.ec == std::errc{} && parsed.ptr == token.data() + token.size();
}

void flush(std::vector<char>& buffer, std::ostream& output) {
  if (buffer.empty()) return;
  output.write(buffer.data(), static_cast<std::streamsize>(buffer.size()));
  if (!output) throw std::runtime_error("failed writing binary LRUP output");
  buffer.clear();
}

std::uint64_t clause_id(std::size_t input_clauses, LrupReference reference) {
  if (reference >= 0) return static_cast<std::uint64_t>(reference);
  return static_cast<std::uint64_t>(input_clauses) +
         static_cast<std::uint64_t>(-(reference + 1)) + 1;
}

}  // namespace

void convert_lrup_to_binary(std::istream& input, std::ostream& output) {
  constexpr std::size_t kBufferBytes = 65536;
  std::vector<char> buffer;
  buffer.reserve(kBufferBytes + 16);
  std::string line;
  std::size_t line_number = 0;

  while (std::getline(input, line)) {
    ++line_number;
    std::string_view fields(line);
    std::string_view token;
    if (!next_token(fields, token)) continue;
    if (token == "c") continue;

    std::int64_t id = 0;
    if (!parse_integer(token, id) || id <= 0)
      throw std::runtime_error("invalid LRUP clause ID on line " + std::to_string(line_number));

    std::string_view second;
    const bool has_second = next_token(fields, second);
    const bool deletion = has_second && second == "d";
    if (deletion) {
      buffer.push_back('d');
      bool found_zero = false;
      while (next_token(fields, token)) {
        std::int64_t value = 0;
        if (!parse_integer(token, value) || value < 0)
          throw std::runtime_error("invalid LRUP deletion ID on line " + std::to_string(line_number));
        append_varint(buffer, value);
        if (value == 0) {
          found_zero = true;
          break;
        }
      }
      if (!found_zero || next_token(fields, token))
        throw std::runtime_error("malformed LRUP deletion on line " + std::to_string(line_number));
    } else {
      buffer.push_back('a');
      append_varint(buffer, id);
      bool found_clause_end = false;
      bool found_hint_end = false;
      // 'second' is the first literal, unless the line is malformed/empty.
      std::string_view current = has_second ? second : std::string_view{};
      while (true) {
        if (current.empty()) {
          if (!next_token(fields, current)) break;
        }
        std::int64_t value = 0;
        if (!parse_integer(current, value))
          throw std::runtime_error("invalid LRUP literal or hint on line " + std::to_string(line_number));
        append_varint(buffer, value);
        if (value == 0) {
          if (!found_clause_end) found_clause_end = true;
          else {
            found_hint_end = true;
            break;
          }
        }
        current = {};
      }
      if (!found_clause_end || !found_hint_end || next_token(fields, token))
        throw std::runtime_error("malformed LRUP addition on line " + std::to_string(line_number));
    }

    if (buffer.size() >= kBufferBytes) flush(buffer, output);
  }
  if (input.bad()) throw std::runtime_error("failed reading ASCII LRUP input");
  flush(buffer, output);
}

namespace {

template <typename Steps>
void write_lrup_binary_steps_impl(std::ostream& output, std::size_t input_clauses,
                                  const Steps& steps) {
  if (input_clauses > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max()))
    throw std::runtime_error("too many input clauses for binary LRUP IDs");
  constexpr std::size_t kBufferBytes = 65536;
  std::vector<char> buffer;
  buffer.reserve(kBufferBytes + 32);
  std::uint64_t last_id = static_cast<std::uint64_t>(input_clauses);
  for (const auto& step : steps) {
    if (step.deletion != 0) {
      buffer.push_back('d');
      const auto deleted = clause_id(input_clauses, step.deletion);
      if (deleted > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
        throw std::runtime_error("LRUP deletion ID is too large for binary encoding");
      append_varint(buffer, static_cast<std::int64_t>(deleted));
      append_varint(buffer, 0);
    } else {
      if (last_id == static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
        throw std::runtime_error("LRUP addition ID is too large for binary encoding");
      buffer.push_back('a');
      append_varint(buffer, static_cast<std::int64_t>(++last_id));
      for (int literal : step.literals) {
        if (literal == 0) throw std::invalid_argument("zero literal in LRUP step");
        append_varint(buffer, literal);
      }
      append_varint(buffer, 0);
      for (const auto hint : step.hints) {
        if (hint == 0) throw std::invalid_argument("zero hint in LRUP step");
        const auto id = clause_id(input_clauses, hint);
        if (id > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
          throw std::runtime_error("LRUP hint ID is too large for binary encoding");
        append_varint(buffer, static_cast<std::int64_t>(id));
      }
      append_varint(buffer, 0);
    }
    if (buffer.size() >= kBufferBytes) flush(buffer, output);
  }
  flush(buffer, output);
}

}  // namespace

void write_lrup_binary_steps(std::ostream& output, std::size_t input_clauses,
                             const std::vector<LrupStep>& steps) {
  write_lrup_binary_steps_impl(output, input_clauses, steps);
}

void write_lrup_binary_steps(std::ostream& output, std::size_t input_clauses,
                             const LrupLog& steps) {
  write_lrup_binary_steps_impl(output, input_clauses, steps);
}

}  // namespace synsat
