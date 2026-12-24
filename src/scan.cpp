#include "scan.h"

#include "clang/AST/ASTConsumer.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/Basic/CharInfo.h"
#include "clang/Basic/DiagnosticOptions.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Lex/PreprocessorOptions.h"
#include "clang/Frontend/CompilerInvocation.h"
#include "clang/Frontend/FrontendActions.h"
#include "clang/Index/IndexDataConsumer.h"
#include "clang/Index/IndexingAction.h"
#include "clang/Index/IndexingOptions.h"
#include "clang/Index/USRGeneration.h"
#include "clang/Lex/LexDiagnostic.h"
#include "clang/Lex/Lexer.h"
#include "clang/Lex/HeaderSearch.h"
#include "clang/Lex/PPCallbacks.h"
#include "clang/Lex/Preprocessor.h"
#include "clang/Serialization/ASTWriter.h"
#include "clang/Serialization/InMemoryModuleCache.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/ConvertUTF.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/VirtualFileSystem.h"
#include "llvm/Support/xxhash.h"

#include <algorithm>
#include <map>
#include <memory>
#include <optional>

using namespace clang;
using llvm::StringRef;

namespace {

// files that are in memory only
constexpr const char *HeadersName = "/cscanner-shared/headers.h";
constexpr const char *ParsedName = "/cscanner-shared/headers.pch";

// --- the code of a file ---

struct Tok {
  uint32_t offset, end;
  uint32_t line, col, endLine;
  TokenType type;
};

// A link found at an offset of a file. Where there are several, the one of
// the lowest rank is taken.
struct Link {
  enum Rank : uint8_t { Macro, Declaration, Constructor, Reference };
  uint32_t offset;
  Rank rank;
  uint32_t target;
  uint32_t context = OutToken::NoTarget;     // in Unit::contexts
};

// Code that is left out where a node is shown inside another.
struct Fold {
  enum Style : uint8_t {
    Braces,        // { … }
    Initializers,  // : … { … }
    Value,         // = …
    Rest,          //  …
  };
  Style style;
  uint32_t begin, end;
};

// A stretch of code that makes a node of its own.
struct Group {
  uint32_t begin = 0, end = 0;
  bool isClass = false, isMacro = false;
  std::string context, memberOf;
  std::vector<Fold> folds;
  std::vector<OutItem> items;
  std::vector<Group> inner;
};

struct File {
  SourceFile *info;
  bool owned;
  FileID fid;        // the first inclusion
  StringRef code;
  std::vector<Tok> tokens;
  std::vector<Link> links;
  std::vector<Group> groups;
  struct Define { uint32_t name, end; bool functionLike, empty; };
  std::vector<Define> defines;
};

size_t tokenFrom(const std::vector<Tok> &toks, uint32_t offset) {
  return std::lower_bound(toks.begin(), toks.end(), offset,
                          [](const Tok &t, uint32_t o) { return t.offset < o; }) - toks.begin();
}

// the token an offset is in
const Tok *tokenAt(const std::vector<Tok> &toks, uint32_t offset) {
  size_t i = tokenFrom(toks, offset + 1);
  return i && offset < toks[i - 1].end ? &toks[i - 1] : nullptr;
}

void lexFile(File &f, const SourceManager &sm, Preprocessor &pp) {
  Lexer lexer(sm.getLocForStartOfFile(f.fid), pp.getLangOpts(), f.code.begin(), f.code.begin(), f.code.end());
  lexer.SetCommentRetentionState(true);
  uint32_t line = 1, lineStart = 0, at = 0;
  auto countTo = [&](uint32_t offset) {
    while (const void *nl = memchr(f.code.data() + at, '\n', offset - at)) {
      at = static_cast<const char *>(nl) - f.code.data() + 1;
      lineStart = at;
      line++;
    }
    at = offset;
  };
  f.tokens.reserve(f.code.size() / 5);
  for (;;) {
    Token t;
    lexer.LexFromRawLexer(t);
    if (t.is(tok::eof)) break;
    Tok out;
    out.offset = sm.getFileOffset(t.getLocation());
    out.end = out.offset + t.getLength();
    if (out.end == out.offset) continue;
    countTo(out.offset);
    out.line = line;
    out.col = out.offset - lineStart + 1;
    countTo(out.end);
    out.endLine = line;
    if (t.is(tok::raw_identifier))
      out.type = pp.LookUpIdentifierInfo(t)->getTokenID() == tok::identifier ? TokenType::Identifier : TokenType::Keyword;
    else if (t.is(tok::comment))
      out.type = TokenType::Comment;
    else if (tok::isLiteral(t.getKind()))
      out.type = TokenType::Literal;
    else
      out.type = TokenType::Punctuation;
    f.tokens.push_back(out);
  }
}

// Strings of a .uim are UTF-8. Bytes that are not are replaced one by one, so
// that offsets stay as they are.
void makeUTF8(std::string &s) {
  auto *p = reinterpret_cast<llvm::UTF8 *>(s.data()), *end = p + s.size();
  const llvm::UTF8 *good = p;
  while (!llvm::isLegalUTF8String(&good, end)) {
    s[good - p] = '?';
    good++;
  }
}

// --- nodes ---

class NodeWriter {
public:
  // What is known of a token of the file: indices of FileOutput::targets and
  // of the unit's contexts.
  struct Known { uint32_t target = OutToken::NoTarget, context = OutToken::NoTarget; };

  NodeWriter(const File &f, const std::vector<Known> &known, const std::vector<std::string> &contexts, FileOutput &out, uint32_t maxNodeLen)
      : f(f), known(known), contexts(contexts), out(out), maxNodeLen(maxNodeLen) {}

  void writeFile() {
    OutNode n;
    n.kind = NodeKind::SourceFile;
    n.end = f.tokens.back().end;
    write(n, 0, f.groups);
    for (const Group &g : f.groups) writeGroup(g, 1);
  }

  bool truncated = false;

private:
  const File &f;
  const std::vector<Known> &known;
  const std::vector<std::string> &contexts;
  FileOutput &out;
  const uint32_t maxNodeLen;

  OutNode *node = nullptr;
  uint32_t line = 0;        // of the end of the text so far, as its reader counts
  uint32_t written = 0;     // tokens, without white space

