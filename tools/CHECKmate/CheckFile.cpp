#include "CheckFile.h"

#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/SourceMgr.h"

using namespace CHECKmate;
using namespace llvm;

StringRef CHECKmate::getCheckKindSuffix(CheckKind Kind) {
  switch (Kind) {
  case CheckKind::Plain:
    return "";
  case CheckKind::Next:
    return "-NEXT";
  case CheckKind::Empty:
    return "-EMPTY";
  case CheckKind::Not:
    return "-NOT";
  case CheckKind::Label:
    return "-LABEL";
  case CheckKind::Dag:
    return "-DAG";
  }
  llvm_unreachable("unknown check kind");
}

std::string Check::getName() const {
  if (Count > 1)
    return (Prefix + "-COUNT").str();
  return (Prefix + getCheckKindSuffix(Kind)).str();
}

static bool isPartOfWord(char C) { return isAlnum(C) || C == '-' || C == '_'; }

namespace {
/// A directive located on a line of the check file.
struct Directive {
  CheckKind Kind;
  /// Offset of the prefix within the line.
  size_t PrefixPos;
  /// Offset just past the ':' within the line.
  size_t PatternPos = 0;
  /// For CHECK-COUNT-<n>, n.
  unsigned Count = 0;
  /// For a FileCheck directive that is not supported yet, its spelling up to
  /// and including the ':', e.g. "CHECK-LABEL:".
  StringRef Unsupported = {};
  /// For a CHECK-COUNT- with an invalid count, the offset of the error.
  std::optional<size_t> BadCountPos = std::nullopt;
};
} // namespace

/// If \p After (the text after a prefix) spells a FileCheck directive that is
/// not supported yet, returns its length up to and including the ':'. These
/// are reported as errors rather than ignored, since ignoring them would make
/// the other directives mean something else (e.g. a CHECK-NEXT after an
/// ignored CHECK-SAME would refer to an unrelated match).
static std::optional<size_t> getUnsupportedSuffixLength(StringRef After) {
  StringRef Rest = After;
  if (!Rest.consume_front("-SAME")) {
    if (Rest.consume_front("-COUNT-")) {
      // Only with modifiers, e.g. CHECK-COUNT-2{LITERAL}:.
      Rest = Rest.drop_while(isDigit);
      if (!Rest.starts_with("{"))
        return std::nullopt;
    } else {
      // Modifiers on supported directives, e.g. CHECK-NEXT{LITERAL}:.
      for (StringRef Suffix : {"", "-NEXT", "-EMPTY", "-NOT", "-LABEL", "-DAG"})
        if (Rest.starts_with((Suffix + "{").str())) {
          Rest = Rest.drop_front(Suffix.size());
          break;
        }
      if (!Rest.starts_with("{"))
        return std::nullopt;
    }
  }
  if (Rest.starts_with("{"))
    Rest = Rest.drop_front(std::min(Rest.size(), Rest.find('}') + 1));
  if (!Rest.starts_with(":"))
    return std::nullopt;
  return After.size() - Rest.size() + 1;
}

/// Finds the first directive with prefix \p Prefix on \p Line, if any.
static std::optional<Directive> findDirective(StringRef Line,
                                              StringRef Prefix) {
  for (size_t Pos = Line.find(Prefix); Pos != StringRef::npos;
       Pos = Line.find(Prefix, Pos + 1)) {
    // The prefix must start a word: "MYCHECK:" is not a "CHECK:" directive.
    if (Pos != 0 && isPartOfWord(Line[Pos - 1]))
      continue;

    StringRef After = Line.drop_front(Pos + Prefix.size());
    // Like in FileCheck, the count is a positive 32-bit integer, followed by
    // the ':' or modifiers.
    if (StringRef Rest = After; Rest.consume_front("-COUNT-")) {
      int64_t Count;
      bool Bad = Rest.consumeInteger(10, Count) || Count <= 0 ||
                 Count > INT32_MAX ||
                 !(Rest.starts_with(":") || Rest.starts_with("{"));
      size_t RestPos = Rest.data() - Line.data();
      if (Bad)
        return Directive{CheckKind::Plain, Pos, 0, 0, {}, RestPos};
      if (Rest.starts_with(":"))
        return Directive{CheckKind::Plain, Pos, RestPos + 1,
                         static_cast<unsigned>(Count)};
    }
    if (std::optional<size_t> Len = getUnsupportedSuffixLength(After))
      return Directive{CheckKind::Plain, Pos, 0, 0,
                       Line.substr(Pos, Prefix.size() + *Len)};
    for (CheckKind Kind : {CheckKind::Plain, CheckKind::Next, CheckKind::Empty,
                           CheckKind::Not, CheckKind::Label, CheckKind::Dag}) {
      StringRef Suffix = getCheckKindSuffix(Kind);
      if (After.starts_with((Suffix + ":").str()))
        return Directive{Kind, Pos, Pos + Prefix.size() + Suffix.size() + 1};
    }
  }
  return std::nullopt;
}

