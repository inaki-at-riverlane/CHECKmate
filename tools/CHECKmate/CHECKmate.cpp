#include "CheckFile.h"
#include "Matcher.h"
#include "Update.h"

#include "llvm/Support/CommandLine.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/WithColor.h"
#include "llvm/Support/raw_ostream.h"

using namespace CHECKmate;
using namespace llvm;

static cl::OptionCategory CHECKmateCategory("CHECKmate options");

static cl::opt<std::string> CheckFilename(cl::Positional, cl::Required,
                                          cl::desc("<check-file>"),
                                          cl::cat(CHECKmateCategory));

static cl::opt<std::string>
    InputFilename("input-file", cl::desc("File to check (defaults to stdin)"),
                  cl::init("-"), cl::value_desc("filename"),
                  cl::cat(CHECKmateCategory));

static cl::opt<std::string>
    CheckPrefix("check-prefix", cl::init("CHECK"),
                cl::desc("Prefix to use from the check file (defaults to "
                         "'CHECK')"),
                cl::cat(CHECKmateCategory));

static cl::opt<bool>
    Update("update",
           cl::desc("Rewrite the check lines of <check-file> so that they "
                    "match the input, if they do not already"),
           cl::cat(CHECKmateCategory));

static ErrorOr<unsigned> addFile(SourceMgr &SM, StringRef Filename) {
  ErrorOr<std::unique_ptr<MemoryBuffer>> Buffer =
      MemoryBuffer::getFileOrSTDIN(Filename, /*IsText=*/false);
  if (!Buffer)
    return Buffer.getError();
  return SM.AddNewSourceBuffer(std::move(*Buffer), SMLoc());
}

static SMLoc getInputLoc(const InputFile &Input, size_t Line, size_t Col) {
  ArrayRef<StringRef> Lines = Input.getLines();
  if (Line >= Lines.size())
    return SMLoc::getFromPointer(Input.getBuffer().end());
  return SMLoc::getFromPointer(Lines[Line].data() + Col);
}

/// Prints the values of the variables used by a failing check.
static void printUsedValues(const SourceMgr &SM, SMLoc Loc,
                            const CheckResult &Res) {
  for (const auto &[Name, Value] : Res.UsedValues) {
    std::string Msg;
    raw_string_ostream OS(Msg);
    OS << "with \"" << Name << "\" equal to \"";
    OS.write_escaped(Value) << '"';
    SM.PrintMessage(Loc, SourceMgr::DK_Note, Msg);
  }
}

/// Reports the failure in \p Res for check \p C, FileCheck style.
static void reportFailure(const SourceMgr &SM, const InputFile &Input,
                          const Check &C, const CheckResult &Res) {
  std::string Name = C.getName();
  // Like FileCheck, match failures point at the pattern.
  SMLoc PatternLoc = SMLoc::getFromPointer(C.PatternText.data());
  SMLoc SearchLoc =
      getInputLoc(Input, Res.SearchStart.Line, Res.SearchStart.Col);
  SMLoc MatchLoc = getInputLoc(Input, Res.Line, Res.Range.Start);

  switch (Res.Status) {
  case MatchStatus::Matched:
  case MatchStatus::Skipped:
    return;
  case MatchStatus::NotFound: {
    std::string Msg;
    raw_string_ostream OS(Msg);
    OS << Name << ": expected string not found in input";
    // Like FileCheck, say which match of a CHECK-COUNT is missing.
    if (C.Count > 1)
      OS << " (" << Res.MatchedCount << " out of " << C.Count << ")";
    SM.PrintMessage(PatternLoc, SourceMgr::DK_Error, Msg);
    SM.PrintMessage(SearchLoc, SourceMgr::DK_Note, "scanning from here");
    printUsedValues(SM, SearchLoc, Res);
    return;
  }
  case MatchStatus::Excluded: {
    SM.PrintMessage(PatternLoc, SourceMgr::DK_Error,
                    Name + ": excluded string found in input");
    SMLoc End = getInputLoc(Input, Res.Line, Res.Range.End);
    SM.PrintMessage(MatchLoc, SourceMgr::DK_Note, "found here",
                    {SMRange(MatchLoc, End)});
    printUsedValues(SM, MatchLoc, Res);
    return;
  }
  case MatchStatus::UndefinedVariable:
    SM.PrintMessage(SMLoc::getFromPointer(Res.UndefinedVariable.data()),
                    SourceMgr::DK_Error,
                    "undefined variable: " + Res.UndefinedVariable);
    return;
  case MatchStatus::SameLine:
    SM.PrintMessage(PatternLoc, SourceMgr::DK_Error,
                    Name + ": is on the same line as previous match");
    SM.PrintMessage(MatchLoc, SourceMgr::DK_Note, "'next' match was here");
    SM.PrintMessage(SearchLoc, SourceMgr::DK_Note, "previous match ended here");
    return;
  case MatchStatus::NotNextLine:
    SM.PrintMessage(PatternLoc, SourceMgr::DK_Error,
                    Name + ": is not on the line after the previous match");
    SM.PrintMessage(MatchLoc, SourceMgr::DK_Note, "'next' match was here");
    SM.PrintMessage(SearchLoc, SourceMgr::DK_Note, "previous match ended here");
    SM.PrintMessage(getInputLoc(Input, Res.SearchStart.Line + 1, 0),
                    SourceMgr::DK_Note,
                    "non-matching line after previous match is here");
    return;
  }
  llvm_unreachable("unknown match status");
}

