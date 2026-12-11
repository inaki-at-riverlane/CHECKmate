#include "Update.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <tuple>

using namespace CHECKmate;
using namespace llvm;

//===----------------------------------------------------------------------===//
// Similarity
//===----------------------------------------------------------------------===//

static bool isHorizontalSpace(char C) { return C == ' ' || C == '\t'; }
static bool isBlank(StringRef Line) { return Line.trim(" \t").empty(); }
static bool isWordChar(char C) { return isAlnum(C) || C == '_'; }

/// Splits \p S into words (runs of alphanumerics and '_') and single
/// punctuation characters, and returns them sorted.
static std::vector<StringRef> tokenize(StringRef S) {
  std::vector<StringRef> Tokens;
  for (size_t I = 0; I < S.size();) {
    if (isSpace(S[I])) {
      ++I;
      continue;
    }
    size_t J = I + 1;
    if (isWordChar(S[I]))
      while (J < S.size() && isWordChar(S[J]))
        ++J;
    Tokens.push_back(S.slice(I, J));
    I = J;
  }
  llvm::sort(Tokens);
  return Tokens;
}

/// Dice coefficient, in percent, of two sorted token multisets. The tokens
/// are either strings or interned ids: ids are ordered like the token strings
/// they stand for, so the merge compares the same way either way.
template <typename TokenT>
static unsigned similarity(ArrayRef<TokenT> A, ArrayRef<TokenT> B) {
  if (A.empty() || B.empty())
    return 0;
  size_t Common = 0;
  for (size_t I = 0, J = 0; I < A.size() && J < B.size();) {
    if (A[I] == B[J]) {
      ++Common;
      ++I;
      ++J;
    } else if (A[I] < B[J]) {
      ++I;
    } else {
      ++J;
    }
  }
  return 200 * Common / (A.size() + B.size());
}

unsigned CHECKmate::computeSimilarity(StringRef A, StringRef B) {
  return similarity<StringRef>(tokenize(A), tokenize(B));
}

//===----------------------------------------------------------------------===//
// Alignment
//===----------------------------------------------------------------------===//

namespace {

/// An exact pairing outweighs any number of fuzzy pairings that it could be
/// traded for in practice (fuzzy pairings score below 100).
constexpr int ExactScore = 1000;
/// Each line a CHECK-COUNT describes after its first one: more than a fuzzy
/// pairing, so that the run is not broken by one, but less than an exact
/// pairing, so that no other check loses its line to the run.
constexpr int ExtendScore = 100;

/// Upper bound on the size of the (checks x lines) alignment table.
constexpr size_t MaxCells = size_t(1) << 26;

/// The positive checks (all but CHECK-NOT), which are the ones that describe
/// input lines. CHECK-NOTs are left alone by the updater.
using CheckRefs = ArrayRef<const Check *>;

/// Returns the groups of checks: a CHECK or CHECK-LABEL followed by its
/// CHECK-NEXTs and CHECK-EMPTYs. Each group describes a contiguous block of
/// input lines. CHECK-DAGs belong to no group, and end the one before them: a
/// CHECK-NEXT after a CHECK-DAG starts a group of its own.
std::vector<std::pair<size_t, size_t>> getGroups(CheckRefs Checks) {
  std::vector<std::pair<size_t, size_t>> Groups;
  bool InGroup = false;
  for (size_t I = 0; I < Checks.size(); ++I) {
    CheckKind Kind = Checks[I]->Kind;
    if (Kind == CheckKind::Dag) {
      InGroup = false;
      continue;
    }
    if (Kind == CheckKind::Plain || Kind == CheckKind::Label || !InGroup)
      Groups.push_back({I, I + 1});
    else
      Groups.back().second = I + 1;
    InGroup = true;
  }
  return Groups;
}

/// Returns the runs of adjacent CHECK-DAGs, which match in any order.
std::vector<std::pair<size_t, size_t>> getDagRuns(CheckRefs Checks) {
  std::vector<std::pair<size_t, size_t>> Runs;
  for (size_t I = 0; I < Checks.size(); ++I) {
    if (Checks[I]->Kind != CheckKind::Dag)
      continue;
    if (!Runs.empty() && Runs.back().second == I)
      Runs.back().second = I + 1;
    else
      Runs.push_back({I, I + 1});
  }
  return Runs;
}

using RelaxedRegexes = std::vector<std::optional<Pattern::RelaxedRegex>>;

/// Whether a check matches a line must not depend on which lines the previous
/// checks were paired with, so uses of variables defined by previous checks are
/// relaxed to the regex of the latest definition (or ".*"). Whether the values
/// actually agree is up to the final verification.
RelaxedRegexes buildRelaxedRegexes(CheckRefs Checks) {
  RelaxedRegexes Result;
  StringMap<std::string> DefRegexes;
  for (const Check *C : Checks) {
    Result.push_back(C->Pat.buildRelaxedRegex([&](StringRef Name) {
      auto It = DefRegexes.find(Name);
      return "(" + (It == DefRegexes.end() ? ".*" : It->second) + ")";
    }));
    for (auto [Name, Regex] : C->Pat.getDefinitions())
      DefRegexes[Name] = Regex.str();
  }
  return Result;
}

class Aligner {
public:
  Aligner(CheckRefs Checks, ArrayRef<StringRef> Lines,
          const RelaxedRegexes &Relaxed)
      : Checks(Checks), Lines(Lines), Relaxed(Relaxed) {
    for (StringRef L : Lines)
      IsBlank.push_back(isBlank(L));

    // Tokenize the literal text of every check and every line once.
    std::vector<std::vector<StringRef>> CheckTokens, LineTokens;
    for (const Check *C : Checks)
      CheckTokens.push_back(tokenize(C->Pat.getLiteralText()));
    for (StringRef L : Lines)
      LineTokens.push_back(tokenize(L));

    // Intern the tokens into ids in lexicographic order of the token
    // strings. The sorted id arrays compare like the sorted token arrays,
    // so the similarity merge compares integers instead of strings.
    std::vector<StringRef> Universe;
    for (const auto &Toks : CheckTokens)
      Universe.insert(Universe.end(), Toks.begin(), Toks.end());
    for (const auto &Toks : LineTokens)
      Universe.insert(Universe.end(), Toks.begin(), Toks.end());
    llvm::sort(Universe);
    Universe.erase(std::unique(Universe.begin(), Universe.end()),
                   Universe.end());
    auto Intern = [&](const std::vector<StringRef> &Toks) {
      std::vector<uint32_t> Ids;
      Ids.reserve(Toks.size());
      for (StringRef Token : Toks)
        // The token is in the universe, so the lower bound finds it.
        Ids.push_back(
            uint32_t(std::lower_bound(Universe.begin(), Universe.end(), Token) -
                     Universe.begin()));
      return Ids;
    };
    for (auto &Toks : CheckTokens)
      CheckIds.push_back(Intern(Toks));
    for (auto &Toks : LineTokens)
      LineIds.push_back(Intern(Toks));
  }

