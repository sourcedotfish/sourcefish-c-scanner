#include "output.h"

#include "llvm/ADT/StringMap.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/FileSystem.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <unistd.h>

using namespace llvm;

namespace {

[[noreturn]] void fail(const Twine &what) {
  report_fatal_error(what + ": " + std::strerror(errno), /*gen_crash_diag=*/false);
}

// --- the compact form ---

struct Packer {
  std::string buf;
  template <class T> void raw(const T &v) { buf.append(reinterpret_cast<const char *>(&v), sizeof v); }
  void str(StringRef s) { raw<uint32_t>(s.size()); buf.append(s.data(), s.size()); }
  template <class T> void array(const std::vector<T> &v) {
    raw<uint32_t>(v.size());
    buf.append(reinterpret_cast<const char *>(v.data()), v.size() * sizeof(T));
  }
};

struct Unpacker {
  const char *p;
  template <class T> T raw() { T v; std::memcpy(&v, p, sizeof v); p += sizeof v; return v; }
  StringRef str() { uint32_t n = raw<uint32_t>(); StringRef s(p, n); p += n; return s; }
  template <class T> std::vector<T> array() {
    std::vector<T> v(raw<uint32_t>());
    std::memcpy(static_cast<void *>(v.data()), p, v.size() * sizeof(T));
    p += v.size() * sizeof(T);
    return v;
  }
};

// --- protobuf ---

size_t varintSize(uint64_t v) { size_t n = 1; while (v >= 0x80) { v >>= 7; n++; } return n; }

void varint(std::string &out, uint64_t v) {
  while (v >= 0x80) { out.push_back(char(v | 0x80)); v >>= 7; }
  out.push_back(char(v));
}

// field numbers below 16 only: a tag is one byte
void number(std::string &out, int field, uint64_t v) { out.push_back(char(field << 3)); varint(out, v); }
size_t numberSize(uint64_t v) { return 1 + varintSize(v); }
void bytes(std::string &out, int field, StringRef s) {
  out.push_back(char(field << 3 | 2));
  varint(out, s.size());
  out.append(s.data(), s.size());
}
void delimited(std::string &out, StringRef message) { varint(out, message.size()); out.append(message.data(), message.size()); }

void location(std::string &out, int field, uint32_t line, uint32_t col, uint32_t offset) {
  size_t size = (line ? numberSize(line) : 0) + (col ? numberSize(col) : 0) + (offset ? numberSize(offset) : 0);
  out.push_back(char(field << 3 | 2));
  varint(out, size);
  if (line) number(out, 1, line);
  if (col) number(out, 2, col);
  if (offset) number(out, 3, offset);
}

void uniHref(std::string &out, int field, StringRef path, uint32_t offset) {
  size_t size = 1 + varintSize(path.size()) + path.size() + (offset ? numberSize(offset) : 0);
  out.push_back(char(field << 3 | 2));
  varint(out, size);
  bytes(out, 1, path);
  if (offset) number(out, 2, offset);
}

struct Encoded { std::string nodes, items; uint64_t nodeCount = 0, tokenCount = 0, linkCount = 0; };

Encoded encode(const SourceFile &file, const char *data, const std::vector<const SourceFile *> &files, SymbolTable &symbols) {
  Encoded out;
  Unpacker in{data};
  auto targets = in.array<Target>();
  for (Target &t : targets)
    if (t.usr) t.place = symbols.find(t.usr);

  std::string node, tok;
  for (uint32_t n = in.raw<uint32_t>(); n; n--) {
    node.clear();
    auto kind = in.raw<NodeKind>();
    auto level = in.raw<uint32_t>(), line = in.raw<uint32_t>(), col = in.raw<uint32_t>(),
         offset = in.raw<uint32_t>(), end = in.raw<uint32_t>();
    StringRef text = in.str(), context = in.str(), memberOf = in.str();
    auto tokens = in.array<OutToken>();
    std::vector<StringRef> contexts(in.raw<uint32_t>());
    for (StringRef &c : contexts) c = in.str();

    if (kind != NodeKind::Definition) number(node, 2, uint64_t(kind));
    bytes(node, 3, file.path);
    location(node, 5, line, col, offset);
    bytes(node, 6, text);
    for (const OutToken &t : tokens) {
      tok.clear();
      if (t.offset) number(tok, 1, t.offset);
      if (t.type != TokenType::WS) number(tok, 2, uint64_t(t.type));
      if (t.realLine) number(tok, 10, t.realLine);
      if (t.target != OutToken::NoTarget) {
        const Place &p = targets[t.target].place;
        if (p.valid() && files[p.file]->written) {
          uniHref(tok, 11, files[p.file]->path, p.offset);
          out.linkCount++;
        }
      }
      if (t.line) location(tok, 12, t.line, t.col, t.sourceOffset);
      if (t.elided) number(tok, 14, 1);
      if (t.context != OutToken::NoTarget) number(tok, 15, t.context);
      bytes(node, 7, tok);
    }
    if (!memberOf.empty()) bytes(node, 8, memberOf);
    if (!context.empty()) bytes(node, 10, context);
    number(node, 11, level);
    number(node, 12, end);
    for (StringRef c : contexts) bytes(node, 14, c);
    delimited(out.nodes, node);
    out.nodeCount++;
    out.tokenCount += tokens.size();
  }

  for (uint32_t n = in.raw<uint32_t>(); n; n--) {
    node.clear();
    auto kind = in.raw<ItemKind>();
    auto offset = in.raw<uint32_t>();
    StringRef key = in.str(), type = in.str();
    bytes(node, 1, key);
    if (kind != ItemKind::Symbol) number(node, 3, uint64_t(kind));
    bytes(node, 4, file.path);
    if (!type.empty()) bytes(node, 5, type);
    uniHref(node, 8, file.path, offset);
    delimited(out.items, node);
  }
  return out;
}

FILE *create(const std::string &path) {
  FILE *f = std::fopen(path.c_str(), "wb");
  if (!f) fail("cannot create " + path);
  return f;
}

void write(FILE *f, const std::string &s) {
  if (std::fwrite(s.data(), 1, s.size(), f) != s.size()) fail("cannot write the output");
}

} // namespace

