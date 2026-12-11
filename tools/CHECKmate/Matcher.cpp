#include "Matcher.h"

using namespace CHECKmate;
using namespace llvm;

InputFile::InputFile(StringRef Buffer) : Buffer(Buffer) {
  StringRef Rest = Buffer;
  while (!Rest.empty()) {
    auto [Line, Tail] = Rest.split('\n');
    Line.consume_back("\r");
    Lines.push_back(Line);
    Rest = Tail;
  }
  if (Buffer.ends_with("\n"))
    Lines.push_back(Buffer.substr(Buffer.size()));
}

using Position = Pattern::Position;

static bool isBefore(Position A, Position B) {
  return A.Line < B.Line || (A.Line == B.Line && A.Col < B.Col);
}

/// Searches for an empty line after line \p After, up to \p To.
static std::optional<size_t> findEmptyLine(ArrayRef<StringRef> Lines,
                                           size_t After,
                                           std::optional<Position> To) {
  size_t Last = To ? std::min(To->Line, Lines.size() - 1) : Lines.size() - 1;
  for (size_t L = After + 1; L <= Last && L < Lines.size(); ++L)
    if (Lines[L].empty())
      return L;
  return std::nullopt;
}

namespace {
class Matcher {
public:
  Matcher(ArrayRef<Check> Checks, const InputFile &Input)
      : Checks(Checks), Lines(Input.getLines()), Results(Checks.size()) {}

  std::vector<CheckResult> run();

private:
  /// Matches the checks [Begin, End) within the current section. Returns
  /// false on the first failure.
  bool matchSection(size_t Begin, size_t End);
  /// Matches the CHECK, CHECK-NEXT, CHECK-EMPTY or CHECK-LABEL \p I. Returns
  /// false on failure.
  bool matchPositive(size_t I);
  /// Matches the CHECK-DAG \p I. Returns false on failure.
  bool matchDag(size_t I);
  /// Resolves the pending CHECK-NOTs against the input from the cursor up to
  /// \p End (or the end of the section). Returns false if any was found.
  bool resolveNots(std::optional<Position> End);
  bool checkUndefined(size_t I);

  ArrayRef<Check> Checks;
  ArrayRef<StringRef> Lines;
  std::vector<CheckResult> Results;
  // Variables persist across checks, like in FileCheck without
  // --enable-var-scope.
  VariableTable Vars;
  InputPos Cursor;
  /// The end of the current CHECK-LABEL section: the end of the match of the
  /// label closing it, or std::nullopt for the end of the input.
  std::optional<Position> SectionEnd;
  std::vector<size_t> PendingNots;
  /// The non-overlapping matches of the current CHECK-DAG group, sorted.
  std::vector<std::pair<Position, Position>> DagMatches;
};
} // namespace

bool Matcher::checkUndefined(size_t I) {
  if (std::optional<StringRef> Undef =
          Checks[I].Pat.findUndefinedVariable(Vars)) {
    Results[I].Status = MatchStatus::UndefinedVariable;
    Results[I].UndefinedVariable = *Undef;
    return false;
  }
  return true;
}

bool Matcher::matchPositive(size_t I) {
  const Check &C = Checks[I];
  CheckResult &Res = Results[I];
  Res.SearchStart = Cursor;
  if (!checkUndefined(I))
    return false;

  // Like FileCheck, CHECK-NEXT and CHECK-EMPTY search as freely as CHECK does
  // and only then validate the line the match landed on. This gives better
  // diagnostics than restricting the search to the next line.
  std::optional<Pattern::Match> Found;
  if (C.Kind == CheckKind::Empty) {
    if (std::optional<size_t> L =
            findEmptyLine(Lines, Cursor.Line, SectionEnd)) {
      Res.Line = *L;
      Found = Pattern::Match{MatchRange{0, 0}, {}};
    }
  } else if (auto F = C.Pat.findFirst(Lines, {Cursor.Line, Cursor.Col},
                                      SectionEnd, Vars)) {
    Res.Line = F->first;
    Found = std::move(F->second);
  }
  if (!Found) {
    Res.Status = MatchStatus::NotFound;
    return false;
  }

  Res.Range = Found->Range;

  // CHECK-COUNT-<n>: the other matches follow, each from the end of the
  // previous one. Like in FileCheck, they are all found before anything else
  // is checked.
  Position End{Res.Line, Res.Range.End};
  for (unsigned K = 2; K <= C.Count; ++K) {
    Res.MatchedCount = K;
    Res.SearchStart = InputPos{End.Line, End.Col};
    auto F = C.Pat.findFirst(Lines, End, SectionEnd, Vars);
    if (!F) {
      Res.Status = MatchStatus::NotFound;
      return false;
    }
    End = Position{F->first, F->second.Range.End};
    Found->Defs = std::move(F->second.Defs);
  }

  Res.Status = MatchStatus::Matched;
  if (C.Kind == CheckKind::Next || C.Kind == CheckKind::Empty) {
    if (Res.Line == Cursor.Line)
      Res.Status = MatchStatus::SameLine;
    else if (Res.Line != Cursor.Line + 1)
      Res.Status = MatchStatus::NotNextLine;
  }
  if (Res.isFailure())
    return false;

  // The CHECK-NOTs since the previous match cover the text up to this one.
  if (!resolveNots(Position{Res.Line, Res.Range.Start}))
    return false;

  for (auto &[Name, Value] : Found->Defs)
    Vars[Name] = std::move(Value);
  Cursor = InputPos{End.Line, End.Col};
  return true;
}