  /// Scores pairing check \p I with line \p J. A score of 0 means the pairing
  /// is not allowed.
  std::pair<int, AlignKind> score(size_t I, size_t J) const {
    // CHECK-DAGs are paired apart, since their order does not matter.
    if (Checks[I]->Kind == CheckKind::Dag)
      return {0, AlignKind::None};
    return scoreAny(I, J);
  }

  /// Like score(), for any check.
  std::pair<int, AlignKind> scoreAny(size_t I, size_t J) const {
    StringRef Line = Lines[J];
    // Empty lines are for CHECK-EMPTY only; whitespace-only lines for nobody.
    if (Checks[I]->Kind == CheckKind::Empty)
      return Line.empty() ? std::make_pair(ExactScore, AlignKind::Exact)
                          : std::make_pair(0, AlignKind::None);
    if (IsBlank[J])
      return {0, AlignKind::None};
    const Pattern &P = Checks[I]->Pat;
    if (P.mayMatch(Line) && Relaxed[I] && Relaxed[I]->Re.match(Line))
      return {ExactScore, AlignKind::Exact};
    // Reaching the 50% threshold needs as many common tokens as a quarter of
    // the two token counts added up, and there are never more common tokens
    // than the smaller count, so a side more than three times the other is
    // below it without merging.
    ArrayRef<uint32_t> CheckToks = CheckIds[I], LineToks = LineIds[J];
    if (std::max(CheckToks.size(), LineToks.size()) >
        3 * std::min(CheckToks.size(), LineToks.size()))
      return {0, AlignKind::None};
    unsigned Sim = similarity(CheckToks, LineToks);
    if (Sim >= FuzzyThreshold)
      return {static_cast<int>(std::min(Sim, 99u)), AlignKind::Fuzzy};
    return {0, AlignKind::None};
  }

  std::vector<Alignment> run() const;

private:
  bool isCount(size_t I) const { return Checks[I]->Count != 0; }
  /// Returns the line of the \p N-th match of check \p I from column
  /// \p FromCol of line \p FromLine on, before line \p Bound, if any. Like in
  /// FileCheck, each match starts where the previous one ends, possibly on
  /// the same line.
  std::optional<size_t> findNthMatch(size_t I, size_t FromLine, size_t FromCol,
                                     size_t Bound, unsigned N) const;
  /// Decides how many lines each paired CHECK-COUNT describes, and its count.
  void setCountSpans(std::vector<Alignment> &Result) const;
  /// Returns the lines strictly between the paired checks around the
  /// CHECK-DAG run [Begin, End), ignoring other CHECK-DAGs.
  std::pair<size_t, size_t> getDagRegion(ArrayRef<Alignment> Result,
                                         size_t Begin, size_t End) const;
  /// Pairs the CHECK-DAGs that match a line exactly, and marks their lines as
  /// taken.
  void pairDagsExactly(std::vector<Alignment> &Result,
                       std::vector<bool> &Taken) const;
  /// Pairs the other CHECK-DAGs with the most similar free lines.
  void pairDagsFuzzily(std::vector<Alignment> &Result,
                       std::vector<bool> &Taken) const;

  CheckRefs Checks;
  ArrayRef<StringRef> Lines;
  /// Whether each line is empty or whitespace-only, computed once.
  std::vector<char> IsBlank;
  /// The tokens of each check's literal text and of each line, sorted,
  /// interned into ids in lexicographic order of the token strings.
  std::vector<std::vector<uint32_t>> CheckIds, LineIds;
  const RelaxedRegexes &Relaxed;
};

} // namespace