bool CHECKmate::parseCheckFile(SourceMgr &SM, unsigned BufferID,
                               StringRef Prefix, std::vector<Check> &Checks) {
  StringRef Buffer = SM.getMemoryBuffer(BufferID)->getBuffer();
  bool Success = true;
  // Whether a directive that CHECK-NEXT and CHECK-EMPTY can follow was seen.
  // Unsupported directives count, to avoid cascading errors.
  bool HasPrevious = false;

  unsigned LineNo = 0;
  while (!Buffer.empty()) {
    ++LineNo;
    auto [Line, Rest] = Buffer.split('\n');
    Buffer = Rest;
    Line.consume_back("\r");

    std::optional<Directive> D = findDirective(Line, Prefix);
    if (!D)
      continue;

    SMLoc DirectiveLoc = SMLoc::getFromPointer(Line.data() + D->PrefixPos);
    if (D->BadCountPos) {
      HasPrevious = true;
      SM.PrintMessage(SMLoc::getFromPointer(Line.data() + *D->BadCountPos),
                      SourceMgr::DK_Error,
                      "invalid count in -COUNT specification on prefix '" +
                          Prefix + "'");
      Success = false;
      continue;
    }
    if (!D->Unsupported.empty()) {
      HasPrevious = true;
      SM.PrintMessage(DirectiveLoc, SourceMgr::DK_Error,
                      "'" + D->Unsupported.drop_back() +
                          "' is not supported yet");
      Success = false;
      continue;
    }
    std::string Name = (Prefix + getCheckKindSuffix(D->Kind)).str();

    StringRef PatternText = Line.drop_front(D->PatternPos).trim(" \t");
    if (PatternText.empty() && D->Kind != CheckKind::Empty) {
      SM.PrintMessage(SMLoc::getFromPointer(PatternText.data()),
                      SourceMgr::DK_Error,
                      "found empty check string with prefix '" + Prefix + ":'");
      Success = false;
      continue;
    }
    if (!PatternText.empty() && D->Kind == CheckKind::Empty) {
      SM.PrintMessage(SMLoc::getFromPointer(PatternText.data()),
                      SourceMgr::DK_Error,
                      "found non-empty check string for empty check with "
                      "prefix '" +
                          Prefix + ":'");
      Success = false;
      continue;
    }

    // CHECK-NEXT and CHECK-EMPTY are relative to a previous match, so they
    // need a previous CHECK, CHECK-NEXT, CHECK-EMPTY or CHECK-LABEL (like in
    // FileCheck, CHECK-NOT and CHECK-DAG do not count).
    if ((D->Kind == CheckKind::Next || D->Kind == CheckKind::Empty) &&
        !HasPrevious) {
      SM.PrintMessage(DirectiveLoc, SourceMgr::DK_Error,
                      "found '" + Name + "' without previous '" + Prefix +
                          ": line");
      Success = false;
      continue;
    }

    if (isPositive(D->Kind) && D->Kind != CheckKind::Dag)
      HasPrevious = true;

    PatternError Error;
    std::optional<Pattern> Pat = Pattern::compile(
        D->Kind == CheckKind::Empty ? StringRef("{{^$}}") : PatternText, Error);
    if (!Pat) {
      SM.PrintMessage(SMLoc::getFromPointer(Error.Loc.data()),
                      SourceMgr::DK_Error, Error.Message);
      Success = false;
      continue;
    }

    // Labels split the input before any variable is matched.
    if (D->Kind == CheckKind::Label &&
        (!Pat->getDefinitions().empty() || !Pat->getExternalUses().empty())) {
      SM.PrintMessage(DirectiveLoc, SourceMgr::DK_Error,
                      "found '" + Name + ":' with variable definition or use");
      Success = false;
      continue;
    }

    Checks.push_back(Check{D->Kind, Prefix, Line, LineNo, DirectiveLoc,
                           PatternText, std::move(*Pat), D->Count});
  }

  return Success;
}
