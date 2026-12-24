// What all the scanner's threads share: the files, and where the symbols of
// the build are defined.
#pragma once

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>

struct SourceFile {
  uint32_t id = 0;
  std::string absPath;
  // relative to the repository, or absolute outside of it
  std::string path;
  // whether nodes are made of it: false for system files, unless asked for
  bool indexed = false;
  // The unit whose view of the file is written: the first to include it.
  std::atomic<int> owner{-1};
  // another unit that includes it, for when its owner fails
  std::atomic<int> alternative{-1};
  // whether it is in the output, and links can lead to it
  std::atomic<bool> written{false};
};

class FileTable {
public:
  FileTable(std::string repo, bool indexSystem) : repo(std::move(repo)), indexSystem(indexSystem) {}

  // The file an absolute path leads to, links followed.
  SourceFile *get(llvm::StringRef absPath);
  SourceFile *byId(uint32_t id) { std::lock_guard<std::mutex> l(mutex); return &files[id]; }

  // Leaves what a unit owned to the others.
  void release(int owner) {
    std::lock_guard<std::mutex> l(mutex);
    for (SourceFile &f : files) {
      int expected = owner;
      f.owner.compare_exchange_strong(expected, -1);
    }
  }

  template <class F> void each(F f) { for (auto &file : files) f(file); }

private:
  std::string repo;
  bool indexSystem;
  std::mutex mutex;
  llvm::StringMap<SourceFile *> byName;      // any name a file goes by
  llvm::StringMap<SourceFile *> byRealPath;
  std::deque<SourceFile> files;
};

struct Place {
  static constexpr uint32_t None = ~0u;
  uint32_t file = None;
  uint32_t offset = 0;
  bool valid() const { return file != None; }
  bool operator<(const Place &o) const { return file != o.file ? file < o.file : offset < o.offset; }
};

// Definitions and declarations by the hash of their USR. Units are parsed
// independently, so the links between them are made once all of them are done.
class SymbolTable {
public:
  void add(uint64_t usr, bool isDefinition, Place place);
  // the definition, or a declaration of what is not defined in the build
  Place find(uint64_t usr);

private:
  struct Symbol { Place definition, declaration; };
  struct Shard {
    std::mutex mutex;
    llvm::DenseMap<uint64_t, Symbol> symbols;
  };
  static constexpr unsigned Shards = 64;
  Shard shards[Shards];
  Shard &shard(uint64_t usr) { return shards[usr % Shards]; }
};