  void writeGroup(const Group &g, uint32_t level) {
    OutNode n;
    n.kind = g.isClass ? NodeKind::Class : NodeKind::Definition;
    n.level = level;
    n.context = g.context;
    n.memberOf = g.memberOf;
    const Tok &first = f.tokens[tokenFrom(f.tokens, g.begin)];
    n.line = first.line;
    n.col = first.col;
    n.offset = g.begin;
    n.end = g.end;
    write(n, g.begin, g.inner);
    for (const Group &i : g.inner) writeGroup(i, level + 1);
  }

  void write(OutNode &n, uint32_t begin, const std::vector<Group> &inner) {
    node = &n;
    line = n.line;
    written = 0;
    uint32_t pos = begin, posLine = std::max(n.line, 1u);
    auto next = inner.begin();
    for (size_t i = tokenFrom(f.tokens, begin); i < f.tokens.size() && f.tokens[i].offset < n.end;) {
      const Tok &t = f.tokens[i];
      space(pos, t.offset, posLine, OutToken::NoTarget);
      if (next != inner.end() && next->begin == t.offset) {
        writeHead(*next);
        i = tokenFrom(f.tokens, next->end);
        ++next;
      } else {
        put(t.type, text(t), t.line, known[i].target, &t);
        setContext(known[i].context);
        i++;
      }
      pos = f.tokens[i - 1].end;
      posLine = f.tokens[i - 1].endLine;
      if (written >= maxNodeLen) {
        put(TokenType::Comment, "<TRUNCATED>", posLine, OutToken::NoTarget);
        truncated = true;
        break;
      }
    }
    makeUTF8(n.text);
    makeUTF8(n.context);
    makeUTF8(n.memberOf);
    for (std::string &c : n.contexts) makeUTF8(c);
    out.nodes.push_back(std::move(n));
  }

  // What stands for a node in the one it is in.
  void writeHead(const Group &g) {
    uint32_t link = out.targets.size();
    out.targets.push_back({0, {f.info->id, g.begin}});
    size_t firstToken = node->tokens.size();
    uint32_t pos = g.begin, posLine = f.tokens[tokenFrom(f.tokens, g.begin)].line;
    auto fold = g.folds.begin();
    int define = g.isMacro ? 2 : 0;     // "#" and "define" are shown as keywords
    for (size_t i = tokenFrom(f.tokens, g.begin); i < f.tokens.size() && f.tokens[i].offset < g.end;) {
      const Tok &t = f.tokens[i];
      while (fold != g.folds.end() && fold->begin < t.offset) ++fold;
      bool folds = fold != g.folds.end() && fold->begin == t.offset;
      if (folds && fold->style == Fold::Rest)
        put(TokenType::WS, " …", posLine, link);
      else {
        space(pos, t.offset, posLine, link);
        put(define ? TokenType::Keyword : t.type, text(t), t.line, link);
      }
      if (define) define--;
      i++;
      if (folds) {
        auto brackets = [&](StringRef open, StringRef inside, StringRef close) {
          if (!open.empty()) put(TokenType::Punctuation, open, t.line, link);
          put(TokenType::WS, inside, t.line, link);
          put(TokenType::Punctuation, close, t.line, link);
        };
        switch (fold->style) {
        case Fold::Braces: brackets("", " … ", "}"); break;
        case Fold::Initializers: put(TokenType::WS, " … ", t.line, link); brackets("{", " … ", "}"); break;
        case Fold::Value: put(TokenType::WS, " …", t.line, link); break;
        case Fold::Rest: break;
        }
        i = tokenFrom(f.tokens, fold->end);
      }
      pos = f.tokens[i - 1].end;
      posLine = f.tokens[i - 1].endLine;
    }
    for (size_t i = firstToken; i < node->tokens.size(); i++) node->tokens[i].elided = true;
  }

  // Tokens of one context mostly follow each other.
  void setContext(uint32_t context) {
    if (context == OutToken::NoTarget || contexts[context] == node->context) return;
    if (node->contexts.empty() || node->contexts.back() != contexts[context]) node->contexts.push_back(contexts[context]);
    node->tokens.back().context = node->contexts.size() - 1;
  }

  StringRef text(const Tok &t) const { return f.code.slice(t.offset, t.end); }

  void space(uint32_t from, uint32_t to, uint32_t atLine, uint32_t target) {
    if (from < to) put(TokenType::WS, f.code.slice(from, to), atLine, target);
  }

  void put(TokenType type, StringRef text, uint32_t atLine, uint32_t target, const Tok *place = nullptr) {
    OutToken t{};
    t.offset = node->text.size();
    t.type = type;
    t.target = target;
    t.context = OutToken::NoTarget;
    if (atLine != line) t.realLine = line = atLine;
    if (place) {
      t.line = place->line;
      t.col = place->col;
      t.sourceOffset = place->offset;
    }
    node->text.append(text.data(), text.size());
    node->tokens.push_back(t);
    line += text.count('\n');
    if (type != TokenType::WS) written++;
  }
};

// --- a unit ---

class Unit : public index::IndexDataConsumer {
public:
  Unit(Shared &shared, CompilerInstance &ci, int number)
      : shared(shared), ci(ci), sm(ci.getSourceManager()), number(number) {}

  // The file of an inclusion. The unit that enters a file first owns it.
  File *file(FileID fid) {
    if (fid == lastFid) return lastFile;
    auto [it, isNew] = byFid.try_emplace(fid, nullptr);
    if (isNew)
      if (auto entry = sm.getFileEntryRefForID(fid)) it->second = open(*entry, fid);
    lastFid = fid;
    return lastFile = it->second;
  }

  File *ownedFile(FileID fid) {
    File *f = file(fid);
    return f && f->owned ? f : nullptr;
  }

  // --- links ---

  void macroLink(SourceLocation at, const MacroInfo *mi) {
    if (!at.isFileID()) return;
    auto [fid, offset] = sm.getDecomposedLoc(at);
    File *f = ownedFile(fid);
    if (!f || !mi) return;
    auto [it, isNew] = macroTargets.try_emplace(mi, NoTarget);
    if (isNew)
      if (Place p = place(mi->getDefinitionLoc()); p.valid()) it->second = target({0, p});
    if (it->second != NoTarget) f->links.push_back({offset, Link::Macro, it->second});
  }

