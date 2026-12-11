#ifndef CHECKMATE_TOOLS_CHECKMATE_UPDATE_H
#define CHECKMATE_TOOLS_CHECKMATE_UPDATE_H

#include "CheckFile.h"
#include "Matcher.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"

#include <string>
#include <vector>

namespace CHECKmate {

/// How the updater paired a check with a line of the new input.
enum class AlignKind {
  /// The check is not paired with any line; it will be deleted.
  None,
  /// The pattern matches the line; the check is kept verbatim.
  Exact,
  /// The pattern does not match, but its literal text is similar enough to
  /// the line; the check is rewritten from the line.
  Fuzzy,
  /// Neither of the above. The check sits at the edge of a block whose
  /// neighbour is paired, and it is assumed to describe the line next to that
  /// neighbour. The check is rewritten from the line.
  Positional,
};

struct Alignment {
  AlignKind Kind = AlignKind::None;
  /// 0-based input line. Only meaningful if Kind != None.
  size_t Line = 0;
  /// The number of input lines, from Line on, that the check describes. Only
  /// a CHECK-COUNT describes more than one.
  size_t Span = 1;
  /// For a CHECK-COUNT, the count of the updated check.
  unsigned Count = 0;

  /// The line after the last one the check describes.
  size_t getEnd() const { return Line + Span; }
};

/// Minimum similarity, in percent, for a Fuzzy alignment. Similarity is the
/// Dice coefficient of the token multisets of the pattern literal text and the
/// input line.
constexpr unsigned FuzzyThreshold = 50;

/// Returns the similarity, in percent, between \p A and \p B.
unsigned computeSimilarity(llvm::StringRef A, llvm::StringRef B);

/// Pairs every check with at most one input line (or a run of them, for a
/// CHECK-COUNT). Pairings are strictly increasing in both checks and lines,
/// except that a CHECK-COUNT may start on the line of the check before it.
std::vector<Alignment> alignChecks(llvm::ArrayRef<Check> Checks,
                                   const InputFile &Input);

/// Returns a pattern that matches \p Line literally.
std::string makePatternForLine(llvm::StringRef Line);

/// Rewrites the check file \p CheckBuffer, whose directives are \p Checks, so
/// that its checks describe \p Input. Lines of the check file that hold no
/// directive are preserved verbatim.
///
/// Fails if no check can be aligned with the input, or if the problem is too
/// large.
llvm::Expected<std::string> updateCheckFile(llvm::StringRef CheckBuffer,
                                            llvm::ArrayRef<Check> Checks,
                                            const InputFile &Input);

} // namespace CHECKmate

#endif // CHECKMATE_TOOLS_CHECKMATE_UPDATE_H
