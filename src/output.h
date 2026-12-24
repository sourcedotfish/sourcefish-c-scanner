// The .uim files (proto/uim.proto), written in two steps: links to symbols of
// other units are only known once all units are parsed, so nodes are kept in a
// compact form in a temporary file until then.
#pragma once

#include "files.h"

#include "llvm/ADT/StringRef.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

// as in uim.proto
enum class TokenType : uint8_t { WS = 0, Keyword = 1, Identifier = 2, Punctuation = 3, Comment = 4, Literal = 5 };
enum class NodeKind : uint8_t { Definition = 0, SourceFile = 4, Class = 5 };
enum class ItemKind : uint8_t { Symbol = 0, Macro = 3 };

// What a token links to: a place, or whatever a USR turns out to be.
struct Target {
  uint64_t usr = 0;
  Place place;
};

struct OutToken {
  static constexpr uint32_t NoTarget = ~0u;
  uint32_t offset;          // in the text of the node
  uint32_t line, col;       // in the file, line 0 for none
  uint32_t sourceOffset;
  uint32_t realLine;        // 0 where counting lines in the text gives it
  uint32_t target;          // in FileOutput::targets
  uint32_t context;         // in OutNode::contexts, or NoTarget for the node's
  TokenType type;
  bool elided;
};

struct OutNode {
  NodeKind kind = NodeKind::Definition;
  uint32_t level = 0;
  uint32_t line = 0, col = 0, offset = 0, end = 0;
  std::string text, context, memberOf;
  std::vector<OutToken> tokens;
  std::vector<std::string> contexts;
};

struct OutItem {
  ItemKind kind;
  uint32_t offset;
  std::string key, type;
};

struct FileOutput {
  SourceFile *file = nullptr;
  std::vector<Target> targets;
  std::vector<OutNode> nodes;
  std::vector<OutItem> items;
};

class Output {
public:
  explicit Output(std::string dir);
  ~Output();

  void add(const FileOutput &out);
  // Writes nodes.uim and search.uim, the files in the order of their paths.
  void finish(FileTable &files, SymbolTable &symbols, unsigned threads);

  uint64_t nodeCount = 0, tokenCount = 0, linkCount = 0, bytes = 0;
  size_t fileCount() const { return entries.size(); }

private:
  struct Entry { const SourceFile *file; uint64_t offset, size; };
  std::string dir;
  int spill = -1;
  std::mutex mutex;
  uint64_t spillEnd = 0;
  std::vector<Entry> entries;
};
