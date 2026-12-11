#ifndef CHECKMATE_TOOLS_CHECKMATE_CHECKFILE_H
#define CHECKMATE_TOOLS_CHECKMATE_CHECKFILE_H

#include "Pattern.h"

#include "llvm/ADT/StringRef.h"
#include "llvm/Support/SMLoc.h"

#include <vector>

namespace llvm {
class SourceMgr;
} // namespace llvm

namespace CHECKmate {

enum class CheckKind {
  Plain, // CHECK:       the pattern, anywhere after the previous match.
  Next,  // CHECK-NEXT:  the pattern, on the line after the previous match.
  Empty, // CHECK-EMPTY: an empty line, right after the previous match's line.
  Not,   // CHECK-NOT:   not the pattern, between the surrounding matches.
  Label, // CHECK-LABEL: the pattern, which splits the input into sections.
  Dag,   // CHECK-DAG:   the pattern, in any order with adjacent CHECK-DAGs.
};

/// Returns true for the kinds that match something in the input, i.e. all
/// but CHECK-NOT.
inline bool isPositive(CheckKind Kind) { return Kind != CheckKind::Not; }

/// Returns the directive suffix for \p Kind, e.g. "-NEXT" (or "" for Plain).
llvm::StringRef getCheckKindSuffix(CheckKind Kind);

/// A single directive found in the check file.
///
/// Besides the compiled pattern, it records where the directive lives in the
/// check file. This is what will let us rewrite the directive in place when
/// updating check lines.
struct Check {
  CheckKind Kind;
  /// The prefix used by this directive, e.g. "CHECK".
  llvm::StringRef Prefix;
  /// The whole line of the check file containing the directive.
  llvm::StringRef Line;
  /// 1-based line number of the directive in the check file.
  unsigned LineNo;
  /// Points at the start of the prefix in the check file.
  llvm::SMLoc DirectiveLoc;
  /// The pattern text, trimmed. Diagnostics point at it, like in FileCheck.
  /// Empty for CHECK-EMPTY.
  llvm::StringRef PatternText;
  /// The compiled pattern. For CHECK-EMPTY it matches an empty line.
  Pattern Pat;
  /// For CHECK-COUNT-<n>, n: the pattern must match n times in a row, each
  /// match after the previous one. 0 for any other directive. Like in
  /// FileCheck, CHECK-COUNT-<n> is a CHECK in every other respect.
  unsigned Count = 0;

  /// Returns the directive name used in diagnostics, e.g. "CHECK-NEXT". Like
  /// in FileCheck, it is "CHECK-COUNT" for CHECK-COUNT-<n>, unless n is 1.
  std::string getName() const;

  /// Column of the prefix within Line.
  size_t getPrefixCol() const {
    return DirectiveLoc.getPointer() - Line.data();
  }
  /// Column just past the ':' of the directive within Line.
  size_t getColonEndCol() const {
    return Line.find(':', getPrefixCol() + Prefix.size()) + 1;
  }
  /// Column of the pattern text within Line.
  size_t getPatternCol() const { return PatternText.data() - Line.data(); }
};

/// Parses every directive in the check file registered in \p SM with buffer
/// id \p BufferID. Errors are reported through \p SM.
///
/// Returns false if any error was found.
bool parseCheckFile(llvm::SourceMgr &SM, unsigned BufferID,
                    llvm::StringRef Prefix, std::vector<Check> &Checks);

} // namespace CHECKmate

#endif // CHECKMATE_TOOLS_CHECKMATE_CHECKFILE_H
