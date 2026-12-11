#ifndef CHECKMATE_TOOLS_CHECKMATE_MATCHER_H
#define CHECKMATE_TOOLS_CHECKMATE_MATCHER_H

#include "CheckFile.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"

#include <vector>

namespace CHECKmate {

/// The input being checked, split into lines.
///
/// Matching is line-oriented: every pattern matches within a single input
/// line. This keeps a 1:1 relation between check lines and input lines, which
/// is the relation we need to later rewrite check lines from new output.
///
/// Like in FileCheck, an input that ends with a newline has an empty line
/// after it, which CHECK-EMPTY can match.
class InputFile {
public:
  explicit InputFile(llvm::StringRef Buffer);

  llvm::ArrayRef<llvm::StringRef> getLines() const { return Lines; }
  llvm::StringRef getBuffer() const { return Buffer; }

private:
  llvm::StringRef Buffer;
  std::vector<llvm::StringRef> Lines;
};

/// A position in the input: 0-based line index and column within the line.
struct InputPos {
  size_t Line = 0;
  size_t Col = 0;
};

enum class MatchStatus {
  /// The check matched where it was expected. For CHECK-NOT: the pattern was
  /// not found where it is excluded.
  Matched,
  /// The pattern was not found in the remaining input.
  NotFound,
  /// CHECK-NEXT: the pattern was found on the same line as the previous match.
  SameLine,
  /// CHECK-NEXT: the pattern was found, but not on the line after the previous
  /// match.
  NotNextLine,
  /// CHECK-NOT: the pattern was found where it is excluded.
  Excluded,
  /// The pattern uses a variable that has not been defined.
  UndefinedVariable,
  /// The check was not attempted because an earlier check failed.
  Skipped,
};

/// The outcome of matching a single check.
struct CheckResult {
  MatchStatus Status = MatchStatus::Skipped;
  /// Where the search for this check began.
  InputPos SearchStart;
  /// Where the pattern was found. Valid for every status but NotFound,
  /// UndefinedVariable and Skipped (and Matched, for CHECK-NOT).
  size_t Line = 0;
  MatchRange Range{0, 0};
  /// For CHECK-COUNT-<n>, which of the n matches (1-based) the status is
  /// about: the failing one for NotFound.
  unsigned MatchedCount = 1;
  /// For UndefinedVariable, the use of the variable in the pattern text.
  llvm::StringRef UndefinedVariable;
  /// For failures, the values of the variables the pattern uses from previous
  /// matches.
  std::vector<std::pair<llvm::StringRef, std::string>> UsedValues;

  bool isFailure() const {
    return Status != MatchStatus::Matched && Status != MatchStatus::Skipped;
  }
};

/// Matches \p Checks in order against \p Input. Returns one result per check.
///
/// Matching stops at the first failing check; the checks after it are
/// reported as Skipped. CHECK-NOTs are resolved when the next positive check
/// matches (or at the end of the input), against the text in between.
std::vector<CheckResult> matchChecks(llvm::ArrayRef<Check> Checks,
                                     const InputFile &Input);

} // namespace CHECKmate

#endif // CHECKMATE_TOOLS_CHECKMATE_MATCHER_H
