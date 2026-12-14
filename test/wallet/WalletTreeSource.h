#pragma once

// A manifest v3 tree on the host's disk as a ManifestSource (WalletManifestReader.h).
//
// The device's source is the card plus mbedtls (WalletStore.cpp, feedSealedFile);
// this one is a directory written by `tools/walletgen.py` plus OpenSSL. Both make
// the same checks in the same order, so a tree that opens here is a tree whose
// every file the device can open: the kind from the directory, the AAD from the
// name asked for, the id against the plaintext's hash.
//
// Without a key the tree is the cleartext form -- `index.json`, `l/<id>.json`,
// `m/<id>.json`, the exact plaintext a phone sends -- and only the hash is
// checked. Host-only: std::string, stdio.

#include <cstdio>
#include <string>
#include <vector>

#include "WalletCrypto.h"
#include "WalletCryptoHost.h"
#include "WalletError.h"
#include "WalletManifestParser.h"
#include "WalletManifestReader.h"
#include "WalletSha256.h"

namespace wallet {
namespace host {

struct TreeSource {
  std::string dir;
  const uint8_t* key = nullptr;  // null: a cleartext tree
  // How many files each kind opened, so a test can hold the "one file per
  // tile step" promise to account.
  unsigned opened[4] = {0, 0, 0, 0};
};

inline bool readFile(const std::string& path, std::vector<uint8_t>& out) {
  FILE* fh = std::fopen(path.c_str(), "rb");
  if (fh == nullptr) return false;
  out.clear();
  uint8_t buf[4096];
  for (;;) {
    const size_t got = std::fread(buf, 1, sizeof(buf), fh);
    if (got == 0) break;
    out.insert(out.end(), buf, buf + got);
  }
  std::fclose(fh);
  return true;
}

inline bool hashMatchesId(const uint8_t* data, size_t len, const char* idHex) {
  uint8_t raw[kManifestFileIdLen];
  if (!parseManifestFileId(idHex, raw)) return false;
  Sha256 h;
  h.update(data, len);
  uint8_t digest[kSha256Bytes];
  h.finish(digest);
  return std::memcmp(digest, raw, kManifestFileIdLen) == 0;
}

inline bool treeFeed(void* ctx, const ManifestKind kind, const char* id, ManifestParser& parser, Error& error) {
  auto* tree = static_cast<TreeSource*>(ctx);
  const bool sealed = tree->key != nullptr;
  const char* ext = sealed ? ".enc" : ".json";
  std::string path;
  if (kind == ManifestKind::Root) {
    path = tree->dir + (sealed ? "/index.enc" : "/index.json");
  } else {
    uint8_t raw[kManifestFileIdLen];
    if (!parseManifestFileId(id, raw)) {
      error = Error::ManifestUnreadable;
      return false;
    }
    path = tree->dir + (kind == ManifestKind::List ? "/l/" : "/m/") + id + ext;
  }
  std::vector<uint8_t> blob;
  if (!readFile(path, blob)) {
    error = kind == ManifestKind::Root ? Error::NoManifest : Error::ManifestPartMissing;
    return false;
  }
  ++tree->opened[static_cast<uint8_t>(kind)];
  std::vector<uint8_t> plain;
  if (sealed) {
    ManifestEnvelope env;
    if (!parseManifestEnvelope(blob.data(), blob.size(), kind, env)) {
      error = blob.size() > kMaxSealedManifestFileBytes ? Error::ManifestTooBig : Error::ManifestAuth;
      return false;
    }
    uint8_t raw[kManifestFileIdLen] = {0};
    if (kind != ManifestKind::Root) parseManifestFileId(id, raw);
    uint8_t aad[kManifestAadLen];
    buildManifestAad(blob.data(), kind == ManifestKind::Root ? nullptr : raw, aad);
    plain.resize(env.ciphertextLen);
    if (!gcmDecrypt(tree->key, env.nonce, kGcmNonceLen, blob.data() + env.tagOffset, kGcmTagLen,
                    blob.data() + env.ciphertextOffset, env.ciphertextLen, plain.data(), aad, sizeof(aad))) {
      error = Error::ManifestAuth;
      return false;
    }
  } else {
    if (blob.size() > kMaxManifestPlaintextBytes) {
      error = Error::ManifestTooBig;
      return false;
    }
    plain = blob;
  }
  if (kind != ManifestKind::Root && !hashMatchesId(plain.data(), plain.size(), id)) {
    error = Error::ManifestAuth;
    return false;
  }
  for (size_t at = 0; at < plain.size(); at += 256) {
    const size_t take = plain.size() - at < 256 ? plain.size() - at : 256;
    parser.feed(reinterpret_cast<const char*>(plain.data() + at), take);
  }
  error = Error::None;
  return true;
}

inline ManifestSource treeSource(TreeSource& tree) {
  ManifestSource src;
  src.ctx = &tree;
  src.feed = treeFeed;
  return src;
}

}  // namespace host
}  // namespace wallet
