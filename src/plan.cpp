#include "plan.h"
#include "scan.h"

#include "clang/Frontend/CompilerInstance.h"
#include "clang/Lex/PreprocessorOptions.h"
#include "clang/Frontend/Utils.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/VirtualFileSystem.h"

#include <algorithm>
#include <map>

using namespace clang;
using llvm::StringRef;
namespace path = llvm::sys::path;

// fewer units than this gain less than their shared headers cost
static constexpr size_t MinUnits = 4;

namespace {

struct Include { std::string name; bool angled; };

// The #includes a file begins with. What comes after anything else may depend
// on it.
std::vector<Include> leadingIncludes(StringRef code) {
  std::vector<Include> out;
  for (;;) {
    code = code.ltrim(" \t\r\n\f\v");
    if (code.consume_front("//")) {
      code = code.drop_until([](char c) { return c == '\n'; });
    } else if (code.consume_front("/*")) {
      code = code.split("*/").second;
    } else if (code.consume_front("#")) {
      code = code.ltrim(" \t");
      if (!code.consume_front("include")) return out;
      code = code.ltrim(" \t");
      char close = code.starts_with("<") ? '>' : code.starts_with("\"") ? '"' : 0;
      if (!close) return out;
      StringRef line = code.drop_front().take_until([](char c) { return c == '\n'; });
      size_t end = line.find(close);
      if (end == StringRef::npos) return out;
      out.push_back({line.take_front(end).str(), close == '>'});
      code = code.drop_front(end + 2);
    } else {
      return out;
    }
  }
}

std::string absolute(StringRef p, StringRef directory) {
  llvm::SmallString<256> out(p);
  if (!path::is_absolute(out)) {
    out = directory;
    path::append(out, p);
  }
  path::remove_dots(out, /*remove_dot_dot=*/true);
  return out.str().str();
}

// As the compiler looks for them. Empty if not found.
std::string find(const Include &include, const UnitPlan &unit) {
  auto in = [&](StringRef dir) {
    llvm::SmallString<256> p(dir);
    path::append(p, include.name);
    std::string file = absolute(p, unit.directory);
    return llvm::sys::fs::is_regular_file(file) ? file : std::string();
  };
  if (path::is_absolute(include.name)) return in("");
  if (!include.angled)
    if (std::string file = in(path::parent_path(unit.source)); !file.empty()) return file;
  using namespace frontend;
  const auto &entries = unit.invocation->getHeaderSearchOpts().UserEntries;
  for (auto groups : {std::vector{Quoted}, {Angled}, {System, ExternCSystem, CSystem, CXXSystem}, {After}})
    for (const auto &e : entries)
      if (llvm::is_contained(groups, e.Group) && !(include.angled && e.Group == Quoted) && !e.IsFramework)
        if (std::string file = in(e.Path); !file.empty()) return file;
  return "";
}

bool isHeader(StringRef file) {
  StringRef e = path::extension(file);
  return e.empty() || e == ".h" || e == ".hh" || e == ".hpp" || e == ".hxx" || e == ".H";
}

std::vector<std::string> arguments(const tooling::CompileCommand &command, const Options &options) {
  std::vector<std::string> args;
  for (const std::string &a : command.CommandLine)
    if (!StringRef(a).starts_with("-frandomize-layout-seed-file")) args.push_back(a);
  if (args.empty()) return args;
  args.insert(args.begin() + 1, "-resource-dir=" + options.resourceDir);
  // what comes after a -- is a file
  auto end = std::find(args.begin(), args.end(), "--");
  args.insert(end, options.extraArgs.begin(), options.extraArgs.end());
  return args;
}

} // namespace