  void macroDefined(const Token &name, const MacroInfo *mi) {
    if (!name.getLocation().isFileID()) return;
    auto [fid, offset] = sm.getDecomposedLoc(name.getLocation());
    File *f = ownedFile(fid);
    if (!f) return;
    macroLink(name.getLocation(), mi);
    f->defines.push_back({offset, uint32_t(sm.getFileOffset(mi->getDefinitionEndLoc())), mi->isFunctionLike(), mi->tokens_empty()});
  }

  bool handleDeclOccurrence(const Decl *d, index::SymbolRoleSet roles, ArrayRef<index::SymbolRelation> relations,
                            SourceLocation loc, ASTNodeInfo) override {
    using index::SymbolRole;
    auto has = [&](SymbolRole r) { return bool(roles & index::SymbolRoleSet(r)); };
    if (has(SymbolRole::Implicit) || isa<NamespaceDecl>(d) || loc.isInvalid()) return true;
    loc = pastTilde(sm.getFileLoc(loc));
    auto [fid, offset] = sm.getDecomposedLoc(loc);
    File *f = ownedFile(fid);
    if (!f) return true;

    bool isDefinition = has(SymbolRole::Definition), isDeclaration = isDefinition || has(SymbolRole::Declaration);
    if (isDeclaration && !isLocal(d))
      if (uint64_t usr = usrOf(d)) found.push_back({usr, isDefinition, {f->info->id, offset}});
    // the name of a function in its prototype is plain text
    if (isDeclaration && !isDefinition && isa<FunctionDecl, FunctionTemplateDecl>(d) && !d->getDeclContext()->isRecord())
      return true;

    if (!isDeclaration && !isNamed(cast<NamedDecl>(d), f->code.substr(offset))) return true;

    uint32_t t = targetOf(d);
    if (t != NoTarget)
      f->links.push_back({offset,
                          isDeclaration                ? Link::Declaration
                          : isa<CXXConstructorDecl>(d) ? Link::Constructor
                                                       : Link::Reference,
                          t, isDeclaration ? NoTarget : contextOf(relations)});
    return true;
  }

  // --- the end of the unit ---

  void finishUnit(ASTContext *ctx) {
    std::vector<File *> owned;
    for (auto &[info, f] : files)
      if (f->owned) owned.push_back(f.get());
    if (owned.empty()) return;

    for (File *f : owned) {
      if (f->code.size() > shared.options.maxFileLen) {
        shared.log("file too long: " + f->info->absPath);
        f->owned = false;
        continue;
      }
      lexFile(*f, sm, ci.getPreprocessor());
    }
    lastFid = FileID();
    if (ctx) {
      std::vector<const Decl *> toIndex;
      visit(ctx->getTranslationUnitDecl(), false, toIndex);
      index::IndexingOptions opts;
      opts.SystemSymbolFilter = index::IndexingOptions::SystemSymbolFilterKind::All;
      opts.IndexFunctionLocals = true;
      opts.IndexParametersInDeclarations = true;
      opts.IndexTemplateParameters = true;
      opts.IndexMacros = false;
      index::indexTopLevelDecls(*ctx, ci.getPreprocessor(), toIndex, *this, opts);
    }

    // all of it at once, at the end: nothing of a unit that crashed is written
    std::vector<FileOutput> outputs;
    for (File *f : owned) {
      if (!f->owned || f->tokens.empty()) continue;
      addDefines(*f);
      arrange(f->groups, *f);
      outputs.push_back(output(*f));
    }
    for (const Found &s : found) shared.symbols.add(s.usr, s.isDefinition, s.place);
    for (const FileOutput &o : outputs) shared.output.add(o);
  }

private:
  static constexpr uint32_t NoTarget = OutToken::NoTarget;

  Shared &shared;
  CompilerInstance &ci;
  SourceManager &sm;
  const int number;

  std::map<SourceFile *, std::unique_ptr<File>> files;
  llvm::DenseMap<FileID, File *> byFid;
  FileID lastFid;
  File *lastFile = nullptr;

  std::vector<Target> targets;
  llvm::DenseMap<const Decl *, uint32_t> declTargets;
  llvm::DenseMap<const MacroInfo *, uint32_t> macroTargets;
  std::vector<std::string> contexts;
  llvm::DenseMap<const Decl *, uint32_t> declContexts;
  struct Found { uint64_t usr; bool isDefinition; Place place; };
  std::vector<Found> found;

  File *open(FileEntryRef entry, FileID fid) {
    llvm::SmallString<256> path(entry.getName());
    sm.getFileManager().makeAbsolutePath(path);
    if (path == HeadersName) return nullptr;
    SourceFile *info = shared.files.get(path);
    if (!info->indexed) return nullptr;
    auto &f = files[info];
    if (f) return f.get();

    f = std::make_unique<File>();
    f->info = info;
    f->fid = fid;
    int nobody = -1;
    // a header parsed for this unit by another is not in the unit's own tree
    f->owned = !sm.isLoadedFileID(fid) && (info->owner.compare_exchange_strong(nobody, number) || nobody == number);
    if (!f->owned && info->alternative.load(std::memory_order_relaxed) < 0) {
      nobody = -1;
      info->alternative.compare_exchange_strong(nobody, number);
    }
    if (f->owned) f->code = sm.getBufferData(fid);
    return f.get();
  }

  Place place(SourceLocation loc) {
    if (loc.isInvalid()) return {};
    auto [fid, offset] = sm.getDecomposedLoc(pastTilde(sm.getFileLoc(loc)));
    File *f = file(fid);
    return f ? Place{f->info->id, offset} : Place{};
  }

  // The name of a destructor starts with the ~, but links are on identifiers.
  SourceLocation pastTilde(SourceLocation loc) {
    bool invalid = false;
    const char *c = sm.getCharacterData(loc, &invalid);
    if (invalid || *c != '~') return loc;
    unsigned n = 1;
    while (isWhitespace(c[n])) n++;
    return loc.getLocWithOffset(n);
  }

