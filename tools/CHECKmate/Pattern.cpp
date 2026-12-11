#include "Pattern.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"

using namespace CHECKmate;
using namespace llvm;

/// Like FileCheck, back-references beyond 9 use the \g{N} syntax, up to 20.
static constexpr unsigned BackrefLimit = 20;

static bool isHorizontalSpace(char C) { return C == ' ' || C == '\t'; }

/// Appends the regex for the literal \p Lit to \p Out, turning runs of
/// horizontal whitespace into `[ \t]+`.
static void appendLiteral(StringRef Lit, std::string &Out) {
  while (!Lit.empty()) {
    size_t WS = Lit.find_first_of(" \t");
    Out += Regex::escape(Lit.substr(0, WS));
    if (WS == StringRef::npos)
      return;
    Lit = Lit.drop_front(WS).drop_while(isHorizontalSpace);
    Out += "[ \t]+";
  }
}

/// Updates \p Required with the longest whitespace-free chunk of \p Lit.
static void updateRequiredLiteral(StringRef Lit, std::string &Required) {
  SmallVector<StringRef> Chunks;
  SplitString(Lit, Chunks, " \t");
  for (StringRef Chunk : Chunks)
    if (Chunk.size() > Required.size())
      Required = Chunk.str();
}

static unsigned countGroups(StringRef RegexStr) {
  return Regex(RegexStr).getNumMatches();
}

/// Returns the offset of the "]]" that closes a variable block whose contents
/// start at \p Str. Like FileCheck, brackets nest and backslashes escape, so
/// that "[[X:[a-z]]]" works.
static size_t findVariableEnd(StringRef Str, PatternError &Error) {
  size_t Depth = 0;
  for (size_t I = 0; I < Str.size(); ++I) {
    if (Depth == 0 && Str.substr(I).starts_with("]]"))
      return I;
    if (Str[I] == '\\') {
      ++I;
    } else if (Str[I] == '[') {
      ++Depth;
    } else if (Str[I] == ']') {
      if (Depth == 0) {
        Error = {"missing closing \"]\" for regex variable", Str.substr(I)};
        return StringRef::npos;
      }
      --Depth;
    }
  }
  return StringRef::npos;
}

/// Returns the offset of the first "[[" in \p Str that opens a variable
/// block. Like FileCheck, extra leading '['s are literal: "[[[X]]" is "[" and
/// then a use of X.
static size_t findVariableStart(StringRef Str) {
  size_t Pos = Str.find("[[");
  while (Pos != StringRef::npos && Str.substr(Pos).starts_with("[[["))
    Pos = Str.find("[[", Pos + 1);
  return Pos;
}

/// Parses a variable name, optionally prefixed with '$' like FileCheck's
/// global variables. Returns the number of characters consumed, or 0.
static size_t parseVariableName(StringRef Str) {
  size_t I = Str.starts_with("$") ? 1 : 0;
  if (I == Str.size() || !(isAlpha(Str[I]) || Str[I] == '_'))
    return 0;
  while (I < Str.size() && (isAlnum(Str[I]) || Str[I] == '_'))
    ++I;
  return I;
}

