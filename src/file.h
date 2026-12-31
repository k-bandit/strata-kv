// The only part of the engine that talks to the operating system.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace strata {

// Owns an OS file handle.
class FileHandle {
 public:
#ifdef _WIN32
  using Native = void*;
#else
  using Native = int;
#endif
  enum class Mode { kRead, kCreate, kLock };

  FileHandle(const std::filesystem::path& path, Mode mode);
  ~FileHandle();
  FileHandle(const FileHandle&) = delete;
  FileHandle& operator=(const FileHandle&) = delete;

  void write(std::string_view data);
  void sync();
  // Reads exactly n bytes. Does not move a shared cursor, so it is thread-safe.
  void read_at(std::uint64_t offset, char* out, std::size_t n) const;
  [[nodiscard]] std::uint64_t size() const;

 private:
  [[noreturn]] void fail(const char* what) const;
  std::filesystem::path path_;
  Native handle_;
};

// Append-only file with a user-space buffer.
class WritableFile {
 public:
  explicit WritableFile(const std::filesystem::path& path) : file_(path, FileHandle::Mode::kCreate) {}

  void append(std::string_view data);
  void flush();  // Hand buffered data to the OS.
  void sync();   // flush(), then force it to the device.

 private:
  FileHandle file_;
  std::string buffer_;
};

std::string read_file(const std::filesystem::path& path);

// Makes file creations, renames and deletions inside `dir` durable.
void sync_dir(const std::filesystem::path& dir);

// Replaces `path` with `data` so that a crash leaves either the old or new file.
void replace_file(const std::filesystem::path& path, std::string_view data);

}  // namespace strata