  // The declaration a reference is in, where that is not what the node is of:
  // a variable of a function, a member of a class.
  uint32_t contextOf(ArrayRef<index::SymbolRelation> relations) {
    for (const index::SymbolRelation &r : relations) {
      if (!(r.Roles & index::SymbolRoleSet(index::SymbolRole::RelationContainedBy))) continue;
      auto *d = dyn_cast<NamedDecl>(r.RelatedSymbol);
      if (!d || !(isa<FieldDecl>(d) || (isa<VarDecl>(d) && isLocal(d)))) return NoTarget;
      auto [it, isNew] = declContexts.try_emplace(d, NoTarget);
      if (isNew && d->getIdentifier()) {
        it->second = contexts.size();
        contexts.push_back(qualifiedName(d));
      }
      return it->second;
    }
    return NoTarget;
  }

  // Whether the code names what it refers to: conversions call constructors and
  // operators where something else is named.
  static bool isNamed(const NamedDecl *d, StringRef code) {
    StringRef name;
    if (auto *c = dyn_cast<CXXConstructorDecl>(d)) name = c->getParent()->getName();
    else if (isa<FunctionDecl, FunctionTemplateDecl>(d) && !isa<CXXDestructorDecl>(d) && !d->getDeclName().isIdentifier()) name = "operator";
    else return true;
    return code.consume_front(name) && (code.empty() || !isAsciiIdentifierContinue(code[0]));
  }

  uint32_t target(Target t) {
    targets.push_back(t);
    return targets.size() - 1;
  }

  static bool isLocal(const Decl *d) {
    return d->getParentFunctionOrMethod() || isa<ParmVarDecl, TemplateTypeParmDecl, NonTypeTemplateParmDecl, TemplateTemplateParmDecl>(d);
  }

  static uint64_t usrOf(const Decl *d) {
    llvm::SmallString<128> usr;
    return index::generateUSRForDecl(d, usr) ? 0 : llvm::xxh3_64bits(usr);
  }

  // What a link to a declaration should lead to, if the unit has it.
  static const Decl *definitionOf(const Decl *d) {
    if (auto *t = dyn_cast<TemplateDecl>(d); t && t->getTemplatedDecl() && !isa<ConceptDecl>(t)) d = t->getTemplatedDecl();
    if (auto *r = dyn_cast<CXXRecordDecl>(d))
      if (auto *pattern = r->getTemplateInstantiationPattern()) d = pattern;
    if (auto *f = dyn_cast<FunctionDecl>(d)) {
      if (auto *pattern = f->getTemplateInstantiationPattern()) f = pattern;
      return f->getDefinition();
    }
    if (auto *t = dyn_cast<TagDecl>(d)) return t->getDefinition();
    if (auto *v = dyn_cast<VarDecl>(d)) {
      if (auto *pattern = v->getTemplateInstantiationPattern()) v = pattern;
      if (auto *def = v->getDefinition()) return def;
      return v->getActingDefinition();
    }
    return d;
  }

  uint32_t targetOf(const Decl *d) {
    d = d->getCanonicalDecl();
    auto [it, isNew] = declTargets.try_emplace(d, NoTarget);
    if (!isNew) return it->second;

    uint32_t result = NoTarget;
    const Decl *def = isa<ParmVarDecl>(d) ? d : definitionOf(d);
    if (def)
      if (Place p = place(def->getLocation()); p.valid()) result = target({0, p});
    if (!def)
      if (uint64_t usr = usrOf(d)) result = target({usr, {}});
    return declTargets[d] = result;
  }

  // --- what makes a node ---

  // Collects the nodes of the files the unit owns, and the declarations to
  // look for links in.
  void visit(const DeclContext *dc, bool indexed, std::vector<const Decl *> &toIndex) {
    // without those of the shared headers
    for (const Decl *d : dc->noload_decls()) {
      if (d->isFromASTFile() || d->isImplicit() || d->getLocation().isInvalid()) continue;
      auto [fid, offset] = sm.getDecomposedLoc(sm.getExpansionLoc(d->getBeginLoc()));
      File *f = ownedFile(fid);
      bool indexThis = f && !indexed;
      if (indexThis) toIndex.push_back(d);
      if (isa<NamespaceDecl, LinkageSpecDecl, ExportDecl>(d))
        visit(cast<DeclContext>(d), indexed || indexThis, toIndex);
      else if (f)
        if (auto g = group(*f, fid, d)) f->groups.push_back(std::move(*g));
    }
  }

  // An offset in the inclusion, if the location is in it.
  std::optional<uint32_t> offsetIn(FileID fid, SourceLocation loc) {
    if (loc.isInvalid()) return {};
    auto [at, offset] = sm.getDecomposedLoc(sm.getFileLoc(loc));
    if (at != fid) return {};
    return offset;
  }

  static StringRef text(const File &f, const Tok &t) { return f.code.slice(t.offset, t.end); }

  static void foldBraces(const File &f, Group &g, std::optional<uint32_t> open, std::optional<uint32_t> close,
                         Fold::Style style = Fold::Braces) {
    if (!open || !close || *open >= *close) return;
    if (f.code[*open] != (style == Fold::Initializers ? ':' : '{') || f.code[*close] != '}') return;
    g.folds.push_back({style, *open, *close + 1});
  }

  static std::string nameOf(const NamedDecl *d) {
    // without the template's arguments
    if (auto *c = dyn_cast<CXXConstructorDecl>(d)) return c->getParent()->getNameAsString();
    if (auto *c = dyn_cast<CXXDestructorDecl>(d)) return "~" + c->getParent()->getNameAsString();
    return d->getNameAsString();
  }

  static std::string qualifiedName(const NamedDecl *d) {
    std::string name = nameOf(d);
    if (name.empty()) return name;
    for (const DeclContext *dc = d->getDeclContext(); dc; dc = dc->getParent())
      if (auto *parent = dyn_cast<NamedDecl>(dc))
        if (std::string p = nameOf(parent); !p.empty()) name = p + "::" + name;
    return name;
  }

