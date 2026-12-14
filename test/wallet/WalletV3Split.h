#pragma once

// Splits a whole-wallet manifest -- the pre-v3 shape, `{"items":[{..."pages":[...]}]}`
// -- into the manifest v3 files: a root, list pages and chunks (parent repo
// docs/wallet-format.md, section 8).
//
// **Test and host-tool only.** The device never sees the old shape and has no
// reader for it (T-2124, decision 1). This exists so a test can state a wallet
// the way a person reads one -- items, their pages, their levels -- and still
// run it through the real three-file reader, and so `wallet_preview
// --synth-grey` can write a tree the device's reader opens. The layout rules are
// walletgen's (`split_manifest`): compact JSON, ids that are sha256 prefixes of
// the exact bytes, `item` and `page` first in every page record.
//
// One deliberate freedom walletgen does not take: the split is chosen by the
// caller (items per list page, one chunk per item or one for all), so a test can
// put a document across chunk and list-page boundaries on purpose.

#include <sys/stat.h>

#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "StreamingJsonParser.h"
#include "WalletCrypto.h"
#include "WalletError.h"
#include "WalletManifestParser.h"
#include "WalletManifestReader.h"
#include "WalletSha256.h"

namespace wallet {
namespace host {

// A small JSON tree, enough to move the old shape's values into the new one.
struct JNode {
  enum Type { Obj, Arr, Str, Num, Bool, Null } type = Null;
  std::string text;  // Str (unescaped) or Num (verbatim)
  bool flag = false;
  std::vector<std::pair<std::string, JNode>> fields;
  std::vector<JNode> items;

  const JNode* get(const std::string& key) const {
    for (const auto& kv : fields) {
      if (kv.first == key) return &kv.second;
    }
    return nullptr;
  }
};

class JBuilder {
 public:
  bool parse(const std::string& json, JNode& out) {
    JsonCallbacks cb{};
    cb.ctx = this;
    cb.onKey = [](void* c, const char* k, size_t n) { static_cast<JBuilder*>(c)->key_.assign(k, n); };
    cb.onString = [](void* c, const char* v, size_t n) {
      JNode node;
      node.type = JNode::Str;
      node.text.assign(v, n);
      static_cast<JBuilder*>(c)->add(std::move(node));
    };
    cb.onNumber = [](void* c, const char* v, size_t n) {
      JNode node;
      node.type = JNode::Num;
      node.text.assign(v, n);
      static_cast<JBuilder*>(c)->add(std::move(node));
    };
    cb.onBool = [](void* c, bool v) {
      JNode node;
      node.type = JNode::Bool;
      node.flag = v;
      static_cast<JBuilder*>(c)->add(std::move(node));
    };
    cb.onNull = [](void* c) { static_cast<JBuilder*>(c)->add(JNode{}); };
    cb.onObjectStart = [](void* c) { static_cast<JBuilder*>(c)->open(JNode::Obj); };
    cb.onArrayStart = [](void* c) { static_cast<JBuilder*>(c)->open(JNode::Arr); };
    cb.onObjectEnd = [](void* c) { static_cast<JBuilder*>(c)->close(); };
    cb.onArrayEnd = [](void* c) { static_cast<JBuilder*>(c)->close(); };
    StreamingJsonParser p(cb);
    p.feed(json.data(), json.size());
    if (p.hasError() || !done_) return false;
    out = std::move(root_);
    return true;
  }

 private:
  void add(JNode node) {
    if (stack_.empty()) return;
    JNode* top = stack_.back();
    if (top->type == JNode::Obj) {
      top->fields.emplace_back(key_, std::move(node));
    } else {
      top->items.push_back(std::move(node));
    }
  }
  void open(JNode::Type type) {
    JNode node;
    node.type = type;
    if (stack_.empty()) {
      root_ = std::move(node);
      stack_.push_back(&root_);
      return;
    }
    JNode* top = stack_.back();
    if (top->type == JNode::Obj) {
      top->fields.emplace_back(key_, std::move(node));
      stack_.push_back(&top->fields.back().second);
    } else {
      top->items.push_back(std::move(node));
      stack_.push_back(&top->items.back());
    }
  }
  void close() {
    if (!stack_.empty()) stack_.pop_back();
    if (stack_.empty()) done_ = true;
  }

  JNode root_;
  std::vector<JNode*> stack_;
  std::string key_;
  bool done_ = false;
};

inline void jsonEscape(const std::string& in, std::string& out) {
  out.push_back('"');
  for (const char c : in) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(c);
    } else if (static_cast<unsigned char>(c) < 0x20) {
      char buf[8];
      std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
      out += buf;
    } else {
      out.push_back(c);
    }
  }
  out.push_back('"');
}