Output::Output(std::string dir_) : dir(std::move(dir_)) {
  if (auto ec = sys::fs::create_directories(dir)) report_fatal_error("cannot create " + Twine(dir) + ": " + ec.message(), false);
  std::string path = dir + "/spill.XXXXXX";
  spill = mkstemp(path.data());
  if (spill < 0) fail("cannot create " + path);
  unlink(path.c_str());
}

Output::~Output() { close(spill); }

void Output::add(const FileOutput &out) {
  Packer p;
  p.array(out.targets);
  p.raw<uint32_t>(out.nodes.size());
  for (const OutNode &n : out.nodes) {
    p.raw(n.kind);
    p.raw(n.level); p.raw(n.line); p.raw(n.col); p.raw(n.offset); p.raw(n.end);
    p.str(n.text); p.str(n.context); p.str(n.memberOf);
    p.array(n.tokens);
    p.raw<uint32_t>(n.contexts.size());
    for (const std::string &c : n.contexts) p.str(c);
  }
  p.raw<uint32_t>(out.items.size());
  for (const OutItem &i : out.items) {
    p.raw(i.kind); p.raw(i.offset); p.str(i.key); p.str(i.type);
  }

  uint64_t at;
  {
    std::lock_guard<std::mutex> l(mutex);
    at = spillEnd;
    spillEnd += p.buf.size();
    entries.push_back({out.file, at, p.buf.size()});
    out.file->written = true;
  }
  for (size_t done = 0; done < p.buf.size();) {
    ssize_t n = pwrite(spill, p.buf.data() + done, p.buf.size() - done, at + done);
    if (n < 0) fail("cannot write the temporary file");
    done += n;
  }
}

void Output::finish(FileTable &fileTable, SymbolTable &symbols, unsigned threads) {
  std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) { return a.file->path < b.file->path; });
  std::vector<const SourceFile *> files;
  fileTable.each([&](SourceFile &f) { files.push_back(&f); });

  FILE *nodes = create(dir + "/nodes.uim"), *search = create(dir + "/search.uim");
  // in batches of some 64 MB, so that they are written in order
  for (size_t begin = 0; begin < entries.size();) {
    size_t end = begin;
    for (uint64_t size = 0; end < entries.size() && size < (64 << 20); end++) size += entries[end].size;

    std::vector<Encoded> encoded(end - begin);
    std::atomic<size_t> next{begin};
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < threads; t++)
      pool.emplace_back([&] {
        std::string buf;
        for (size_t i; (i = next++) < end;) {
          const Entry &e = entries[i];
          buf.resize(e.size);
          for (size_t done = 0; done < e.size;) {
            ssize_t n = pread(spill, buf.data() + done, e.size - done, e.offset + done);
            if (n <= 0) fail("cannot read the temporary file");
            done += n;
          }
          encoded[i - begin] = encode(*e.file, buf.data(), files, symbols);
        }
      });
    for (auto &t : pool) t.join();

    for (const Encoded &e : encoded) {
      write(nodes, e.nodes);
      write(search, e.items);
      nodeCount += e.nodeCount;
      tokenCount += e.tokenCount;
      linkCount += e.linkCount;
      bytes += e.nodes.size() + e.items.size();
    }
    begin = end;
  }
  if (std::fclose(nodes) || std::fclose(search)) fail("cannot write the output");
}