  void addItem(Group &g, FileID fid, const NamedDecl *d, std::string key, QualType type) {
    if (key.empty() || key.size() >= 200) return;
    std::string typeName;
    if (!type.isNull()) typeName = type.getAsString(d->getASTContext().getPrintingPolicy());
    if (StringRef(typeName).contains("(unnamed ") || StringRef(typeName).contains("(anonymous ")) typeName.clear();
    makeUTF8(key);
    makeUTF8(typeName);
    uint32_t at = offsetIn(fid, d->getLocation()).value_or(g.begin);
    if (at < g.begin || at >= g.end) at = g.begin;
    g.items.push_back({ItemKind::Symbol, at, std::move(key), std::move(typeName)});
  }

  std::optional<Group> group(const File &f, FileID fid, const Decl *d) {
    const Decl *inner = d;
    if (auto *t = dyn_cast<TemplateDecl>(d); t && !isa<ConceptDecl>(d)) inner = t->getTemplatedDecl();
    auto *named = dyn_cast_or_null<NamedDecl>(inner);
    if (!named) return {};

    auto *function = dyn_cast<FunctionDecl>(inner);
    auto *variable = dyn_cast<VarDecl>(inner);
    auto *tag = dyn_cast<TagDecl>(inner);
    if (function) {
      if (!function->doesThisDeclarationHaveABody() || function->isDefaulted() || function->hasSkippedBody()) return {};
    } else if (variable) {
      if (variable->isThisDeclarationADefinition() == VarDecl::DeclarationOnly) return {};
    } else if (tag) {
      if (!tag->isThisDeclarationADefinition()) return {};
      if (auto *s = dyn_cast<ClassTemplateSpecializationDecl>(tag); s && !s->isExplicitSpecialization()) return {};
    } else if (!isa<TypedefNameDecl, ConceptDecl>(inner)) {
      return {};
    }

    Group g;
    if (!setExtent(f, fid, d, g)) return {};
    g.context = qualifiedName(named);
    ASTContext &ctx = d->getASTContext();

    if (function) {
      foldBody(f, fid, function, g);
      addItem(g, fid, function, g.context, function->getType());
    } else if (variable) {
      foldValue(f, fid, variable, g);
      if (variable->getIdentifier()) addItem(g, fid, variable, g.context, variable->getType());
    } else if (auto *e = dyn_cast_or_null<EnumDecl>(tag)) {
      foldBraces(f, g, offsetIn(fid, e->getBraceRange().getBegin()), offsetIn(fid, e->getBraceRange().getEnd()));
      QualType type = ctx.getTypeDeclType(e);
      addItem(g, fid, e, e->getLocation().isMacroID() ? writtenEnumName(f, g) : g.context, type);
      for (const EnumConstantDecl *c : e->enumerators()) addItem(g, fid, c, c->getNameAsString(), type);
    } else if (tag) {
      foldBraces(f, g, offsetIn(fid, tag->getBraceRange().getBegin()), offsetIn(fid, tag->getBraceRange().getEnd()));
      addItem(g, fid, tag, g.context, d == tag ? ctx.getTypeDeclType(tag) : QualType());
      if (auto *r = dyn_cast<CXXRecordDecl>(tag)) {
        for (const Decl *m : r->decls()) {
          const Decl *member = m;
          if (auto *t = dyn_cast<FunctionTemplateDecl>(m)) member = t->getTemplatedDecl();
          if (m->isImplicit() || !isa<CXXMethodDecl>(member)) continue;
          if (sm.getDecomposedLoc(sm.getExpansionLoc(m->getBeginLoc())).first != fid) continue;
          if (auto method = group(f, fid, m)) {
            method->memberOf = r->getNameAsString();
            g.inner.push_back(std::move(*method));
          }
        }
        g.isClass = r->isClass() || d != tag || !g.inner.empty();
      }
    } else {
      auto *alias = dyn_cast<TypedefNameDecl>(inner);
      addItem(g, fid, named, g.context, alias ? ctx.getTypeDeclType(alias) : QualType());
    }
    return g;
  }

  bool setExtent(const File &f, FileID fid, const Decl *d, Group &g) {
    auto [beginFid, begin] = sm.getDecomposedLoc(sm.getExpansionLoc(d->getBeginLoc()));
    if (beginFid != fid) return false;
    auto [endFid, end] = sm.getDecomposedLoc(sm.getExpansionRange(d->getEndLoc()).getEnd());
    // the end may be in a file included half way: the node goes on to the ;
    bool inInclude = false;
    while (endFid != fid) {
      SourceLocation include = sm.getIncludeLoc(endFid);
      if (include.isInvalid()) return false;
      std::tie(endFid, end) = sm.getDecomposedLoc(include);
      inInclude = true;
    }
    if (end < begin) return false;
    for (const Attr *a : d->attrs()) {
      auto [attrFid, at] = sm.getDecomposedLoc(sm.getExpansionLoc(a->getLocation()));
      if (attrFid == fid && at < begin && begin - at < 1000) begin = at;
    }
    const Tok *first = tokenAt(f.tokens, begin), *last = tokenAt(f.tokens, end);
    if (!first || !last) return false;
    if (inInclude)
      for (const Tok *t = last; t != f.tokens.data() + f.tokens.size(); ++t)
        if (text(f, *t) == ";") { last = t; break; }
    // [[ and __attribute__(( come before the attribute itself
    while (first != f.tokens.data() && (text(f, first[-1]) == "[" || (first->offset != begin && text(f, first[-1]) == "("))) --first;
    g.begin = first->offset;
    g.end = last->end;
    return true;
  }

  void foldBody(const File &f, FileID fid, const FunctionDecl *fn, Group &g) {
    const Stmt *body = fn->getBody();
    if (!body) return;
    auto open = offsetIn(fid, body->getBeginLoc()), close = offsetIn(fid, body->getEndLoc());
    if (!open || !close) return;
    if (auto *c = dyn_cast<CXXConstructorDecl>(fn)) {
      std::optional<uint32_t> first;
      for (const CXXCtorInitializer *i : c->inits())
        if (i->isWritten())
          if (auto at = offsetIn(fid, i->getSourceRange().getBegin()); at && (!first || *at < *first)) first = at;
      if (first) {
        size_t i = tokenFrom(f.tokens, *first);
        while (i && f.tokens[i - 1].type == TokenType::Comment) i--;
        if (i && text(f, f.tokens[i - 1]) == ":" && f.tokens[i - 1].offset > g.begin) {
          foldBraces(f, g, f.tokens[i - 1].offset, close, Fold::Initializers);
          return;
        }
      }
    }
    // the body may be a try block
    for (size_t i = tokenFrom(f.tokens, *open); i < f.tokens.size() && f.tokens[i].offset < *close; i++)
      if (text(f, f.tokens[i]) == "{") {
        foldBraces(f, g, f.tokens[i].offset, close);
        return;
      }
  }