/// Matches \p Checks against \p Input. Returns true if any check fails, and
/// reports the failures if \p Report is set.
static bool matchAndReport(const SourceMgr &SM, ArrayRef<Check> Checks,
                           const InputFile &Input, bool Report) {
  std::vector<CheckResult> Results = matchChecks(Checks, Input);
  bool Failed = false;
  for (size_t I = 0; I < Checks.size(); ++I) {
    if (!Results[I].isFailure())
      continue;
    if (Report)
      reportFailure(SM, Input, Checks[I], Results[I]);
    Failed = true;
  }
  return Failed;
}

/// Checks the input against the check file, or, with --update, rewrites the
/// check file so that it matches the input. Returns 0 on success, 1 if the
/// checks fail (or cannot be updated), and 2 on usage or I/O errors.
int main(int Argc, char *Argv[]) {
  InitLLVM X(Argc, Argv);
  cl::HideUnrelatedOptions(CHECKmateCategory);
  cl::ParseCommandLineOptions(Argc, Argv,
                              "A FileCheck alternative that updates its own "
                              "CHECK lines\n");

  SourceMgr SM;

  ErrorOr<unsigned> CheckBufferID = addFile(SM, CheckFilename);
  if (!CheckBufferID) {
    WithColor::error() << "could not open check file '" << CheckFilename
                       << "': " << CheckBufferID.getError().message() << '\n';
    return 2;
  }

  std::vector<Check> Checks;
  if (!parseCheckFile(SM, *CheckBufferID, CheckPrefix, Checks))
    return 2;
  if (Checks.empty()) {
    WithColor::error() << "no check strings found with prefix '" << CheckPrefix
                       << ":'\n";
    return 2;
  }

  ErrorOr<unsigned> InputBufferID = addFile(SM, InputFilename);
  if (!InputBufferID) {
    WithColor::error() << "could not open input file '" << InputFilename
                       << "': " << InputBufferID.getError().message() << '\n';
    return 2;
  }

  InputFile Input(SM.getMemoryBuffer(*InputBufferID)->getBuffer());
  if (Input.getLines().empty()) {
    WithColor::error() << "'" << InputFilename << "' is empty.\n";
    return 2;
  }

  if (!matchAndReport(SM, Checks, Input, /*Report=*/!Update))
    return 0;
  if (!Update)
    return 1;

  // Update mode: rewrite the check file from the input.
  const MemoryBuffer &CheckBuffer = *SM.getMemoryBuffer(*CheckBufferID);
  Expected<std::string> NewContents =
      updateCheckFile(CheckBuffer.getBuffer(), Checks, Input);
  if (!NewContents) {
    matchAndReport(SM, Checks, Input, /*Report=*/true);
    WithColor::error() << "could not update '" << CheckFilename
                       << "': " << toString(NewContents.takeError()) << '\n';
    return 1;
  }

  // Nothing to rewrite, e.g. only CHECK-NOTs fail, which are never updated.
  if (*NewContents == CheckBuffer.getBuffer()) {
    matchAndReport(SM, Checks, Input, /*Report=*/true);
    WithColor::error() << "--update cannot fix '" << CheckFilename
                       << "'; please fix it by hand\n";
    return 1;
  }

  // Write in place rather than replacing the file, so that its inode,
  // permissions, symlinks and hard links stay as they are.
  std::error_code EC;
  raw_fd_ostream OS(CheckFilename, EC, sys::fs::OF_None);
  if (!EC) {
    OS << *NewContents;
    OS.close();
    EC = OS.error();
  }
  if (EC) {
    WithColor::error() << "could not write '" << CheckFilename
                       << "': " << EC.message() << '\n';
    return 2;
  }

  // The update is best-effort: make sure the new checks actually pass.
  SourceMgr NewSM;
  unsigned NewCheckID = NewSM.AddNewSourceBuffer(
      MemoryBuffer::getMemBufferCopy(*NewContents,
                                     CheckBuffer.getBufferIdentifier()),
      SMLoc());
  const MemoryBuffer &InputBuffer = *SM.getMemoryBuffer(*InputBufferID);
  unsigned NewInputID = NewSM.AddNewSourceBuffer(
      MemoryBuffer::getMemBufferCopy(InputBuffer.getBuffer(),
                                     InputBuffer.getBufferIdentifier()),
      SMLoc());
  std::vector<Check> NewChecks;
  bool Passes =
      parseCheckFile(NewSM, NewCheckID, CheckPrefix, NewChecks) &&
      !NewChecks.empty() &&
      !matchAndReport(NewSM, NewChecks,
                      InputFile(NewSM.getMemoryBuffer(NewInputID)->getBuffer()),
                      /*Report=*/true);
  if (!Passes) {
    WithColor::error() << "updated '" << CheckFilename
                       << "', but it still fails; please fix it by hand\n";
    return 1;
  }

  WithColor::note() << "updated '" << CheckFilename << "'\n";
  return 0;
}
