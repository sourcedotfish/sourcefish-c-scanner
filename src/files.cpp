#include "files.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"

using namespace llvm;

SourceFile *FileTable::get(StringRef absPath) {
  {
    std::lock_guard<std::mutex> l(mutex);
    auto it = byName.find(absPath);
    if (it != byName.end()) return it->second;
  }
  SmallString<256> real;
  if (sys::fs::real_path(absPath, real)) {
    real = absPath;
    sys::path::remove_dots(real, /*remove_dot_dot=*/true);
  }

  std::lock_guard<std::mutex> l(mutex);
  SourceFile *&f = byRealPath[real];
  if (!f) {
    files.emplace_back();
    f = &files.back();
    f->id = files.size() - 1;
    f->absPath = real.str().str();
    StringRef rel = f->absPath;
    bool inRepo = rel.consume_front(repo) && rel.consume_front("/");
    f->path = inRepo ? rel.str() : f->absPath;
    f->indexed = inRepo || indexSystem;
  }
  byName[absPath] = f;
  return f;
}

// The lowest place wins, so that the result does not depend on which thread
// came first.
void SymbolTable::add(uint64_t usr, bool isDefinition, Place place) {
  if (usr >= ~1ull) return;     // the keys DenseMap reserves
  Shard &s = shard(usr);
  std::lock_guard<std::mutex> l(s.mutex);
  Symbol &sym = s.symbols[usr];
  Place &p = isDefinition ? sym.definition : sym.declaration;
  if (!p.valid() || place < p) p = place;
}

Place SymbolTable::find(uint64_t usr) {
  if (usr >= ~1ull) return {};
  Shard &s = shard(usr);
  std::lock_guard<std::mutex> l(s.mutex);
  auto it = s.symbols.find(usr);
  if (it == s.symbols.end()) return {};
  return it->second.definition.valid() ? it->second.definition : it->second.declaration;
}