std::optional<Pattern> Pattern::compile(StringRef Text, PatternError &Error) {
  Pattern P;
  P.Text = Text;

  StringRef Rest = Text;
  while (!Rest.empty()) {
    size_t RegexOpen = Rest.find("{{");
    size_t VarOpen = findVariableStart(Rest);
    size_t Open = std::min(RegexOpen, VarOpen);

    StringRef Lit = Rest.substr(0, Open);
    if (!Lit.empty()) {
      P.Pieces.push_back({Piece::Literal, Lit, {}});
      P.LiteralText += Lit;
      updateRequiredLiteral(Lit, P.RequiredLiteral);
    }
    if (Open == StringRef::npos)
      break;
    P.LiteralText += ' ';

    StringRef Block = Rest.drop_front(Open);
    StringRef Body = Block.drop_front(2);

    if (Open == RegexOpen) {
      size_t Close = Body.find("}}");
      if (Close == StringRef::npos) {
        Error = {"found start of regex string with no end '}}'", Block};
        return std::nullopt;
      }
      P.Pieces.push_back({Piece::Regex, Body.substr(0, Close), {}});
      Rest = Body.drop_front(Close + 2);
      continue;
    }

    size_t Close = findVariableEnd(Body, Error);
    if (Close == StringRef::npos) {
      if (Error.Message.empty())
        Error = {"invalid substitution block, no ]] found", Block};
      return std::nullopt;
    }
    StringRef Contents = Body.substr(0, Close);
    Rest = Body.drop_front(Close + 2);

    if (Contents.starts_with("#")) {
      Error = {"numeric variables are not supported yet", Contents};
      return std::nullopt;
    }
    if (Contents.starts_with("@")) {
      Error = {"pseudo variables are not supported yet", Contents};
      return std::nullopt;
    }

    size_t Colon = Contents.find(':');
    bool IsDef = Colon != StringRef::npos;
    StringRef NamePart = Contents.substr(0, Colon);
    size_t Space = NamePart.find_first_of(" \t");
    if (Space != StringRef::npos) {
      Error = {"unexpected whitespace", NamePart.drop_front(Space)};
      return std::nullopt;
    }
    if (NamePart.empty()) {
      Error = {"empty variable name", Contents};
      return std::nullopt;
    }
    size_t NameLen = parseVariableName(NamePart);
    if (NameLen == 0) {
      Error = {"invalid variable name", NamePart};
      return std::nullopt;
    }
    if (NameLen != NamePart.size()) {
      Error = {IsDef ? "invalid name in string variable definition"
                     : "invalid name in string variable use",
               NamePart};
      return std::nullopt;
    }

    if (IsDef)
      P.Pieces.push_back(
          {Piece::VarDef, NamePart, Contents.drop_front(Colon + 1)});
    else
      P.Pieces.push_back({Piece::VarUse, NamePart, {}});
  }

  // Validate the regex. Values of variables are escaped, so they add no
  // capture groups; a group-free stand-in keeps the numbering intact.
  StringMap<unsigned> DefGroups;
  Expected<std::string> RegexStr =
      P.buildRegex([](StringRef) { return std::string("x"); }, &DefGroups);
  if (!RegexStr) {
    Error = {toString(RegexStr.takeError()), Text};
    return std::nullopt;
  }
  Regex Re(*RegexStr);
  std::string RegexError;
  if (!Re.isValid(RegexError)) {
    Error = {"invalid regex: " + RegexError, Text};
    return std::nullopt;
  }

  if (P.getExternalUses().empty()) {
    P.StaticRe = std::move(Re);
    P.StaticDefGroups = std::move(DefGroups);
  }
  return P;
}

Expected<std::string>
Pattern::buildRegex(function_ref<std::string(StringRef)> GetUseRegex,
                    StringMap<unsigned> *DefGroups,
                    StringMap<unsigned> *UseGroups) const {
  std::string Out;
  StringMap<unsigned> Groups;
  unsigned NumGroups = 0;
  for (const Piece &P : Pieces) {
    switch (P.Kind) {
    case Piece::Literal:
      appendLiteral(P.Text, Out);
      break;
    case Piece::Regex:
      // Like FileCheck, wrap the user regex in parentheses so that
      // alternations do not leak into the surrounding pattern.
      Out += "(" + P.Text.str() + ")";
      NumGroups += 1 + countGroups(P.Text);
      break;
    case Piece::VarDef:
      Groups[P.Text] = ++NumGroups;
      Out += "(" + P.DefRegex.str() + ")";
      NumGroups += countGroups(P.DefRegex);
      break;
    case Piece::VarUse: {
      auto It = Groups.find(P.Text);
      if (It == Groups.end()) {
        std::string UseRegex = GetUseRegex(P.Text);
        if (UseGroups && !UseGroups->count(P.Text))
          (*UseGroups)[P.Text] = NumGroups + 1;
        Out += UseRegex;
        NumGroups += countGroups(UseRegex);
        break;
      }
      unsigned N = It->second;
      if (N > BackrefLimit)
        return createStringError("can't back-reference more than " +
                                 Twine(BackrefLimit) + " variables");
      Out +=
          N <= 9 ? "\\" + std::to_string(N) : "\\g{" + std::to_string(N) + "}";
      break;
    }
    }
  }
  if (DefGroups)
    *DefGroups = std::move(Groups);
  return Out;
}

template <typename FnT>
auto Pattern::withRegex(const VariableTable &Vars, FnT Fn) const {
  if (StaticRe)
    return Fn(*StaticRe, StaticDefGroups);
  StringMap<unsigned> Groups;
  std::string RegexStr = cantFail(buildRegex(
      [&](StringRef Name) { return Regex::escape(Vars.lookup(Name)); },
      &Groups));
  // An empty regex is invalid, e.g. a lone use of an empty variable. It
  // should match right where the search starts.
  if (RegexStr.empty())
    RegexStr = "^";
  Regex Re(RegexStr);
  return Fn(Re, Groups);
}

