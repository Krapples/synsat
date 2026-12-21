#include "drup_check.hpp"

#include <iostream>
#include <sstream>
#include <string>
#include <vector>

int main() {
  const std::vector<std::vector<int>> cnf{
      {1, 2}, {1, -2}, {-1, 2}, {-1, -2}, {1, 2, 3}};

  const auto valid = synsat::check_drup(cnf, std::string("1 0\n0\n"));
  if (!valid.ok || !valid.refuted) {
    std::cerr << "valid DRUP refutation rejected: " << valid.message << '\n';
    return 1;
  }

  // This deletion names no live clause. With a deliberately constant hash,
  // hash-only deletion can erase the final unrelated clause and retain the
  // first clause. That lets the next, non-RUP unit pass. Exact equality must
  // leave the database unchanged and reject the corrupted trace.
  const auto corrupted = synsat::check_drup(
      cnf, std::string("d 1 2 0\n1 0\n0\n"));
  if (corrupted.ok && corrupted.refuted) {
    std::cerr << "non-RUP trace accepted after colliding deletion\n";
    return 1;
  }
  if (corrupted.failed_lemma != 1) {
    std::cerr << "corrupted DRUP did not fail at its first addition\n";
    return 1;
  }

  // DRUP deletion of an absent clause is a no-op, even when its hash collides
  // with live clauses.
  const auto absent = synsat::check_drup(
      cnf, std::string("d 99 0\n1 0\n0\n"));
  if (!absent.ok || !absent.refuted || absent.deletions != 0) {
    std::cerr << "absent deletion changed the live clause database: "
              << absent.message << '\n';
    return 1;
  }

  const auto malformed_deletion = synsat::check_drup(cnf, std::string("d\n"));
  if (malformed_deletion.ok) {
    std::cerr << "unterminated deletion line was accepted\n";
    return 1;
  }

  const std::vector<std::vector<int>> contradictory_units{{1}, {-1}};
  std::istringstream streamed_comment("1\nc comment inside a wrapped clause\n0\n0\n");
  const auto streamed = synsat::check_drup(contradictory_units, streamed_comment);
  if (!streamed.ok || !streamed.refuted) {
    std::cerr << "stream parser rejected a valid multiline proof with a comment: "
              << streamed.message << '\n';
    return 1;
  }
  return 0;
}