  void foldValue(const File &f, FileID fid, const VarDecl *v, Group &g) {
    const Expr *init = v->getInit();
    if (!init) return;
    auto [at, begin] = sm.getDecomposedLoc(sm.getExpansionLoc(init->getBeginLoc()));
    size_t i = tokenFrom(f.tokens, begin);
    if (at != fid || i == 0 || i == f.tokens.size()) return;
    auto [endFid, end] = sm.getDecomposedLoc(sm.getExpansionRange(init->getEndLoc()).getEnd());
    const Tok *last = endFid == fid ? tokenAt(f.tokens, end) : nullptr;
    if (text(f, f.tokens[i]) == "{" && last && text(f, f.tokens[i - 1]) != "=") {
      foldBraces(f, g, f.tokens[i].offset, last->offset);
      return;
    }
    for (i--; i && f.tokens[i].type == TokenType::Comment; i--) {}
    if (text(f, f.tokens[i]) == "=" && f.tokens[i].offset > g.begin)
      g.folds.push_back({Fold::Value, f.tokens[i].offset, last ? last->end : g.end});
  }

  // The name of an enum with macros in it, as it is in the code.
  static std::string writtenEnumName(const File &f, const Group &g) {
    std::string name;
    for (size_t i = tokenFrom(f.tokens, g.begin) + 1; i < f.tokens.size() && f.tokens[i].offset < g.end; i++) {
      StringRef t = text(f, f.tokens[i]);
      if (t == "{" || t == ":") break;
      if (f.tokens[i].type == TokenType::Comment || t == "class" || t == "struct") continue;
      if (!name.empty()) name += " ";
      name += t;
    }
    return name;
  }

  static void addDefines(File &f) {
    for (const File::Define &d : f.defines) {
      size_t name = tokenFrom(f.tokens, d.name);
      if (name < 2 || name == f.tokens.size()) continue;
      Group g;
      g.isMacro = true;
      g.begin = f.tokens[name - 2].offset;
      if (text(f, f.tokens[name - 2]) != "#") continue;
      size_t head = name;     // the last token of the name and parameters
      if (d.functionLike)
        while (head + 1 < f.tokens.size() && text(f, f.tokens[head]) != ")") head++;
      const Tok *last = tokenAt(f.tokens, d.end);
      g.end = std::max(f.tokens[head].end, last ? last->end : 0);
      if (!d.empty && head + 1 < f.tokens.size() && f.tokens[head + 1].offset < g.end)
        g.folds.push_back({Fold::Rest, f.tokens[head + 1].offset, g.end});
      g.context = text(f, f.tokens[name]).str();
      if (g.context.size() < 200) g.items.push_back({ItemKind::Macro, d.name, g.context, ""});
      f.groups.push_back(std::move(g));
    }
  }

  // Puts groups in the order of the file, and makes one of those that overlap:
  // declarations of one statement, or a file included more than once.
  static void arrange(std::vector<Group> &groups, const File &f) {
    std::stable_sort(groups.begin(), groups.end(), [](const Group &a, const Group &b) { return a.begin < b.begin; });
    std::vector<Group> out;
    for (Group &g : groups) {
      if (out.empty() || g.begin >= out.back().end) {
        out.push_back(std::move(g));
        continue;
      }
      Group &o = out.back();
      o.end = std::max(o.end, g.end);
      o.isClass |= g.isClass;
      if (o.context.empty()) o.context = g.context;
      auto append = [](auto &to, auto &from) { to.insert(to.end(), std::make_move_iterator(from.begin()), std::make_move_iterator(from.end())); };
      if (!g.isMacro) append(o.folds, g.folds);
      append(o.items, g.items);
      append(o.inner, g.inner);
    }
    groups = std::move(out);

    for (Group &g : groups) {
      arrange(g.inner, f);
      // a node as long as the one it is in would not be inside of it
      llvm::erase_if(g.inner, [&](const Group &i) { return i.begin <= g.begin || i.end > g.end; });
      std::stable_sort(g.folds.begin(), g.folds.end(), [](const Fold &a, const Fold &b) {
        return a.begin != b.begin ? a.begin < b.begin : a.end > b.end;
      });
      uint32_t end = 0;
      llvm::erase_if(g.folds, [&](const Fold &fold) {
        if (fold.begin < end) return true;
        end = fold.end;
        return false;
      });
      llvm::StringSet<> seen;
      llvm::erase_if(g.items, [&](const OutItem &i) { return !seen.insert(i.key).second; });
    }
  }

  FileOutput output(File &f) {
    std::vector<NodeWriter::Known> known(f.tokens.size());
    std::stable_sort(f.links.begin(), f.links.end(), [](const Link &a, const Link &b) {
      return a.offset != b.offset ? a.offset < b.offset : a.rank < b.rank;
    });
    FileOutput out;
    out.file = f.info;
    llvm::DenseMap<uint32_t, uint32_t> own;      // the unit's targets to the file's
    size_t i = 0;
    for (const Link &l : f.links) {
      while (i < f.tokens.size() && f.tokens[i].offset < l.offset) i++;
      if (i == f.tokens.size()) break;
      if (f.tokens[i].offset != l.offset || f.tokens[i].type != TokenType::Identifier || known[i].target != NoTarget) continue;
      auto [it, isNew] = own.try_emplace(l.target, out.targets.size());
      if (isNew) out.targets.push_back(targets[l.target]);
      known[i] = {it->second, l.context};
    }

    // an assembly file is one node
    if (ci.getLangOpts().AsmPreprocessor && llvm::sys::path::extension(f.info->path).lower() == ".s") f.groups.clear();
    NodeWriter w(f, known, contexts, out, shared.options.maxNodeLen);
    w.writeFile();
    if (w.truncated) shared.log("truncated, node too long: " + f.info->path);
    auto addItems = [&](const std::vector<Group> &groups, auto &self) -> void {
      for (const Group &g : groups) {
        out.items.insert(out.items.end(), g.items.begin(), g.items.end());
        self(g.inner, self);
      }
    };
    addItems(f.groups, addItems);
    return out;
  }
};

// --- the compiler's side ---

class MacroCallbacks : public PPCallbacks {
public:
  MacroCallbacks(Unit &unit, ErrorLog &errors, const SourceManager &sm) : unit(unit), errors(errors), sm(sm) {}