std::vector<Alignment> Aligner::run() const {
  size_t N = Checks.size(), M = Lines.size();
  std::vector<Alignment> Result(N);

  // Best[I][J] is the best total score aligning checks [I, N) with lines
  // [J, M). Computing it from the end lets the reconstruction below walk
  // forwards and pick, among equally good alignments, the one that pairs each
  // check with the earliest line. That mimics how the matcher searches.
  size_t Width = M + 1;
  std::vector<int> Best((N + 1) * Width, 0);
  auto At = [&](size_t I, size_t J) -> int & { return Best[I * Width + J]; };
  // A CHECK-COUNT that matches a line exactly may describe the lines right
  // after it too, as long as it matches them exactly. Cont[I][J] is like
  // Best[I][J], for a CHECK-COUNT I that describes the lines up to J.
  std::vector<size_t> ContRow(N);
  size_t NumCounts = 0;
  for (size_t I = 0; I < N; ++I)
    if (isCount(I))
      ContRow[I] = NumCounts++;
  std::vector<int> ContTable(NumCounts * Width, 0);
  auto Cont = [&](size_t I, size_t J) -> int & {
    return ContTable[ContRow[I] * Width + J];
  };
  // Scores check I at line J, and the best total after that.
  auto Pair = [&](size_t I, size_t J) {
    auto [S, Kind] = score(I, J);
    bool Extends = isCount(I) && Kind == AlignKind::Exact;
    return std::make_tuple(S, Kind, Extends,
                           S + (Extends ? Cont(I, J + 1) : At(I + 1, J + 1)));
  };
  // Scores check I describing line J too, and the best total after that.
  auto Extend = [&](size_t I, size_t J) -> std::optional<int> {
    if (score(I, J).second != AlignKind::Exact)
      return std::nullopt;
    return ExtendScore + Cont(I, J + 1);
  };
  for (size_t I = N; I-- > 0;) {
    for (size_t J = M; J-- > 0;) {
      auto [S, Kind, Extends, Total] = Pair(I, J);
      if (isCount(I))
        // Pair has already scored (I, J); Extend would score it again.
        Cont(I, J) = std::max(At(I + 1, J), Kind == AlignKind::Exact
                                                ? ExtendScore + Cont(I, J + 1)
                                                : 0);
      int B = std::max(At(I + 1, J), At(I, J + 1));
      if (S)
        B = std::max(B, Total);
      At(I, J) = B;
    }
  }

  for (size_t I = 0, J = 0; I < N && J < M;) {
    auto [S, Kind, Extends, Total] = Pair(I, J);
    if (S && Total == At(I, J)) {
      Result[I] = Alignment{Kind, J};
      ++J;
      // A CHECK-COUNT describes as many lines as it can.
      for (; Extends && J < M && Extend(I, J) == Cont(I, J); ++J)
        ++Result[I].Span;
      ++I;
    } else if (At(I, J + 1) == At(I, J)) {
      ++J;
    } else {
      ++I;
    }
  }

  setCountSpans(Result);

  // A fuzzy pairing can be a coincidence: "- 1" is similar enough to
  // "- pqid0: 1", which may be a hundred lines away from the previous match,
  // and every line in between would get a new check. So a fuzzy pairing may
  // bring at most as many new lines into its group as the group has checks;
  // only exact pairings are trusted with more. The lines in between that the
  // unpaired checks in between take positionally (below) are not new. A
  // dropped check is paired positionally instead, which keeps the size of the
  // group.
  for (auto [Begin, End] : getGroups(Checks)) {
    std::optional<size_t> Prev;
    for (size_t I = Begin; I < End; ++I) {
      if (Result[I].Kind == AlignKind::None)
        continue;
      if (Prev && Result[I].Kind == AlignKind::Fuzzy &&
          Result[I].Line - Result[*Prev].getEnd() >=
              I - *Prev + (End - Begin)) {
        Result[I] = Alignment{};
        continue;
      }
      Prev = I;
    }
  }

  // CHECK-DAGs that still match keep their lines, which nothing else can take.
  std::vector<bool> Taken(M, false);
  pairDagsExactly(Result, Taken);
  auto IsFree = [&](size_t L) { return !IsBlank[L] && !Taken[L]; };

  // Unpaired checks at the edges of a group are assumed to describe the lines
  // right next to the paired ones, as long as those lines are free.
  std::vector<size_t> NextPaired(N + 1, M);
  for (size_t I = N; I-- > 0;)
    NextPaired[I] =
        Result[I].Kind != AlignKind::None ? Result[I].Line : NextPaired[I + 1];
  std::optional<size_t> PrevPaired;
  for (auto [Begin, End] : getGroups(Checks)) {
    std::optional<size_t> First, Last;
    for (size_t I = Begin; I < End; ++I) {
      if (Result[I].Kind == AlignKind::None)
        continue;
      if (!First)
        First = I;
      Last = I;
    }

    if (First) {
      // Unpaired checks between two paired ones are assumed to describe the
      // free lines in between, in order: the lines were changed in place.
      // This keeps their checks where they are, which matters when checks
      // are interleaved with code. Leftover lines are new and get new checks.
      size_t NextFree = Result[*First].getEnd();
      for (size_t I = *First + 1; I < *Last; ++I) {
        if (Result[I].Kind != AlignKind::None) {
          NextFree = Result[I].getEnd();
          continue;
        }
        // An unpaired CHECK-EMPTY would have paired with any empty line.
        if (Checks[I]->Kind == CheckKind::Empty)
          continue;
        size_t Limit = Result[I].Line;
        for (size_t J = I + 1; J <= *Last; ++J)
          if (Result[J].Kind != AlignKind::None) {
            Limit = Result[J].Line;
            break;
          }
        while (NextFree < Limit && !IsFree(NextFree))
          ++NextFree;
        if (NextFree < Limit)
          Result[I] = Alignment{AlignKind::Positional, NextFree++};
      }

      for (size_t I = *First, L = Result[I].Line; I > Begin; --I) {
        if (L == 0 || (PrevPaired && L - 1 <= *PrevPaired) || !IsFree(L - 1))
          break;
        Result[I - 1] = Alignment{AlignKind::Positional, --L};
      }
      for (size_t I = *Last, L = Result[I].getEnd() - 1; I + 1 < End; ++I) {
        if (L + 1 >= NextPaired[End] || !IsFree(L + 1))
          break;
        Result[I + 1] = Alignment{AlignKind::Positional, ++L};
      }
    }

    for (size_t I = Begin; I < End; ++I)
      if (Result[I].Kind != AlignKind::None)
        PrevPaired = Result[I].getEnd() - 1;
  }

  pairDagsFuzzily(Result, Taken);

  // A CHECK-COUNT paired positionally describes its line only.
  for (size_t I = 0; I < N; ++I)
    if (isCount(I) && Result[I].Kind != AlignKind::None && !Result[I].Count)
      Result[I].Count = Result[I].Span;
  return Result;
}