UnitPlan planUnit(Shared &shared, const tooling::CompileCommand &command, bool shareHeaders) {
  UnitPlan unit;
  unit.directory = command.Directory;
  llvm::SmallString<256> source(command.Filename);
  if (!path::is_absolute(source)) {
    source = command.Directory;
    path::append(source, command.Filename);
  }
  unit.source = source.str().str();

  // with a working directory of its own, unlike the process
  llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem> fs = llvm::vfs::createPhysicalFileSystem();
  if (!command.Directory.empty() && fs->setCurrentWorkingDirectory(command.Directory)) {
    shared.log(unit.source + ": could not change dir: " + command.Directory);
    return unit;
  }
  if (!fs->exists(unit.source)) {
    shared.log(unit.source + ": source file does not exist");
    return unit;
  }

  ErrorLog errors(shared);
  auto diagnostics = CompilerInstance::createDiagnostics(new DiagnosticOptions, &errors, /*ShouldOwnClient=*/false);
  std::vector<std::string> args = arguments(command, shared.options);
  std::vector<const char *> argv;
  for (const std::string &a : args) argv.push_back(a.c_str());

  CreateInvocationOptions how;
  how.Diags = diagnostics;
  how.VFS = fs;
  how.RecoverOnError = true;
  how.ProbePrecompiled = false;
  std::shared_ptr<CompilerInvocation> invocation = argv.empty() ? nullptr : createInvocation(argv, how);
  errors.flush();
  if (!invocation || invocation->getFrontendOpts().Inputs.empty()) {
    shared.log(unit.source + ": cannot make sense of the compile command");
    return unit;
  }

  FrontendOptions &frontend = invocation->getFrontendOpts();
  frontend.DisableFree = false;
  frontend.SkipFunctionBodies = true;
  frontend.Plugins.clear();
  frontend.AddPluginActions.clear();
  invocation->getDependencyOutputOpts() = DependencyOutputOptions();
  invocation->getDiagnosticOpts().IgnoreWarnings = true;
  invocation->getDiagnosticOpts().ErrorLimit = 0;
  invocation->getLangOpts().SpellChecking = false;
  unit.invocation = invocation;

  const PreprocessorOptions &pp = invocation->getPreprocessorOpts();
  if (!shareHeaders || !pp.ImplicitPCHInclude.empty() || frontend.Inputs[0].getKind().getLanguage() == Language::Asm) return unit;
  auto code = llvm::MemoryBuffer::getFile(unit.source);
  if (!code) return unit;
  for (const Include &i : leadingIncludes((*code)->getBuffer()))
    if (std::string file = find(i, unit); !file.empty() && isHeader(file)) unit.includes.push_back(file);
  unit.compiledAs = invocation->getModuleHash();
  for (const auto *files : {&pp.Includes, &pp.MacroIncludes})
    for (const std::string &i : *files) unit.compiledAs += "\n" + i;
  // the working directory only matters if something is relative to it
  for (const auto &e : invocation->getHeaderSearchOpts().UserEntries)
    if (!path::is_absolute(e.Path)) {
      unit.compiledAs += "\n" + unit.directory;
      break;
    }
  return unit;
}

static void share(Plan &plan, std::vector<int> &units) {
  // the headers that a fifth of the units include, in the order they come up
  llvm::StringMap<size_t> count;
  std::vector<StringRef> inOrder;
  for (int u : units) {
    llvm::StringSet<> seen;
    for (const std::string &i : plan.units[u].includes)
      if (seen.insert(i).second && count[i]++ == 0) inOrder.push_back(i);
  }
  SharedHeaders h;
  llvm::StringSet<> chosen;
  for (StringRef i : inOrder)
    if (count[i] >= 2 && count[i] * 5 >= units.size()) {
      h.includes.push_back(i.str());
      chosen.insert(i);
    }
  for (int u : units)
    if (llvm::any_of(plan.units[u].includes, [&](const std::string &i) { return chosen.contains(i); })) h.units.push_back(u);
  if (h.units.size() < MinUnits) return;

  const UnitPlan &first = plan.units[h.units[0]];
  h.directory = first.directory;
  h.invocation = std::make_shared<CompilerInvocation>(*first.invocation);
  // the headers can need the include paths of any of the units
  auto &entries = h.invocation->getHeaderSearchOpts().UserEntries;
  auto key = [](const HeaderSearchOptions::Entry &e) { return std::to_string(int(e.Group)) + e.Path; };
  llvm::StringSet<> known;
  for (const auto &e : entries) known.insert(key(e));
  for (int u : h.units) {
    for (const auto &e : plan.units[u].invocation->getHeaderSearchOpts().UserEntries)
      if (known.insert(key(e)).second) entries.push_back(e);
    plan.units[u].headers = plan.headers.size();
  }
  plan.headers.push_back(std::move(h));
}

void planSharing(Plan &plan) {
  // by how they are compiled, then by directory, the deepest first; what is
  // left of a directory with few units goes to the one it is in
  std::map<std::string, std::map<std::string, std::vector<int>>> groups;
  for (size_t i = 0; i < plan.units.size(); i++)
    if (const UnitPlan &u = plan.units[i]; !u.includes.empty())
      groups[u.compiledAs][path::parent_path(absolute(u.source, u.directory)).str()].push_back(i);

  for (auto &[compiledAs, directories] : groups)
    while (!directories.empty()) {
      auto deepest = std::max_element(directories.begin(), directories.end(), [](const auto &a, const auto &b) {
        return std::count(a.first.begin(), a.first.end(), '/') < std::count(b.first.begin(), b.first.end(), '/');
      });
      std::string dir = deepest->first;
      std::vector<int> units = std::move(deepest->second);
      directories.erase(deepest);
      StringRef parent = path::parent_path(dir);
      if (units.size() >= 2 * MinUnits || parent.empty() || parent == dir) {
        std::sort(units.begin(), units.end());
        share(plan, units);
      } else {
        auto &up = directories[parent.str()];
        up.insert(up.end(), units.begin(), units.end());
      }
    }
}
