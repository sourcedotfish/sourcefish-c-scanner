// Which units go together. Most of the time goes to parsing the same headers
// for each unit, so the units of a directory that are compiled alike share the
// headers they have in common, parsed once (a precompiled header, in memory).
#pragma once

#include "clang/Frontend/CompilerInvocation.h"
#include "clang/Tooling/CompilationDatabase.h"
#include "llvm/ADT/SmallVector.h"

#include <memory>
#include <string>
#include <vector>

struct Shared;

struct UnitPlan {
  std::string source;
  // null where nothing can be made of the compile command
  std::shared_ptr<clang::CompilerInvocation> invocation;
  std::string directory;             // the working directory
  std::string compiledAs;            // the same for units that can share headers
  std::vector<std::string> includes; // paths of what it includes first
  int headers = -1;                  // in Plan::headers
};

struct SharedHeaders {
  std::string directory;
  std::shared_ptr<clang::CompilerInvocation> invocation;
  std::vector<std::string> includes;
  std::vector<int> units;
  std::string code;                  // a file with the #includes
  llvm::SmallVector<char, 0> parsed; // the precompiled header, empty if it could not be made
};

struct Plan {
  std::vector<UnitPlan> units;
  std::vector<SharedHeaders> headers;
};

UnitPlan planUnit(Shared &shared, const clang::tooling::CompileCommand &command, bool shareHeaders);
void planSharing(Plan &plan);