bool Matcher::matchDag(size_t I) {
  const Check &C = Checks[I];
  CheckResult &Res = Results[I];
  if (!checkUndefined(I)) {
    Res.SearchStart = Cursor;
    return false;
  }

  // Like in FileCheck, every CHECK-DAG of a group searches from where the
  // group starts (the cursor), skipping the matches that overlap a previous
  // match of the group.
  Position From{Cursor.Line, Cursor.Col};
  while (true) {
    Res.SearchStart = InputPos{From.Line, From.Col};
    auto F = C.Pat.findFirst(Lines, From, SectionEnd, Vars);
    if (!F) {
      Res.Status = MatchStatus::NotFound;
      return false;
    }
    Position Begin{F->first, F->second.Range.Start};
    Position End{F->first, F->second.Range.End};
    // The first previous match that does not end at or before Begin is the
    // only one this match may overlap, or else it goes right before it.
    auto It = find_if(DagMatches,
                      [&](const auto &M) { return isBefore(Begin, M.second); });
    if (It != DagMatches.end() && isBefore(It->first, End)) {
      From = It->second;
      continue;
    }
    DagMatches.insert(It, {Begin, End});
    Res.Status = MatchStatus::Matched;
    Res.Line = F->first;
    Res.Range = F->second.Range;
    for (auto &[Name, Value] : F->second.Defs)
      Vars[Name] = std::move(Value);
    break;
  }

  // At the end of the group, the CHECK-NOTs before it cover the text up to
  // its first match, and whatever follows starts after its last match.
  if (I + 1 == Checks.size() || Checks[I + 1].Kind != CheckKind::Dag) {
    bool Success = resolveNots(DagMatches.front().first);
    Position Last = DagMatches.back().second;
    Cursor = InputPos{Last.Line, Last.Col};
    DagMatches.clear();
    return Success;
  }
  return true;
}

bool Matcher::resolveNots(std::optional<Position> End) {
  if (!End)
    End = SectionEnd;
  bool Success = true;
  for (size_t I : PendingNots) {
    const Check &C = Checks[I];
    CheckResult &Res = Results[I];
    Res.SearchStart = Cursor;
    if (!checkUndefined(I)) {
      Success = false;
      continue;
    }
    if (auto F = C.Pat.findFirst(Lines, {Cursor.Line, Cursor.Col}, End, Vars)) {
      Res.Status = MatchStatus::Excluded;
      Res.Line = F->first;
      Res.Range = F->second.Range;
      Success = false;
      continue;
    }
    Res.Status = MatchStatus::Matched;
  }
  PendingNots.clear();
  return Success;
}

bool Matcher::matchSection(size_t Begin, size_t End) {
  for (size_t I = Begin; I < End; ++I) {
    bool Success;
    switch (Checks[I].Kind) {
    case CheckKind::Not:
      PendingNots.push_back(I);
      continue;
    case CheckKind::Dag:
      Success = matchDag(I);
      break;
    default:
      Success = matchPositive(I);
      break;
    }
    if (!Success)
      return false;
  }
  return true;
}

std::vector<CheckResult> Matcher::run() {
  // Like FileCheck: each CHECK-LABEL is searched for from the end of the
  // previous one, which splits the input into sections. The checks up to a
  // label (and the label itself, again) are then matched within its section.
  // A failure skips the rest of its section only; a missing label stops
  // everything.
  Position LabelEnd{0, 0};
  for (size_t Begin = 0; Begin < Checks.size();) {
    size_t Label = Begin;
    while (Label < Checks.size() && Checks[Label].Kind != CheckKind::Label)
      ++Label;
    size_t End = Label;
    SectionEnd = std::nullopt;
    if (Label < Checks.size()) {
      CheckResult &Res = Results[Label];
      Res.SearchStart = InputPos{LabelEnd.Line, LabelEnd.Col};
      auto F = Checks[Label].Pat.findFirst(Lines, LabelEnd, std::nullopt, Vars);
      if (!F) {
        Res.Status = MatchStatus::NotFound;
        break;
      }
      LabelEnd = Position{F->first, F->second.Range.End};
      SectionEnd = LabelEnd;
      End = Label + 1;
    }

    if (matchSection(Begin, End) && End == Checks.size())
      resolveNots(std::nullopt);
    PendingNots.clear();
    DagMatches.clear();
    Cursor = InputPos{LabelEnd.Line, LabelEnd.Col};
    Begin = End;
  }

  // Record the values used by the failing checks, for diagnostics.
  for (size_t I = 0; I < Checks.size(); ++I) {
    if (!Results[I].isFailure())
      continue;
    for (StringRef Name : Checks[I].Pat.getExternalUses())
      if (Vars.count(Name))
        Results[I].UsedValues.push_back({Name, Vars.lookup(Name)});
  }
  return Results;
}

std::vector<CheckResult> CHECKmate::matchChecks(ArrayRef<Check> Checks,
                                                const InputFile &Input) {
  return Matcher(Checks, Input).run();
}