  void FileChanged(SourceLocation loc, FileChangeReason reason, SrcMgr::CharacteristicKind, FileID) override {
    if (reason == EnterFile) unit.file(sm.getFileID(loc));
  }
  void InclusionDirective(SourceLocation at, const Token &, StringRef name, bool angled, CharSourceRange, OptionalFileEntryRef file,
                          StringRef, StringRef, const Module *, SrcMgr::CharacteristicKind) override {
    if (file) return;
    PresumedLoc p = sm.getPresumedLoc(at);
    if (p.isValid())
      errors.add(("expected #include to point to a file: " + Twine(p.getFilename()) + ":" + Twine(p.getLine()) + " " +
                  (angled ? "<" : "\"") + name + (angled ? ">" : "\"")).str());
  }
  void MacroDefined(const Token &name, const MacroDirective *md) override { unit.macroDefined(name, md->getMacroInfo()); }
  void MacroExpands(const Token &name, const MacroDefinition &md, SourceRange, const MacroArgs *) override { link(name, md); }
  void MacroUndefined(const Token &name, const MacroDefinition &md, const MacroDirective *) override { link(name, md); }
  void Defined(const Token &name, const MacroDefinition &md, SourceRange) override { link(name, md); }
  void Ifdef(SourceLocation, const Token &name, const MacroDefinition &md) override { link(name, md); }
  void Ifndef(SourceLocation, const Token &name, const MacroDefinition &md) override { link(name, md); }

private:
  Unit &unit;
  ErrorLog &errors;
  const SourceManager &sm;
  void link(const Token &name, const MacroDefinition &md) { unit.macroLink(name.getLocation(), md.getMacroInfo()); }
};

class Consumer : public ASTConsumer {
public:
  Consumer(Unit &unit, const SourceManager &sm, bool allOrNothing) : unit(unit), sm(sm), allOrNothing(allOrNothing) {}
  void HandleTranslationUnit(ASTContext &ctx) override {
    if (!allOrNothing || !ctx.getDiagnostics().hasErrorOccurred()) unit.finishUnit(&ctx);
  }
  // Bodies are only of use in the files whose nodes the unit writes. Those the
  // compiler needs to go on (constexpr, auto) it parses all the same.
  bool shouldSkipFunctionBody(Decl *d) override {
    return !unit.ownedFile(sm.getFileID(sm.getExpansionLoc(d->getLocation())));
  }

private:
  Unit &unit;
  const SourceManager &sm;
  const bool allOrNothing;
};

class HeadersConsumer : public PCHGenerator {
public:
  HeadersConsumer(Unit &unit, CompilerInstance &ci, std::shared_ptr<PCHBuffer> buffer, const std::vector<std::string> &includes,
                  llvm::StringSet<> &unguarded)
      : PCHGenerator(ci.getPreprocessor(), ci.getModuleCache(), ParsedName, "", buffer, {}), unit(unit), ci(ci), includes(includes),
        unguarded(unguarded) {}
  void HandleTranslationUnit(ASTContext &ctx) override {
    for (const std::string &i : includes) {
      auto file = ci.getFileManager().getOptionalFileRef(i);
      if (!file || !ci.getPreprocessor().getHeaderSearchInfo().isFileMultipleIncludeGuarded(*file)) unguarded.insert(i);
    }
    if (!unguarded.empty() || ctx.getDiagnostics().hasErrorOccurred()) return;
    PCHGenerator::HandleTranslationUnit(ctx);
    if (hasEmittedPCH()) unit.finishUnit(&ctx);
  }
  bool shouldSkipFunctionBody(Decl *d) override {
    const SourceManager &sm = ci.getSourceManager();
    return !unit.ownedFile(sm.getFileID(sm.getExpansionLoc(d->getLocation())));
  }

private:
  Unit &unit;
  CompilerInstance &ci;
  const std::vector<std::string> &includes;
  llvm::StringSet<> &unguarded;
};

class Action : public ASTFrontendAction {
public:
  Action(Shared &shared, ErrorLog &errors, int number, bool allOrNothing)
      : shared(shared), errors(errors), number(number), allOrNothing(allOrNothing) {}

  // As for a precompiled header: templates are not instantiated at the end.
  TranslationUnitKind getTranslationUnitKind() override { return TU_Prefix; }

protected:
  bool BeginSourceFileAction(CompilerInstance &ci) override {
    unit = std::make_unique<Unit>(shared, ci, number);
    ci.getPreprocessor().addPPCallbacks(std::make_unique<MacroCallbacks>(*unit, errors, ci.getSourceManager()));
    return true;
  }
  std::unique_ptr<ASTConsumer> CreateASTConsumer(CompilerInstance &ci, StringRef) override {
    return std::make_unique<Consumer>(*unit, ci.getSourceManager(), allOrNothing);
  }
  std::unique_ptr<Unit> unit;

private:
  Shared &shared;
  ErrorLog &errors;
  const int number;
  const bool allOrNothing;
};

class HeadersAction : public Action {
public:
  HeadersAction(Shared &shared, ErrorLog &errors, int number, const std::vector<std::string> &includes)
      : Action(shared, errors, number, true), includes(includes) {}