std::optional<size_t> Aligner::findNthMatch(size_t I, size_t FromLine,
                                            size_t FromCol, size_t Bound,
                                            unsigned N) const {
  if (!Relaxed[I])
    return std::nullopt;
  size_t L = FromLine, Col = FromCol;
  for (unsigned K = 0; L < Bound;) {
    SmallVector<StringRef> M;
    StringRef Rest = Lines[L].drop_front(Col);
    if (!Relaxed[I]->Re.match(Rest, &M)) {
      ++L;
      Col = 0;
      continue;
    }
    if (++K == N)
      return L;
    Col = M[0].data() + M[0].size() - Lines[L].data();
  }
  return std::nullopt;
}

void Aligner::setCountSpans(std::vector<Alignment> &Result) const {
  size_t N = Checks.size();
  // Where the search for the next check starts, like in FileCheck: after the
  // match of the previous check, on its line if it matched exactly.
  size_t LoLine = 0, LoCol = 0;
  for (size_t I = 0; I < N; ++I) {
    Alignment &A = Result[I];
    if (A.Kind == AlignKind::None && !isCount(I))
      continue;
    size_t Bound = Lines.size();
    for (size_t J = I + 1; J < N; ++J)
      if (Result[J].Kind != AlignKind::None) {
        Bound = Result[J].Line;
        break;
      }

    std::optional<size_t> First;
    if (isCount(I) && A.Kind != AlignKind::Fuzzy)
      First = findNthMatch(I, LoLine, LoCol, Bound, 1);
    if (First) {
      // Like in FileCheck, a CHECK-COUNT starts at its first match from where
      // the previous check left off, which may be on the line of the previous
      // check. If it still matches as many times as it says before the next
      // paired check, it is kept as it is, like any exact pairing. Its matches
      // need not be on consecutive lines: the lines in between stay
      // unchecked, as before. Unless the run of lines it matches is longer
      // and a CHECK-NEXT follows: then the count changed, and the CHECK-NEXT
      // is still meant to follow the run. Otherwise, it describes the run.
      unsigned Old = Checks[I]->Count;
      bool Followed = I + 1 < N && (Checks[I + 1]->Kind == CheckKind::Next ||
                                    Checks[I + 1]->Kind == CheckKind::Empty);
      size_t Run = 1;
      while (*First + Run < Bound &&
             scoreAny(I, *First + Run).second == AlignKind::Exact)
        ++Run;
      std::optional<size_t> Last = findNthMatch(I, LoLine, LoCol, Bound, Old);
      if (Last && !(Run > Old && Followed))
        A = Alignment{AlignKind::Exact, *First, *Last - *First + 1, Old};
      else
        A = Alignment{AlignKind::Exact, *First, Run,
                      static_cast<unsigned>(Run)};
    } else if (A.Kind == AlignKind::None) {
      continue;
    } else if (isCount(I)) {
      // A rewritten CHECK-COUNT describes the run of lines equal to its line.
      while (A.getEnd() < Bound && Lines[A.getEnd()] == Lines[A.Line])
        ++A.Span;
      A.Count = A.Span;
    }

    LoLine = A.getEnd();
    LoCol = 0;
    SmallVector<StringRef> M;
    if (A.Kind == AlignKind::Exact && !isCount(I) &&
        Checks[I]->Kind != CheckKind::Empty && Relaxed[I] &&
        Relaxed[I]->Re.match(Lines[A.Line], &M)) {
      LoLine = A.Line;
      LoCol = M[0].data() + M[0].size() - Lines[A.Line].data();
    }
  }
}

std::pair<size_t, size_t> Aligner::getDagRegion(ArrayRef<Alignment> Result,
                                                size_t Begin,
                                                size_t End) const {
  size_t Lo = 0, Hi = Lines.size();
  for (size_t I = 0; I < Begin; ++I)
    if (Result[I].Kind != AlignKind::None && Checks[I]->Kind != CheckKind::Dag)
      Lo = std::max(Lo, Result[I].getEnd());
  for (size_t I = End; I < Checks.size(); ++I)
    if (Result[I].Kind != AlignKind::None &&
        Checks[I]->Kind != CheckKind::Dag) {
      Hi = Result[I].Line;
      break;
    }
  return {Lo, std::max(Lo, Hi)};
}

void Aligner::pairDagsExactly(std::vector<Alignment> &Result,
                              std::vector<bool> &Taken) const {
  for (auto [Begin, End] : getDagRuns(Checks)) {
    auto [Lo, Hi] = getDagRegion(Result, Begin, End);
    // Like in FileCheck, each CHECK-DAG takes its first match that does not
    // overlap the match of another CHECK-DAG of the run, so several may share
    // a line, but not the same text.
    std::map<size_t, std::vector<MatchRange>> RunMatches;
    for (size_t I = Begin; I < End; ++I) {
      if (!Relaxed[I])
        continue;
      for (size_t J = Lo; J < Hi && Result[I].Kind == AlignKind::None; ++J) {
        if (scoreAny(I, J).second != AlignKind::Exact)
          continue;
        std::vector<MatchRange> &Ranges = RunMatches[J];
        StringRef Line = Lines[J];
        for (size_t Pos = 0; Pos <= Line.size();) {
          SmallVector<StringRef> M;
          if (!Relaxed[I]->Re.match(Line.drop_front(Pos), &M))
            break;
          size_t Start = M[0].data() - Line.data();
          MatchRange R{Start, Start + M[0].size()};
          auto It =
              find_if(Ranges, [&](MatchRange O) { return R.Start < O.End; });
          if (It != Ranges.end() && It->Start < R.End) {
            Pos = It->End;
            continue;
          }
          Ranges.insert(It, R);
          Result[I] = Alignment{AlignKind::Exact, J};
          Taken[J] = true;
          break;
        }
      }
    }
  }
}