inline void writeCompact(const JNode& n, std::string& out) {
  switch (n.type) {
    case JNode::Obj: {
      out.push_back('{');
      bool first = true;
      for (const auto& kv : n.fields) {
        if (!first) out.push_back(',');
        first = false;
        jsonEscape(kv.first, out);
        out.push_back(':');
        writeCompact(kv.second, out);
      }
      out.push_back('}');
      break;
    }
    case JNode::Arr: {
      out.push_back('[');
      for (size_t i = 0; i < n.items.size(); ++i) {
        if (i > 0) out.push_back(',');
        writeCompact(n.items[i], out);
      }
      out.push_back(']');
      break;
    }
    case JNode::Str:
      jsonEscape(n.text, out);
      break;
    case JNode::Num:
      out += n.text;
      break;
    case JNode::Bool:
      out += n.flag ? "true" : "false";
      break;
    case JNode::Null:
      out += "null";
      break;
  }
}

inline std::string idOf(const std::string& bytes) {
  Sha256 h;
  h.update(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size());
  uint8_t d[kSha256Bytes];
  h.finish(d);
  char hex[kFileIdBufBytes];
  for (size_t i = 0; i < kManifestFileIdLen; ++i) std::snprintf(hex + 2 * i, 3, "%02x", d[i]);
  return std::string(hex, kManifestFileIdLen * 2);
}

inline JNode str(const std::string& s) {
  JNode n;
  n.type = JNode::Str;
  n.text = s;
  return n;
}
inline JNode num(unsigned long v) {
  JNode n;
  n.type = JNode::Num;
  n.text = std::to_string(v);
  return n;
}

// The v3 files of one wallet: "root", "l/<id>", "m/<id>" -> plaintext bytes.
struct V3Tree {
  std::map<std::string, std::string> files;
  bool ok = false;
  // Fed in bites of this many bytes, so a test can push the parser's chunk
  // boundaries through every token (the old tests' `feedChunked`).
  size_t bite = 256;
  unsigned opened = 0;
  std::vector<std::string> lists;   // ids, in root order
  std::vector<std::string> chunks;  // ids, in creation order
};

struct SplitOptions {
  // Documents per list page; 0 puts them all on one.
  size_t itemsPerList = 0;
  // One chunk per document (true), or every page in one chunk (false).
  bool chunkPerItem = false;
};

