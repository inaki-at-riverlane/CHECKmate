#ifndef CHECKMATE_TOOLS_CHECKMATE_PATTERN_H
#define CHECKMATE_TOOLS_CHECKMATE_PATTERN_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/Regex.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace CHECKmate {

/// The half-open column range [Start, End) of a match within a line.
struct MatchRange {
  size_t Start;
  size_t End;
};

/// Values of the string variables defined so far, by name.
using VariableTable = llvm::StringMap<std::string>;

/// A compilation error, located at \p Loc within the pattern text.
struct PatternError {
  std::string Message;
  llvm::StringRef Loc;
};

/// A compiled check pattern.
///
/// The textual syntax mirrors FileCheck:
///  - `{{regex}}` holds a POSIX extended regular expression.
///  - `[[NAME:regex]]` matches regex and defines the string variable NAME with
///    the matched text.
///  - `[[NAME]]` matches the value of NAME. If NAME is defined earlier in the
///    same pattern, this is a back-reference; otherwise it is the value from a
///    previous match.
///  - Everything else is matched literally. Runs of horizontal whitespace
///    match one or more spaces/tabs in the input, which is what FileCheck's
///    whitespace canonicalization amounts to.
class Pattern {
public:
  /// Compiles \p Text.
  static std::optional<Pattern> compile(llvm::StringRef Text,
                                        PatternError &Error);

  /// The result of a successful match.
  struct Match {
    MatchRange Range;
    /// The variables defined by the pattern, with their new values.
    std::vector<std::pair<llvm::StringRef, std::string>> Defs;
  };

  /// Returns the first match of the pattern in \p Line, substituting the
  /// variables used from previous matches with their values in \p Vars. Every
  /// such variable must be defined; see findUndefinedVariable().
  std::optional<Match> match(llvm::StringRef Line,
                             const VariableTable &Vars) const;

  /// A position in a list of lines: line index and column.
  struct Position {
    size_t Line;
    size_t Col;
  };

  /// Searches \p Lines for the first match that starts at or after \p From
  /// and ends at or before \p To (or the end of the input). Returns the line
  /// index and the match, with its range relative to the whole line. Same
  /// requirements as match().
  std::optional<std::pair<size_t, Match>>
  findFirst(llvm::ArrayRef<llvm::StringRef> Lines, Position From,
            std::optional<Position> To, const VariableTable &Vars) const;

  /// Returns the first variable used from a previous match that has no value
  /// in \p Vars. The result points into the pattern text.
  std::optional<llvm::StringRef>
  findUndefinedVariable(const VariableTable &Vars) const;

  /// A regex for this pattern that does not depend on the values of
  /// variables; see buildRelaxedRegex().
  struct RelaxedRegex {
    llvm::Regex Re;
    /// The capture group of each variable definition.
    llvm::StringMap<unsigned> DefGroups;
    /// The capture group of the first use of each variable used from a
    /// previous match.
    llvm::StringMap<unsigned> UseGroups;
  };

  /// Builds a regex where each variable used from a previous match is
  /// replaced by the regex \p GetUseRegex returns for it, which must be
  /// wrapped in a capture group. Returns std::nullopt if the result is not a
  /// valid regex.
  std::optional<RelaxedRegex> buildRelaxedRegex(
      llvm::function_ref<std::string(llvm::StringRef Name)> GetUseRegex) const;

  /// Returns true if \p Line could possibly match. This is a cheap filter
  /// that never rejects a line that match() would accept.
  bool mayMatch(llvm::StringRef Line) const {
    return Line.contains(RequiredLiteral);
  }

  /// The pattern text as written in the check file.
  llvm::StringRef getText() const { return Text; }

  /// The literal parts of the pattern, with every `{{...}}` and `[[...]]`
  /// block replaced by a space. Used to measure how similar the pattern is to
  /// an input line.
  llvm::StringRef getLiteralText() const { return LiteralText; }

  /// Guesses the value variable \p Name, defined by this pattern, would take
  /// in \p Line, even if the pattern as a whole does not match. The definition
  /// is matched together with the literal text right after it, or else right
  /// before it.
  std::optional<std::string> guessDefinitionValue(llvm::StringRef Name,
                                                  llvm::StringRef Line) const;

  /// The variables this pattern defines, with their regexes, in order.
  std::vector<std::pair<llvm::StringRef, llvm::StringRef>>
  getDefinitions() const;

  /// The variables this pattern uses from previous matches, in order.
  std::vector<llvm::StringRef> getExternalUses() const;

private:
  struct Piece {
    enum KindTy { Literal, Regex, VarDef, VarUse } Kind;
    /// Literal text, regex, or variable name.
    llvm::StringRef Text;
    /// For VarDef, the regex of the definition.
    llvm::StringRef DefRegex;
  };

  /// Builds the regex. Uses of variables not defined earlier in this pattern
  /// are replaced by GetUseRegex(Name). Returns, through \p DefGroups, the
  /// capture group of each definition and, through \p UseGroups, the group
  /// starting each such use (assuming GetUseRegex wraps it in a group).
  llvm::Expected<std::string>
  buildRegex(llvm::function_ref<std::string(llvm::StringRef)> GetUseRegex,
             llvm::StringMap<unsigned> *DefGroups = nullptr,
             llvm::StringMap<unsigned> *UseGroups = nullptr) const;

  /// Calls \p Fn with the regex to use for \p Vars and its definition groups.
  template <typename FnT>
  auto withRegex(const VariableTable &Vars, FnT Fn) const;

  std::optional<Match> matchWith(const llvm::Regex &Re,
                                 const llvm::StringMap<unsigned> &Groups,
                                 llvm::StringRef Line) const;

  llvm::StringRef Text;
  std::vector<Piece> Pieces;
  /// The compiled regex, if the pattern uses no variable from a previous
  /// match. Otherwise it is built at match time.
  std::optional<llvm::Regex> StaticRe;
  llvm::StringMap<unsigned> StaticDefGroups;
  std::string LiteralText;
  /// The longest whitespace-free literal chunk; every match contains it.
  std::string RequiredLiteral;
};

} // namespace CHECKmate

#endif // CHECKMATE_TOOLS_CHECKMATE_PATTERN_H