std::optional<Pattern::Match>
Pattern::matchWith(const Regex &Re, const StringMap<unsigned> &Groups,
                   StringRef Line) const {
  SmallVector<StringRef> Matches;
  if (!Re.match(Line, &Matches))
    return std::nullopt;

  Match Result;
  size_t Start = Matches[0].data() - Line.data();
  Result.Range = MatchRange{Start, Start + Matches[0].size()};
  for (const Piece &P : Pieces)
    if (P.Kind == Piece::VarDef)
      Result.Defs.push_back({P.Text, Matches[Groups.lookup(P.Text)].str()});
  return Result;
}

std::optional<Pattern::Match> Pattern::match(StringRef Line,
                                             const VariableTable &Vars) const {
  return withRegex(Vars, [&](const Regex &Re, const StringMap<unsigned> &G) {
    return matchWith(Re, G, Line);
  });
}

std::optional<std::pair<size_t, Pattern::Match>>
Pattern::findFirst(ArrayRef<StringRef> Lines, Position From,
                   std::optional<Position> To,
                   const VariableTable &Vars) const {
  return withRegex(Vars,
                   [&](const Regex &Re, const StringMap<unsigned> &G)
                       -> std::optional<std::pair<size_t, Match>> {
                     size_t LastLine = To ? std::min(To->Line, Lines.size() - 1)
                                          : Lines.size() - 1;
                     for (size_t L = From.Line; !Lines.empty() && L <= LastLine;
                          ++L) {
                       StringRef Line = Lines[L];
                       size_t Begin = L == From.Line ? From.Col : 0;
                       size_t End = To && L == To->Line ? To->Col : Line.size();
                       if (Begin > End || End > Line.size() || !mayMatch(Line))
                         continue;
                       if (std::optional<Match> M =
                               matchWith(Re, G, Line.slice(Begin, End))) {
                         M->Range.Start += Begin;
                         M->Range.End += Begin;
                         return std::make_pair(L, std::move(*M));
                       }
                     }
                     return std::nullopt;
                   });
}

std::optional<StringRef>
Pattern::findUndefinedVariable(const VariableTable &Vars) const {
  for (StringRef Name : getExternalUses())
    if (!Vars.count(Name))
      return Name;
  return std::nullopt;
}

std::optional<Pattern::RelaxedRegex> Pattern::buildRelaxedRegex(
    function_ref<std::string(StringRef Name)> GetUseRegex) const {
  StringMap<unsigned> DefGroups, UseGroups;
  Expected<std::string> RegexStr =
      buildRegex(GetUseRegex, &DefGroups, &UseGroups);
  if (!RegexStr) {
    consumeError(RegexStr.takeError());
    return std::nullopt;
  }
  Regex Re(*RegexStr);
  if (!Re.isValid())
    return std::nullopt;
  return RelaxedRegex{std::move(Re), std::move(DefGroups),
                      std::move(UseGroups)};
}

std::optional<std::string> Pattern::guessDefinitionValue(StringRef Name,
                                                         StringRef Line) const {
  auto It = find_if(Pieces, [&](const Piece &P) {
    return P.Kind == Piece::VarDef && P.Text == Name;
  });
  if (It == Pieces.end())
    return std::nullopt;
  std::string DefRegex = "(" + It->DefRegex.str() + ")";

  // Try the literal right after the definition, then the one right before.
  auto IsContext = [](const Piece &P) {
    return P.Kind == Piece::Literal && !P.Text.trim(" \t").empty();
  };
  SmallVector<std::string, 2> Candidates;
  if (std::next(It) != Pieces.end() && IsContext(*std::next(It))) {
    std::string After;
    appendLiteral(std::next(It)->Text, After);
    Candidates.push_back(DefRegex + After);
  }
  if (It != Pieces.begin() && IsContext(*std::prev(It))) {
    std::string Before;
    appendLiteral(std::prev(It)->Text, Before);
    Candidates.push_back(Before + DefRegex);
  }

  for (const std::string &C : Candidates) {
    Regex Re(C);
    SmallVector<StringRef> M;
    if (Re.isValid() && Re.match(Line, &M) && !M[1].empty())
      return M[1].str();
  }
  return std::nullopt;
}

std::vector<std::pair<StringRef, StringRef>> Pattern::getDefinitions() const {
  std::vector<std::pair<StringRef, StringRef>> Defs;
  for (const Piece &P : Pieces)
    if (P.Kind == Piece::VarDef)
      Defs.push_back({P.Text, P.DefRegex});
  return Defs;
}

std::vector<StringRef> Pattern::getExternalUses() const {
  std::vector<StringRef> Uses;
  StringMap<bool> DefinedHere;
  for (const Piece &P : Pieces) {
    if (P.Kind == Piece::VarDef)
      DefinedHere[P.Text] = true;
    else if (P.Kind == Piece::VarUse && !DefinedHere.count(P.Text))
      Uses.push_back(P.Text);
  }
  return Uses;
}