void Aligner::pairDagsFuzzily(std::vector<Alignment> &Result,
                              std::vector<bool> &Taken) const {
  for (auto [Begin, End] : getDagRuns(Checks)) {
    auto [Lo, Hi] = getDagRegion(Result, Begin, End);
    // Most similar pairs first; ties go to the earliest check and line.
    std::vector<std::tuple<int, size_t, size_t>> Candidates;
    for (size_t I = Begin; I < End; ++I)
      if (Result[I].Kind == AlignKind::None)
        for (size_t J = Lo; J < Hi; ++J)
          if (!Taken[J] && !IsBlank[J])
            if (auto [S, Kind] = scoreAny(I, J); Kind == AlignKind::Fuzzy)
              Candidates.push_back({-S, I, J});
    llvm::sort(Candidates);
    for (auto [S, I, J] : Candidates) {
      if (Result[I].Kind != AlignKind::None || Taken[J])
        continue;
      Result[I] = Alignment{AlignKind::Fuzzy, J};
      Taken[J] = true;
    }
  }
}

static std::vector<const Check *> getPositiveChecks(ArrayRef<Check> Checks) {
  std::vector<const Check *> Positives;
  for (const Check &C : Checks)
    if (isPositive(C.Kind))
      Positives.push_back(&C);
  return Positives;
}

std::vector<Alignment> CHECKmate::alignChecks(ArrayRef<Check> Checks,
                                              const InputFile &Input) {
  std::vector<const Check *> Positives = getPositiveChecks(Checks);
  RelaxedRegexes Relaxed = buildRelaxedRegexes(Positives);
  std::vector<Alignment> PositiveAlign =
      Aligner(Positives, Input.getLines(), Relaxed).run();
  std::vector<Alignment> Result(Checks.size());
  for (size_t I = 0; I < Positives.size(); ++I)
    Result[Positives[I] - Checks.data()] = PositiveAlign[I];
  return Result;
}

//===----------------------------------------------------------------------===//
// Rewriting
//===----------------------------------------------------------------------===//

/// Returns a pattern that matches \p Text literally.
static std::string escapeLiteral(StringRef Text) {
  std::string Out;
  for (size_t I = 0; I < Text.size();) {
    StringRef Rest = Text.drop_front(I);
    // "{{" would start a regex and "[[" a variable, so both must be spelled
    // through a regex.
    if (Rest.starts_with("{{")) {
      Out += "{{\\{\\{}}";
      I += 2;
    } else if (Rest.starts_with("[[")) {
      Out += "{{\\[\\[}}";
      I += 2;
    } else {
      Out += Text[I++];
    }
  }
  return Out;
}

std::string CHECKmate::makePatternForLine(StringRef Line) {
  return escapeLiteral(Line.trim(" \t"));
}

namespace {
/// A variable to put back into a regenerated pattern.
struct VariableValue {
  StringRef Name;
  /// For definitions, the regex; empty for uses.
  StringRef DefRegex;
  bool IsDef;
  std::string Value;
};
} // namespace

/// Returns the first occurrence of \p Value in \p Text at or after \p From
/// that does not split a word, e.g. "%x" is not found in "%x2".
static size_t findWholeValue(StringRef Text, StringRef Value, size_t From) {
  for (size_t Pos = Text.find(Value, From); Pos != StringRef::npos;
       Pos = Text.find(Value, Pos + 1)) {
    size_t End = Pos + Value.size();
    bool SplitsBefore =
        Pos > 0 && isWordChar(Text[Pos - 1]) && isWordChar(Value.front());
    bool SplitsAfter =
        End < Text.size() && isWordChar(Text[End]) && isWordChar(Value.back());
    if (!SplitsBefore && !SplitsAfter)
      return Pos;
  }
  return StringRef::npos;
}

/// Regenerates a pattern from \p Line, turning values of variables back into
/// variables: the first occurrence of the value of each definition becomes
/// `[[NAME:regex]]` (if the regex matches the whole value), and every other
/// occurrence of the value of a used variable becomes `[[NAME]]`. Falls back
/// to the plain literal line if the result would not match the line.
static std::string makeTemplatedPattern(StringRef Line,
                                        ArrayRef<VariableValue> Variables,
                                        const VariableTable &Vars) {
  StringRef Text = Line.trim(" \t");

  struct Span {
    size_t Begin, End;
    std::string Replacement;
  };
  std::vector<Span> Spans;
  auto IsFree = [&](size_t Begin, size_t End) {
    return none_of(
        Spans, [&](const Span &S) { return Begin < S.End && S.Begin < End; });
  };

  for (const VariableValue &V : Variables) {
    if (V.Value.empty())
      continue;
    if (V.IsDef) {
      Regex Whole("^(" + V.DefRegex.str() + ")$");
      if (!Whole.isValid() || !Whole.match(V.Value))
        continue;
    }
    for (size_t Pos = findWholeValue(Text, V.Value, 0); Pos != StringRef::npos;
         Pos = findWholeValue(Text, V.Value, Pos + V.Value.size())) {
      size_t End = Pos + V.Value.size();
      if (!IsFree(Pos, End))
        continue;
      Spans.push_back({Pos, End,
                       V.IsDef ? ("[[" + V.Name + ":" + V.DefRegex + "]]").str()
                               : ("[[" + V.Name + "]]").str()});
      if (V.IsDef)
        break;
    }
  }

  std::string Literal = escapeLiteral(Text);
  if (Spans.empty())
    return Literal;

  llvm::sort(Spans,
             [](const Span &A, const Span &B) { return A.Begin < B.Begin; });
  std::string Out;
  size_t Prev = 0;
  for (const Span &S : Spans) {
    Out += escapeLiteral(Text.slice(Prev, S.Begin));
    Out += S.Replacement;
    Prev = S.End;
  }
  Out += escapeLiteral(Text.drop_front(Prev));

  // Be conservative: keep the variables only if the result still matches.
  PatternError Error;
  std::optional<Pattern> P = Pattern::compile(Out, Error);
  if (!P || P->findUndefinedVariable(Vars) || !P->match(Text, Vars))
    return Literal;
  return Out;
}

