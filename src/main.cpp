// Scans a C or C++ repository with a compile_commands.json into nodes.uim and
// search.uim, the input of `clangrs --uim-input`.
#include "files.h"
#include "output.h"
#include "scan.h"

#include "clang/Tooling/JSONCompilationDatabase.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/CrashRecoveryContext.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/raw_ostream.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <set>
#include <thread>
#include <unistd.h>

using namespace llvm;

static cl::opt<std::string> repoPath("repo-path", cl::Required, cl::desc("the repository"));
static cl::opt<std::string> commandsDir("compile-commands-dir", cl::desc("where compile_commands.json is, if not in the repository"));
static cl::opt<std::string> outDir("out", cl::Required, cl::desc("directory to write nodes.uim and search.uim to"));
static cl::opt<unsigned> jobs("j", cl::desc("units to parse at a time (default: one per core)"), cl::init(0));
static cl::opt<bool> indexSystem("index-system", cl::desc("make nodes of files outside of the repository too"));
static cl::opt<unsigned> maxNodeLen("max-node-len", cl::desc("tokens after which a node is cut off"), cl::init(100000));
static cl::list<std::string> singleFiles("single-file", cl::desc("scan only this file (can be repeated)"));
static cl::list<std::string> extraArgs("extra-arg", cl::desc("argument to add to the compile commands (can be repeated)"));
static cl::opt<std::string> resourceDir("resource-dir", cl::desc("Clang's own headers and libraries"), cl::init(CLANG_RESOURCE_DIR));
static cl::opt<std::string> logPath("log", cl::desc("file to add the log to, besides the standard error"));
static cl::opt<bool> shareHeaders("share-headers", cl::desc("parse headers that units have in common once (default: true)"), cl::init(true));
static cl::opt<bool> verbose("v", cl::desc("log each unit"));
static cl::opt<std::string> chrootPath("chroot", cl::desc("directory to make the root; the other paths are inside it"));
static cl::opt<unsigned> setuidOpt("setuid", cl::desc("user to run as"), cl::init(0));
static cl::opt<unsigned> setgidOpt("setgid", cl::desc("group to run as"), cl::init(0));

static std::mutex logMutex;
static std::unique_ptr<raw_fd_ostream> logFile;

// How far the scan is: on a terminal a line below the log that is written over,
// elsewhere a line of the log now and then.
class Progress {
  using Clock = std::chrono::steady_clock;
  const bool terminal = sys::Process::StandardErrIsDisplayed() && StringRef(getenv("TERM") ? getenv("TERM") : "dumb") != "dumb";
  size_t done = 0, total = 0;
  Clock::time_point began, shown;
  std::string line;

public:
  // all with logMutex held
  void clear() { if (!line.empty()) errs() << "\r\x1b[K"; }
  void draw() { errs() << line; }

  void begin(size_t units) {
    total = units;
    began = shown = Clock::now();
    if (terminal) show("scanning 0/" + std::to_string(total));
  }

  // The line to log, if it is time for one.
  std::string step() {
    done++;
    auto now = Clock::now();
    if (now - shown < (terminal ? std::chrono::milliseconds(100) : std::chrono::seconds(30)) && (!terminal || done < total)) return "";
    shown = now;
    std::string text;
    raw_string_ostream os(text);
    os << "scanning " << done << "/" << total << " (" << done * 100 / total << "%)";
    double elapsed = std::chrono::duration<double>(now - began).count();
    // the first units tell little: they wait for the shared headers
    if (elapsed > 5 && done >= 20 && done * 100 >= total && done < total) {
      unsigned left = elapsed / done * (total - done);
      os << ", about ";
      if (left < 60) os << left + 1 << " s left";
      else os << (left + 30) / 60 << " min left";
    }
    if (!terminal) return verbose ? "" : text;
    show(text);
    return "";
  }

  void show(const std::string &text) {
    if (!terminal) return;
    clear();
    line = text;
    draw();
  }
};

static Progress progress;

static void writeLog(const std::string &line) {
  progress.clear();
  errs() << line;
  progress.draw();
  if (logFile) { *logFile << line; logFile->flush(); }
}

void Shared::log(const Twine &message) {
  std::string line = (logPrefix + message + "\n").str();
  std::lock_guard<std::mutex> l(logMutex);
  writeLog(line);
}

static void withProgress(function_ref<void()> f) {
  std::lock_guard<std::mutex> l(logMutex);
  f();
}

[[noreturn]] static void die(const Twine &message) {
  errs() << "sourcefish-c-scanner: " << message << "\n";
  exit(1);
}

