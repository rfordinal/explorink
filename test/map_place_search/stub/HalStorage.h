#pragma once

#include <fcntl.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

// The part of lib/hal/HalStorage.h that MapCardWalk and HalFileSource use, over the
// host's own files, so the walk itself can be tested. Counts what is open.
using oflag_t = int;

class HalFile {
 public:
  static inline int openCount = 0;

  HalFile() = default;
  HalFile(HalFile&&) = default;
  HalFile& operator=(HalFile&&) = default;

  static HalFile at(const std::filesystem::path& path) {
    HalFile file;
    if (!std::filesystem::exists(path)) return file;
    file.impl_ = std::make_unique<Impl>();
    file.impl_->path = path;
    if (std::filesystem::is_directory(path)) {
      for (const auto& entry : std::filesystem::directory_iterator(path)) file.impl_->entries.push_back(entry.path());
      std::sort(file.impl_->entries.begin(), file.impl_->entries.end());
    } else {
      file.impl_->stream = std::fopen(path.c_str(), "rb");
    }
    return file;
  }

  bool isOpen() const { return impl_ != nullptr && impl_->open; }
  operator bool() const { return isOpen(); }
  bool isDirectory() const { return impl_->stream == nullptr; }
  size_t getName(char* out, size_t len) {
    const std::string name = impl_->path.filename().string();
    if (name.size() >= len) {
      out[0] = '\0';
      return 0;
    }
    std::strcpy(out, name.c_str());
    return name.size();
  }
  int read(void* buf, size_t len) { return static_cast<int>(std::fread(buf, 1, len, impl_->stream)); }
  bool seekSet(size_t offset) { return std::fseek(impl_->stream, static_cast<long>(offset), SEEK_SET) == 0; }
  HalFile openNextFile() {
    if (impl_->next >= impl_->entries.size()) return HalFile();
    return at(impl_->entries[impl_->next++]);
  }
  bool close() {
    impl_->shut();
    return true;
  }

 private:
  struct Impl {
    Impl() { ++openCount; }
    ~Impl() { shut(); }
    void shut() {
      if (!open) return;
      open = false;
      --openCount;
      if (stream != nullptr) std::fclose(stream);
    }
    std::filesystem::path path;
    std::vector<std::filesystem::path> entries;
    size_t next = 0;
    std::FILE* stream = nullptr;
    bool open = true;
  };
  std::unique_ptr<Impl> impl_;
};

struct HalStorage {
  HalFile open(const char* path, oflag_t = O_RDONLY) { return HalFile::at(path); }
};
inline HalStorage Storage;