// Splits `legacyJson`. Items without an "id" get "000000000000000N" (N = index
// + 1), so a test written before ids existed still names its documents. The
// root's formatVersion is always 3; walletVersion and panel are carried over.
inline V3Tree splitLegacy(const std::string& legacyJson, SplitOptions opt = {}) {
  V3Tree tree;
  JNode legacy;
  JBuilder builder;
  if (!builder.parse(legacyJson, legacy) || legacy.type != JNode::Obj) return tree;
  const JNode* itemsNode = legacy.get("items");
  // First pass: chunk records per item.
  struct ItemPlan {
    JNode entry;
    std::string id;
    std::vector<JNode> records;
    unsigned codes = 0;
    std::vector<unsigned> pageCodes;
  };
  std::vector<ItemPlan> plans;
  if (itemsNode != nullptr && itemsNode->type == JNode::Arr) {
    for (size_t i = 0; i < itemsNode->items.size(); ++i) {
      const JNode& item = itemsNode->items[i];
      ItemPlan plan;
      plan.entry.type = JNode::Obj;
      const JNode* idNode = item.get("id");
      char fallback[17];
      std::snprintf(fallback, sizeof(fallback), "%016zx", i + 1);
      plan.id = idNode != nullptr && idNode->type == JNode::Str ? idNode->text : std::string(fallback);
      bool sawId = false;
      for (const auto& kv : item.fields) {
        if (kv.first == "pages" || kv.first == "sortOrder") continue;
        if (kv.first == "id") sawId = true;
        plan.entry.fields.push_back(kv);
      }
      if (!sawId) plan.entry.fields.insert(plan.entry.fields.begin(), {"id", str(plan.id)});
      const JNode* pages = item.get("pages");
      unsigned n = 0;
      if (pages != nullptr && pages->type == JNode::Arr) {
        for (const JNode& page : pages->items) {
          JNode rec;
          rec.type = JNode::Obj;
          rec.fields.push_back({"item", str(plan.id)});
          rec.fields.push_back({"page", num(n)});
          for (const auto& kv : page.fields) rec.fields.push_back(kv);
          const JNode* codes = page.get("codes");
          const unsigned c = codes != nullptr && codes->type == JNode::Arr ? codes->items.size() : 0;
          plan.pageCodes.push_back(c);
          plan.codes += c;
          plan.records.push_back(std::move(rec));
          ++n;
        }
      }
      plan.entry.fields.push_back({"pageCount", num(n)});
      plan.entry.fields.push_back({"codeCount", num(plan.codes)});
      plans.push_back(std::move(plan));
    }
  }

  // Chunks.
  auto emitChunk = [&](std::vector<JNode>& recs) -> std::string {
    JNode chunk;
    chunk.type = JNode::Obj;
    JNode arr;
    arr.type = JNode::Arr;
    arr.items = recs;
    chunk.fields.push_back({"pages", arr});
    std::string bytes;
    writeCompact(chunk, bytes);
    const std::string id = idOf(bytes);
    tree.files["m/" + id] = bytes;
    tree.chunks.push_back(id);
    return id;
  };
  std::vector<std::string> chunkOfItem(plans.size());
  if (opt.chunkPerItem) {
    for (size_t i = 0; i < plans.size(); ++i) {
      if (!plans[i].records.empty()) chunkOfItem[i] = emitChunk(plans[i].records);
    }
  } else {
    std::vector<JNode> all;
    for (auto& plan : plans) all.insert(all.end(), plan.records.begin(), plan.records.end());
    if (!all.empty()) {
      const std::string id = emitChunk(all);
      for (size_t i = 0; i < plans.size(); ++i) chunkOfItem[i] = id;
    }
  }
  for (size_t i = 0; i < plans.size(); ++i) {
    JNode runs;
    runs.type = JNode::Arr;
    if (!plans[i].records.empty()) {
      JNode run;
      run.type = JNode::Arr;
      run.items = {str(chunkOfItem[i]), num(0), num(plans[i].records.size()), num(plans[i].codes)};
      runs.items.push_back(run);
    }
    plans[i].entry.fields.push_back({"runs", runs});
  }

  // List pages and root.
  JNode lists;
  lists.type = JNode::Arr;
  const size_t per = opt.itemsPerList == 0 ? (plans.empty() ? 1 : plans.size()) : opt.itemsPerList;
  for (size_t at = 0; at < plans.size(); at += per) {
    JNode page;
    page.type = JNode::Obj;
    JNode arr;
    arr.type = JNode::Arr;
    for (size_t i = at; i < plans.size() && i < at + per; ++i) arr.items.push_back(plans[i].entry);
    page.fields.push_back({"items", arr});
    std::string bytes;
    writeCompact(page, bytes);
    const std::string id = idOf(bytes);
    tree.files["l/" + id] = bytes;
    tree.lists.push_back(id);
    JNode pair;
    pair.type = JNode::Arr;
    pair.items = {str(id), num(arr.items.size())};
    lists.items.push_back(pair);
  }
  JNode root;
  root.type = JNode::Obj;
  root.fields.push_back({"formatVersion", num(3)});
  const JNode* wv = legacy.get("walletVersion");
  root.fields.push_back({"walletVersion", wv != nullptr ? *wv : num(1)});
  if (const JNode* panel = legacy.get("panel")) root.fields.push_back({"panel", *panel});
  root.fields.push_back({"lists", lists});
  std::string rootBytes;
  writeCompact(root, rootBytes);
  tree.files["root"] = rootBytes;
  tree.ok = true;
  return tree;
}

inline bool memoryFeed(void* ctx, const ManifestKind kind, const char* id, ManifestParser& parser, Error& error) {
  auto* tree = static_cast<V3Tree*>(ctx);
  std::string key =
      kind == ManifestKind::Root ? std::string("root") : std::string(kind == ManifestKind::List ? "l/" : "m/") + id;
  const auto it = tree->files.find(key);
  if (it == tree->files.end()) {
    error = kind == ManifestKind::Root ? Error::NoManifest : Error::ManifestPartMissing;
    return false;
  }
  ++tree->opened;
  if (kind != ManifestKind::Root && idOf(it->second) != id) {
    error = Error::ManifestAuth;
    return false;
  }
  const std::string& bytes = it->second;
  const size_t bite = tree->bite == 0 ? 1 : tree->bite;
  for (size_t at = 0; at < bytes.size(); at += bite) {
    parser.feed(bytes.data() + at, bytes.size() - at < bite ? bytes.size() - at : bite);
  }
  error = Error::None;
  return true;
}

inline ManifestSource memorySource(V3Tree& tree) {
  ManifestSource src;
  src.ctx = &tree;
  src.feed = memoryFeed;
  return src;
}

// Writes a V3Tree as a cleartext tree on disk (index.json, l/, m/), which is
// what walletgen writes without --key and what WalletTreeSource reads.
inline bool writeTreeToDir(const V3Tree& tree, const std::string& dir) {
  for (const char* sub : {"/l", "/m"}) ::mkdir((dir + sub).c_str(), 0775);
  for (const auto& kv : tree.files) {
    const std::string path = kv.first == "root" ? dir + "/index.json" : dir + "/" + kv.first + ".json";
    FILE* fh = std::fopen(path.c_str(), "wb");
    if (fh == nullptr) return false;
    const bool ok = std::fwrite(kv.second.data(), 1, kv.second.size(), fh) == kv.second.size();
    std::fclose(fh);
    if (!ok) return false;
  }
  return true;
}

}  // namespace host
}  // namespace wallet