static std::string realPath(StringRef path) {
  SmallString<256> real;
  if (auto ec = sys::fs::real_path(path, real)) die(path + ": " + ec.message());
  return real.str().str();
}

static std::string shownArguments(const clang::tooling::CompileCommand &c) {
  std::string out;
  raw_string_ostream os(out);
  for (const std::string &a : c.CommandLine)
    if (a != c.Filename) os << (out.empty() ? "[" : ", ") << json::Value(json::fixUTF8(a));
  return out + "]";
}

int main(int argc, const char **argv) {
  cl::ParseCommandLineOptions(argc, argv, "C and C++ scanner\n");
  auto began = std::chrono::steady_clock::now();
  auto seconds = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count(); };

  if (!chrootPath.empty() && (chroot(chrootPath.c_str()) || chdir("/"))) die("cannot change the root to " + chrootPath);
  if (setgidOpt && setgid(setgidOpt)) die("cannot set the group");
  if (setuidOpt && setuid(setuidOpt)) die("cannot set the user");

  if (!logPath.empty()) {
    std::error_code ec;
    logFile = std::make_unique<raw_fd_ostream>(logPath, ec, sys::fs::OF_Append);
    if (ec) die(logPath + ": " + ec.message());
  }

  std::string repo = realPath(repoPath);
  std::string dir = commandsDir.empty() ? repo : realPath(commandsDir);
  std::string error;
  auto database = clang::tooling::JSONCompilationDatabase::loadFromFile(
      dir + "/compile_commands.json", error, clang::tooling::JSONCommandLineSyntax::AutoDetect);
  if (!database) die("failed to load compile_commands.json (in " + dir + "): " + error);
  auto commands = database->getAllCompileCommands();
  for (auto &c : commands) {
    // a relative directory is relative to the database
    SmallString<256> d(c.Directory);
    sys::fs::make_absolute(dir, d);
    c.Directory = d.str().str();
  }
  if (!singleFiles.empty()) {
    StringSet<> wanted;
    for (const auto &f : singleFiles) wanted.insert(realPath(f));
    erase_if(commands, [&](const clang::tooling::CompileCommand &c) {
      SmallString<256> f(c.Filename), real;
      sys::fs::make_absolute(c.Directory, f);
      return sys::fs::real_path(f, real) || !wanted.erase(real);
    });
    if (!wanted.empty()) die("requested file not in compile commands: " + wanted.begin()->first());
  }

  Options options;
  options.resourceDir = resourceDir;
  options.extraArgs.assign(extraArgs.begin(), extraArgs.end());
  options.maxNodeLen = maxNodeLen;
  FileTable files(repo, indexSystem);
  SymbolTable symbols;
  Output output(outDir);
  Shared shared{options, files, symbols, output};

  if (commands.empty()) shared.log("compile_commands.json empty");

  unsigned threads = jobs ? unsigned(jobs) : std::max(1u, std::thread::hardware_concurrency());
  CrashRecoveryContext::Enable();
  auto inThreads = [&](size_t tasks, auto work) {
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < std::min<size_t>(threads, tasks); t++)
      pool.emplace_back([&, t] {
        Shared shared{options, files, symbols, output, "<" + std::to_string(t + 1) + "> "};
        work(shared);
      });
    for (auto &t : pool) t.join();
  };
  auto protect = [](Shared &shared, const std::string &what, auto f) {
    CrashRecoveryContext crash;
    // with the stack the compiler gives itself
    if (crash.RunSafelyOnThread(f, 8 << 20)) return true;
    shared.log(what + ": the parser crashed");
    return false;
  };

  Plan plan;
  plan.units.resize(commands.size());
  {
    std::atomic<size_t> next{0};
    inThreads(commands.size(), [&](Shared &shared) {
      for (size_t i; (i = next++) < commands.size();) plan.units[i] = planUnit(shared, commands[i], shareHeaders);
    });
  }
  if (shareHeaders) planSharing(plan);
  double planned = seconds();

  // units own files as their number, shared headers as theirs after those
  size_t unitCount = commands.size();
  std::vector<std::atomic<bool>> failed(unitCount + plan.headers.size());
  std::atomic<size_t> started{0}, unshared{0};

  auto scan = [&](Shared &shared, int unit, bool share) {
    if (verbose)
      shared.log("[" + Twine(++started) + "/" + Twine(unitCount) + "] " + commands[unit].Filename + " " + shownArguments(commands[unit]));
    const UnitPlan &u = plan.units[unit];
    auto result = ScanResult::WithoutSharing;
    if (share && u.headers >= 0 && !plan.headers[u.headers].parsed.empty()) {
      if (!protect(shared, u.source, [&] { result = scanUnit(shared, u, unit, &plan.headers[u.headers]); }))
        result = ScanResult::WithoutSharing;
      if (result == ScanResult::WithoutSharing) unshared++;
    }
    if (result == ScanResult::WithoutSharing)
      if (!protect(shared, u.source, [&] { result = scanUnit(shared, u, unit, nullptr); })) result = ScanResult::Failed;
    failed[unit] = result != ScanResult::Done;
  };

  // Units whose headers are ready go first, so that few of those are kept at
  // a time, then the headers of the most units, then units that share none.
  std::vector<int> ready, alone;
  std::vector<int> headers(plan.headers.size());
  for (size_t i = 0; i < headers.size(); i++) headers[i] = i;
  std::stable_sort(headers.begin(), headers.end(), [&](int a, int b) { return plan.headers[a].units.size() < plan.headers[b].units.size(); });
  for (size_t i = unitCount; i--;)
    if (plan.units[i].headers < 0) alone.push_back(i);
  std::vector<size_t> left;
  for (const SharedHeaders &h : plan.headers) left.push_back(h.units.size());
  std::mutex queue;
  std::condition_variable changed;
  size_t parsing = 0;
  withProgress([&] { progress.begin(unitCount); });
  inThreads(unitCount, [&](Shared &shared) {
    std::unique_lock<std::mutex> l(queue);
    auto pop = [](std::vector<int> &v) { int i = v.back(); v.pop_back(); return i; };
    for (;;) {
      if (!ready.empty() || (headers.empty() && !alone.empty())) {
        int unit = pop(ready.empty() ? alone : ready), h = plan.units[unit].headers;
        l.unlock();
        scan(shared, unit, true);
        withProgress([&] {
          if (std::string line = progress.step(); !line.empty()) writeLog(line + "\n");
        });
        l.lock();
        if (h >= 0 && --left[h] == 0) SmallVector<char, 0>().swap(plan.headers[h].parsed);
      } else if (!headers.empty()) {
        int h = pop(headers), number = unitCount + h;
        parsing++;
        l.unlock();
        bool ok = false;
        SharedHeaders &s = plan.headers[h];
        protect(shared, "shared headers", [&] { ok = scanHeaders(shared, s, number); });
        if (!ok) {
          s.parsed.clear();
          files.release(number);
        }
        l.lock();
        parsing--;
        ready.insert(ready.end(), s.units.rbegin(), s.units.rend());
        changed.notify_all();
      } else if (parsing) {
        changed.wait(l);
      } else {
        return;
      }
    }
  });

  // headers that a unit took and did not deliver go to another that has them
  std::set<int> again;
  files.each([&](SourceFile &f) {
    int owner = f.owner, other = f.alternative;
    if (owner >= int(unitCount) || other < 0 || other >= int(unitCount) || failed[other]) return;
    if (owner >= 0 && !failed[owner]) return;
    f.owner = -1;
    again.insert(other);
  });
  {
    std::vector<int> units(again.begin(), again.end());
    std::atomic<size_t> next{0};
    inThreads(units.size(), [&](Shared &shared) {
      for (size_t i; (i = next++) < units.size();) scan(shared, units[i], false);
    });
  }
  size_t failures = std::count_if(failed.begin(), failed.begin() + unitCount, [](const std::atomic<bool> &f) { return f.load(); });
  if (verbose)
    shared.log("planned in " + Twine(unsigned(planned * 1000)) + " ms, " + Twine(plan.headers.size()) + " sets of shared headers, " +
               Twine(unshared.load()) + " units did not work with theirs");

  double parsed = seconds();
  withProgress([] { progress.show("writing the output"); });
  output.finish(files, symbols, threads);
  withProgress([] { progress.show(""); });
  std::string summary;
  raw_string_ostream(summary) << "scanned " << commands.size() - failures << " of " << commands.size() << " units in "
                              << format("%.1f", parsed) << " s, wrote " << output.fileCount() << " files, " << output.nodeCount
                              << " nodes, " << output.tokenCount << " tokens, " << output.linkCount << " links, "
                              << (output.bytes >> 20) << " MB in " << format("%.1f", seconds() - parsed) << " s";
  shared.log(summary);
  return failures && failures == commands.size() ? 1 : 0;
}