/// Computes the new pattern of every check that is rewritten (fuzzy or
/// positional pairing).
///
/// The values of variables are taken from the relaxed matches of the checks
/// that are kept. A rewritten check that defined a variable gets its
/// definition back if a later kept check uses the variable, since that tells
/// us the value to look for in the new line. Values of variables used by the
/// old pattern become uses again.
static std::vector<std::string>
computeNewPatterns(CheckRefs Checks, ArrayRef<StringRef> Lines,
                   ArrayRef<Alignment> Align, const RelaxedRegexes &Relaxed) {
  size_t N = Checks.size();

  // What the relaxed regex of each kept check captures for its variables.
  std::vector<StringMap<std::string>> DefValues(N), UseValues(N);
  for (size_t I = 0; I < N; ++I) {
    if (Align[I].Kind != AlignKind::Exact || !Relaxed[I])
      continue;
    SmallVector<StringRef> M;
    if (!Relaxed[I]->Re.match(Lines[Align[I].Line], &M))
      continue;
    for (const auto &G : Relaxed[I]->DefGroups)
      DefValues[I][G.getKey()] = M[G.getValue()].str();
    for (const auto &G : Relaxed[I]->UseGroups)
      UseValues[I][G.getKey()] = M[G.getValue()].str();
  }

  std::vector<std::string> NewPatterns(N);
  VariableTable Vars;
  for (size_t I = 0; I < N; ++I) {
    if (Align[I].Kind == AlignKind::None)
      continue;
    if (Align[I].Kind == AlignKind::Exact) {
      for (const auto &D : DefValues[I])
        Vars[D.getKey()] = D.getValue();
      continue;
    }

    std::vector<VariableValue> Variables;
    std::vector<std::pair<StringRef, StringRef>> Defs =
        Checks[I]->Pat.getDefinitions();
    for (const auto &Def : Defs) {
      StringRef Name = Def.first, DefRegex = Def.second;
      // The most reliable value is what the first later kept check that uses
      // the variable (before anything redefines it) captures for it.
      std::optional<std::string> Value;
      for (size_t J = I + 1; J < N; ++J) {
        if (Align[J].Kind == AlignKind::Exact && UseValues[J].count(Name)) {
          Value = UseValues[J][Name];
          break;
        }
        if (any_of(Checks[J]->Pat.getDefinitions(),
                   [&](auto D) { return D.first == Name; }))
          break;
      }
      // Otherwise, guess it from the text around the old definition.
      if (!Value)
        Value = Checks[I]->Pat.guessDefinitionValue(
            Name, Lines[Align[I].Line].trim(" \t"));
      if (Value)
        Variables.push_back({Name, DefRegex, true, *Value});
    }
    for (StringRef Name : Checks[I]->Pat.getExternalUses())
      if (Vars.count(Name) &&
          none_of(Defs, [&](auto D) { return D.first == Name; }))
        Variables.push_back({Name, {}, false, Vars.lookup(Name)});

    NewPatterns[I] =
        makeTemplatedPattern(Lines[Align[I].Line], Variables, Vars);
    for (const VariableValue &V : Variables)
      if (V.IsDef &&
          StringRef(NewPatterns[I]).contains(("[[" + V.Name + ":").str()))
        Vars[V.Name] = V.Value;
  }
  return NewPatterns;
}

static bool containsCode(StringRef S) { return any_of(S, isAlnum); }

/// Returns what goes before the prefix on a new check line modelled after
/// \p C, e.g. "; " or "  // ".
static std::string getLeader(const Check &C) {
  StringRef Before = C.Line.substr(0, C.getPrefixCol());
  if (!containsCode(Before))
    return Before.str();

  // The directive trails some code, e.g. "foo(); // CHECK: bar". Keep the
  // indentation and the comment marker, but not the code.
  StringRef Indent = Before.take_while(isHorizontalSpace);
  StringRef Trimmed = Before.rtrim(" \t");
  StringRef Space = Before.drop_front(Trimmed.size());
  StringRef Marker = Trimmed.substr(Trimmed.find_last_of(" \t") + 1);
  if (containsCode(Marker))
    return Indent.str();
  return (Indent + Marker + Space).str();
}

/// Returns the spacing between the ':' of \p C and its pattern.
static StringRef getSpacing(const Check &C) {
  return C.Line.slice(C.getColonEndCol(), C.getPatternCol());
}

static size_t getIndent(StringRef Line) {
  return Line.take_while(isHorizontalSpace).size();
}

