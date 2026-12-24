// One translation unit: parsed, and the files it owns turned into nodes.
#pragma once

#include "files.h"
#include "output.h"
#include "plan.h"

#include "clang/Basic/Diagnostic.h"

#include <string>
#include <vector>

struct Options {
  std::string resourceDir;
  std::vector<std::string> extraArgs;
  uint32_t maxNodeLen = 100000;
  uint32_t maxFileLen = 5000000;
};

struct Shared {
  const Options &options;
  FileTable &files;
  SymbolTable &symbols;
  Output &output;
  std::string logPrefix = {};
  void log(const llvm::Twine &message);
};

// Keeps the errors until it is known whether they count.
class ErrorLog : public clang::DiagnosticConsumer {
public:
  explicit ErrorLog(Shared &shared) : shared(shared) {}
  void HandleDiagnostic(clang::DiagnosticsEngine::Level level, const clang::Diagnostic &d) override;
  void add(std::string line) { lines.push_back(std::move(line)); }
  void flush();

private:
  Shared &shared;
  std::vector<std::string> lines;
};

enum class ScanResult {
  Done,
  Failed,          // there is nothing of the unit in the output
  WithoutSharing,  // the same, but it can work without the shared headers
};

// `number` is what the unit owns files as. `headers`: the shared headers to
// use, if any.
ScanResult scanUnit(Shared &shared, const UnitPlan &unit, int number, const SharedHeaders *headers);

// Parses shared headers, and writes the nodes of those that it owns.
bool scanHeaders(Shared &shared, SharedHeaders &headers, int number);