  std::shared_ptr<PCHBuffer> buffer = std::make_shared<PCHBuffer>();
  llvm::StringSet<> unguarded;

protected:
  std::unique_ptr<ASTConsumer> CreateASTConsumer(CompilerInstance &ci, StringRef) override {
    buffer->IsComplete = false;
    return std::make_unique<HeadersConsumer>(*unit, ci, buffer, includes, unguarded);
  }

private:
  const std::vector<std::string> &includes;
};

class AsmAction : public PreprocessorFrontendAction {
public:
  AsmAction(Shared &shared, ErrorLog &errors, int number) : shared(shared), errors(errors), number(number) {}

protected:
  void ExecuteAction() override {
    CompilerInstance &ci = getCompilerInstance();
    Preprocessor &pp = ci.getPreprocessor();
    Unit unit(shared, ci, number);
    pp.addPPCallbacks(std::make_unique<MacroCallbacks>(unit, errors, ci.getSourceManager()));
    pp.EnterMainSourceFile();
    Token t;
    do pp.Lex(t);
    while (t.isNot(tok::eof));
    unit.finishUnit(nullptr);
  }

private:
  Shared &shared;
  ErrorLog &errors;
  const int number;
};

} // namespace

void ErrorLog::HandleDiagnostic(DiagnosticsEngine::Level level, const Diagnostic &d) {
  DiagnosticConsumer::HandleDiagnostic(level, d);
  if (level < DiagnosticsEngine::Error || lines.size() >= 20) return;
  llvm::SmallString<256> message;
  d.FormatDiagnostic(message);
  std::string at;
  if (d.hasSourceManager() && d.getLocation().isValid()) {
    PresumedLoc p = d.getSourceManager().getPresumedLoc(d.getLocation());
    if (p.isValid()) at = std::string(p.getFilename()) + ":" + std::to_string(p.getLine()) + ":" + std::to_string(p.getColumn()) + ": ";
  }
  // which it is made an error to go on after
  bool fatal = level == DiagnosticsEngine::Fatal || d.getID() == diag::err_pp_file_not_found;
  lines.push_back((at + (fatal ? "fatal error: " : "error: ") + message).str());
}

void ErrorLog::flush() {
  for (const std::string &line : lines) shared.log(line);
  lines.clear();
}

// `action` gets what is parsed as `invocation` says; false if the end was not
// reached.
static bool parse(CompilerInvocation &invocation, StringRef directory, ArrayRef<llvm::MemoryBufferRef> inMemory,
                  ErrorLog &errors, FrontendAction &action, CompilerInstance &ci) {
  llvm::IntrusiveRefCntPtr<llvm::vfs::OverlayFileSystem> fs(new llvm::vfs::OverlayFileSystem(llvm::vfs::createPhysicalFileSystem()));
  if (!inMemory.empty()) {
    llvm::IntrusiveRefCntPtr<llvm::vfs::InMemoryFileSystem> memory(new llvm::vfs::InMemoryFileSystem);
    for (const llvm::MemoryBufferRef &file : inMemory) memory->addFileNoOwn(file.getBufferIdentifier(), 0, file);
    fs->pushOverlay(memory);
  }
  if (!directory.empty()) fs->setCurrentWorkingDirectory(directory);

  ci.setInvocation(std::make_shared<CompilerInvocation>(invocation));
  ci.createDiagnostics(&errors, /*ShouldOwnClient=*/false);
  ci.getDiagnostics().setFatalsAsError(true);
  ci.createFileManager(fs);
  if (!ci.createTarget() || !action.BeginSourceFile(ci, ci.getFrontendOpts().Inputs[0])) return false;
  if (llvm::Error e = action.Execute()) {
    errors.add(toString(std::move(e)));
    return false;
  }
  action.EndSourceFile();
  return true;
}

ScanResult scanUnit(Shared &shared, const UnitPlan &plan, int number, const SharedHeaders *headers) {
  if (!plan.invocation) return ScanResult::Failed;
  ErrorLog errors(shared);
  CompilerInstance ci;
  bool isAsm = plan.invocation->getFrontendOpts().Inputs[0].getKind().getLanguage() == Language::Asm;
  std::unique_ptr<FrontendAction> action;
  if (isAsm) action = std::make_unique<AsmAction>(shared, errors, number);
  else action = std::make_unique<Action>(shared, errors, number, /*allOrNothing=*/bool(headers));

  bool done;
  if (headers) {
    CompilerInvocation invocation(*plan.invocation);
    PreprocessorOptions &pp = invocation.getPreprocessorOpts();
    pp.ImplicitPCHInclude = ParsedName;
    pp.DisablePCHOrModuleValidation = DisableValidationForModuleKind::All;
    done = parse(invocation, plan.directory,
                 {{headers->code, HeadersName}, {StringRef(headers->parsed.data(), headers->parsed.size()), ParsedName}}, errors, *action, ci);
    if (!done || ci.getDiagnostics().hasErrorOccurred()) {
      return ScanResult::WithoutSharing;
    }
  } else {
    done = parse(*plan.invocation, plan.directory, {}, errors, *action, ci);
  }
  // errors in the code do not matter, only whether the end was reached
  errors.flush();
  return done ? ScanResult::Done : ScanResult::Failed;
}

bool scanHeaders(Shared &shared, SharedHeaders &headers, int number) {
  // once more if some turn out to be meant for more than one inclusion
  for (int attempt = 0; attempt < 2 && !headers.includes.empty(); attempt++) {
    headers.code.clear();
    for (const std::string &i : headers.includes) headers.code += "#include \"" + i + "\"\n";

    CompilerInvocation invocation(*headers.invocation);
    FrontendOptions &frontend = invocation.getFrontendOpts();
    frontend.Inputs[0] = FrontendInputFile(HeadersName, frontend.Inputs[0].getKind());
    frontend.ProgramAction = frontend::GeneratePCH;

    ErrorLog errors(shared);      // which the units have too, if they matter
    CompilerInstance ci;
    HeadersAction action(shared, errors, number, headers.includes);
    if (!parse(invocation, headers.directory, {{headers.code, HeadersName}}, errors, action, ci)) return false;
    if (action.buffer->IsComplete && action.unguarded.empty()) {
      headers.parsed = std::move(action.buffer->Data);
      return true;
    }
    if (action.unguarded.empty()) return false;
    llvm::erase_if(headers.includes, [&](const std::string &i) { return action.unguarded.contains(i); });
  }
  return false;
}