/// Returns the line of \p C with its kind and, optionally, its pattern and the
/// spacing after the ':' replaced. A non-zero \p Count makes it a
/// CHECK-COUNT-<Count> (\p Kind must be Plain). Everything before the prefix
/// is preserved.
static std::string rewriteCheckLine(const Check &C, CheckKind Kind,
                                    std::optional<StringRef> NewPattern,
                                    std::optional<StringRef> NewSpacing,
                                    unsigned Count = 0) {
  std::string Directive =
      (C.Line.substr(0, C.getPrefixCol()) + C.Prefix +
       (Count ? "-COUNT-" + std::to_string(Count) : getCheckKindSuffix(Kind)) +
       ":")
          .str();
  if (Kind == CheckKind::Empty)
    return Directive;
  return Directive + NewSpacing.value_or(getSpacing(C)).str() +
         NewPattern.value_or(C.PatternText).str();
}

/// Some check files mirror the indentation of the input after the ':', e.g.
/// for YAML:
///
///   #      CHECK: windows:
///   # CHECK-NEXT:   - id: 0
///   # CHECK-NEXT:     alive: true
///
/// Returns the number of spaces after the ':' minus the indentation of the
/// input line, if the group [Begin, End) does that: the spacing of its checks
/// after the first is not all the same (it is in the common style that aligns
/// patterns, "CHECK:      foo" over "CHECK-NEXT: bar", and mirrors nothing),
/// and its exact pairings agree on the difference. The first check of the
/// group may be aligned that way while the rest mirror, so it only counts if
/// no other check paired exactly.
static std::optional<int> getMirroredIndentOffset(CheckRefs Checks,
                                                  ArrayRef<StringRef> Lines,
                                                  ArrayRef<Alignment> Align,
                                                  size_t Begin, size_t End) {
  auto IsSpaces = [](StringRef S) {
    return all_of(S, [](char Ch) { return Ch == ' '; });
  };
  auto GetOffset = [&](size_t I) {
    return int(getSpacing(*Checks[I]).size()) -
           int(getIndent(Lines[Align[I].Line]));
  };

  std::optional<int> Offset;
  std::optional<StringRef> PrevSpacing;
  bool Varies = false;
  for (size_t I = Begin + 1; I < End; ++I) {
    if (Checks[I]->Kind == CheckKind::Empty)
      continue;
    StringRef Spacing = getSpacing(*Checks[I]);
    if (!IsSpaces(Spacing))
      return std::nullopt;
    if (PrevSpacing && *PrevSpacing != Spacing)
      Varies = true;
    PrevSpacing = Spacing;
    if (Align[I].Kind != AlignKind::Exact)
      continue;
    if (Offset && *Offset != GetOffset(I))
      return std::nullopt;
    Offset = GetOffset(I);
  }
  if (!Varies)
    return std::nullopt;
  if (!Offset && Align[Begin].Kind == AlignKind::Exact &&
      IsSpaces(getSpacing(*Checks[Begin])))
    Offset = GetOffset(Begin);
  return Offset;
}

/// Returns what remains of the line of \p C once its directive is removed, or
/// std::nullopt if the whole line should go.
static std::optional<std::string> deleteCheckLine(const Check &C) {
  StringRef Before = C.Line.substr(0, C.getPrefixCol()).rtrim(" \t");
  if (!containsCode(Before))
    return std::nullopt;
  // Drop a trailing comment marker, e.g. "foo(); //" -> "foo();".
  size_t LastSpace = Before.find_last_of(" \t");
  if (LastSpace != StringRef::npos &&
      !containsCode(Before.drop_front(LastSpace + 1)))
    Before = Before.take_front(LastSpace).rtrim(" \t");
  return Before.str();
}

namespace {
struct LineEdit {
  bool Delete = false;
  std::optional<std::string> Replace;
  /// New check lines to insert before this line.
  std::vector<std::string> Before;
};
} // namespace

Expected<std::string> CHECKmate::updateCheckFile(StringRef CheckBuffer,
                                                 ArrayRef<Check> AllChecks,
                                                 const InputFile &Input) {
  ArrayRef<StringRef> Lines = Input.getLines();
  if ((AllChecks.size() + 1) * (Lines.size() + 1) > MaxCells)
    return createStringError("too many checks and input lines to update");

  // CHECK-NOTs express what must not be in the output, which cannot be
  // derived from the output: they are kept verbatim, where they are.
  std::vector<const Check *> Positives = getPositiveChecks(AllChecks);
  CheckRefs Checks = Positives;
  RelaxedRegexes Relaxed = buildRelaxedRegexes(Checks);
  std::vector<Alignment> Align = Aligner(Checks, Lines, Relaxed).run();
  if (none_of(Align, [](Alignment A) { return A.Kind != AlignKind::None; }))
    return createStringError("no check could be aligned with the input");

  std::vector<std::string> NewPatterns =
      computeNewPatterns(Checks, Lines, Align, Relaxed);

  // Split the check file into lines, remembering each line terminator.
  std::vector<std::pair<StringRef, StringRef>> RawLines;
  for (StringRef Rest = CheckBuffer; !Rest.empty();) {
    size_t NL = Rest.find('\n');
    StringRef Text = Rest.substr(0, NL);
    StringRef Term = NL == StringRef::npos ? "" : "\n";
    if (Text.consume_back("\r"))
      Term = NL == StringRef::npos ? "\r" : "\r\n";
    RawLines.push_back({Text, Term});
    Rest = NL == StringRef::npos ? StringRef() : Rest.drop_front(NL + 1);
  }

  std::vector<LineEdit> Edits(RawLines.size());
  auto EditFor = [&](size_t CI) -> LineEdit & {
    return Edits[Checks[CI]->LineNo - 1];
  };
  auto Delete = [&](size_t CI) {
    if (std::optional<std::string> Rest = deleteCheckLine(*Checks[CI]))
      EditFor(CI).Replace = std::move(*Rest);
    else
      EditFor(CI).Delete = true;
  };

  // CHECK-DAGs are rewritten from their lines, or deleted if they have none.
  // Lines no CHECK-DAG describes are left alone: the input around them is
  // not all meant to be checked.
  for (auto [Begin, End] : getDagRuns(Checks))
    for (size_t I = Begin; I < End; ++I) {
      if (Align[I].Kind == AlignKind::None)
        Delete(I);
      else if (Align[I].Kind != AlignKind::Exact)
        EditFor(I).Replace =
            rewriteCheckLine(*Checks[I], CheckKind::Dag,
                             StringRef(NewPatterns[I]), std::nullopt);
    }

  // The last line described by the previous group, if it has any.
  std::optional<size_t> PrevGroupEnd;
  for (auto [Begin, End] : getGroups(Checks)) {
    std::vector<size_t> Paired;
    for (size_t I = Begin; I < End; ++I)
      if (Align[I].Kind != AlignKind::None)
        Paired.push_back(I);
      else
        Delete(I);
    if (Paired.empty()) {
      PrevGroupEnd = std::nullopt;
      continue;
    }

    // The group now describes every line from its first to its last paired
    // line. Paired lines keep (or rewrite) their check; the rest get a new
    // check, CHECK-NEXT or CHECK-EMPTY for empty lines, inserted right before
    // the check of the next paired line (and modelled after it). When checks
    // are interleaved with code, that is where code producing the new line
    // would most likely have been added. Whitespace-only lines cannot be
    // described, so they are skipped and the group restarts with a CHECK.
    // Neither can an empty line at the start of a block, which is skipped too.
    // Spacing after the ':' for lines whose check is (re)written, if the group
    // mirrors the indentation of the input.
    std::optional<int> Offset =
        getMirroredIndentOffset(Checks, Lines, Align, Begin, End);
    auto SpacingFor = [&](StringRef Line) -> std::optional<std::string> {
      if (!Offset)
        return std::nullopt;
      return std::string(
          std::max(1, *Offset + static_cast<int>(getIndent(Line))), ' ');
    };

    size_t NextPaired = 0;
    // A group that starts with a CHECK-NEXT follows a CHECK-DAG, which it
    // stays relative to.
    bool Restart = Checks[Begin]->Kind != CheckKind::Next &&
                   Checks[Begin]->Kind != CheckKind::Empty;
    // A CHECK-COUNT that is gone matched no line between the previous group
    // and its CHECK-NEXT: the CHECK-NEXT now follows the previous group.
    if (Checks[Begin]->Count && Align[Begin].Kind == AlignKind::None &&
        PrevGroupEnd && Align[Paired.front()].Line == *PrevGroupEnd + 1 &&
        Checks[Begin - 1]->Kind != CheckKind::Dag &&
        (Checks[Paired.front()]->Kind == CheckKind::Next ||
         Checks[Paired.front()]->Kind == CheckKind::Empty))
      Restart = false;
    PrevGroupEnd = Align[Paired.back()].getEnd() - 1;
    for (size_t L = Align[Paired.front()].Line,
                E = Align[Paired.back()].getEnd() - 1;
         L <= E; ++L) {
      std::optional<size_t> CI;
      if (NextPaired < Paired.size() && Align[Paired[NextPaired]].Line == L) {
        CI = Paired[NextPaired++];
        // The lines a CHECK-COUNT describes after its first one.
        L += Align[*CI].Span - 1;
      }

      bool Empty = Lines[L].empty();
      if (isBlank(Lines[L]) && (!Empty || Restart)) {
        Restart = true;
        if (CI)
          Delete(*CI);
        continue;
      }
      CheckKind Kind = Restart ? CheckKind::Plain
                       : Empty ? CheckKind::Empty
                               : CheckKind::Next;
      Restart = false;
      // Labels stay labels, and counts stay counts.
      if (Kind == CheckKind::Plain && CI &&
          Checks[*CI]->Kind == CheckKind::Label)
        Kind = CheckKind::Label;
      unsigned Count = Kind == CheckKind::Plain && CI ? Align[*CI].Count : 0;

      if (!CI) {
        // The block ends with a paired line, so there is always a next one.
        size_t Next = Paired[NextPaired];
        const Check &N = *Checks[Next];
        std::string New = getLeader(N) + N.Prefix.str() +
                          getCheckKindSuffix(Kind).str() + ":";
        if (Kind != CheckKind::Empty)
          New +=
              SpacingFor(Lines[L]).value_or(" ") + makePatternForLine(Lines[L]);
        EditFor(Next).Before.push_back(std::move(New));
        continue;
      }

      // Exact pairings keep their check as written, but for its kind.
      std::optional<std::string> NewPattern, NewSpacing;
      if (Align[*CI].Kind != AlignKind::Exact) {
        NewPattern = NewPatterns[*CI];
        NewSpacing = SpacingFor(Lines[L]);
      }
      auto Opt = [](const std::optional<std::string> &S) {
        return S ? std::optional<StringRef>(*S) : std::nullopt;
      };
      if (NewPattern || Kind != Checks[*CI]->Kind ||
          Count != Checks[*CI]->Count)
        EditFor(*CI).Replace = rewriteCheckLine(
            *Checks[*CI], Kind, Opt(NewPattern), Opt(NewSpacing), Count);
    }
  }

  std::string Out;
  for (size_t I = 0; I < RawLines.size(); ++I) {
    auto [Text, Term] = RawLines[I];
    const LineEdit &E = Edits[I];
    StringRef NL = Term.empty() ? StringRef("\n") : Term;
    for (const std::string &New : E.Before)
      Out += (New + NL).str();
    if (E.Delete)
      continue;
    Out += E.Replace ? StringRef(*E.Replace) : Text;
    Out += Term;
  }
  return Out;
}
