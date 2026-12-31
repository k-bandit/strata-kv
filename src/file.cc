#include "file.h"

#include <algorithm>
#include <system_error>

#include "strata/db.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#endif

namespace strata {
namespace {
constexpr std::size_t kMaxIo = 1 << 30;
}

#ifdef _WIN32

void FileHandle::fail(const char* what) const {
  const auto code = static_cast<int>(GetLastError());
  throw Error(std::string(what) + " " + path_.string() + ": " + std::system_category().message(code));
}

FileHandle::FileHandle(const std::filesystem::path& path, Mode mode) : path_(path) {
  const DWORD access = mode == Mode::kRead ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE;
  const DWORD share = mode == Mode::kLock ? 0 : FILE_SHARE_READ | FILE_SHARE_DELETE;
  const DWORD create = mode == Mode::kRead ? OPEN_EXISTING : mode == Mode::kCreate ? CREATE_ALWAYS : OPEN_ALWAYS;
  handle_ = CreateFileW(path.c_str(), access, share, nullptr, create, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (handle_ == INVALID_HANDLE_VALUE) {
    fail(mode == Mode::kLock ? "database is already open, cannot lock" : "open");
  }
}

FileHandle::~FileHandle() { CloseHandle(handle_); }

void FileHandle::write(std::string_view data) {
  while (!data.empty()) {
    DWORD n = 0;
    if (!WriteFile(handle_, data.data(), static_cast<DWORD>(std::min(data.size(), kMaxIo)), &n, nullptr)) {
      fail("write");
    }
    data.remove_prefix(n);
  }
}

void FileHandle::sync() {
  if (!FlushFileBuffers(handle_)) fail("sync");
}

void FileHandle::read_at(std::uint64_t offset, char* out, std::size_t n) const {
  while (n > 0) {
    OVERLAPPED at{};
    at.Offset = static_cast<DWORD>(offset);
    at.OffsetHigh = static_cast<DWORD>(offset >> 32);
    DWORD got = 0;
    if (!ReadFile(handle_, out, static_cast<DWORD>(std::min(n, kMaxIo)), &got, &at)) {
      if (GetLastError() != ERROR_HANDLE_EOF) fail("read");
      got = 0;
    }
    if (got == 0) throw CorruptionError("file is shorter than expected: " + path_.string());
    out += got;
    offset += got;
    n -= got;
  }
}

std::uint64_t FileHandle::size() const {
  LARGE_INTEGER s;
  if (!GetFileSizeEx(handle_, &s)) fail("stat");
  return static_cast<std::uint64_t>(s.QuadPart);
}

// NTFS journals directory changes itself and has no directory fsync.
void sync_dir(const std::filesystem::path&) {}

static void rename_over(const std::filesystem::path& from, const std::filesystem::path& to) {
  if (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    throw Error("rename " + to.string() + ": " + std::system_category().message(static_cast<int>(GetLastError())));
  }
}

#else

void FileHandle::fail(const char* what) const {
  throw Error(std::string(what) + " " + path_.string() + ": " + std::generic_category().message(errno));
}

FileHandle::FileHandle(const std::filesystem::path& path, Mode mode) : path_(path) {
  const int flags = mode == Mode::kRead     ? O_RDONLY
                    : mode == Mode::kCreate ? O_RDWR | O_CREAT | O_TRUNC
                                            : O_RDWR | O_CREAT;
  handle_ = ::open(path.c_str(), flags | O_CLOEXEC, 0644);
  if (handle_ < 0) fail("open");
  if (mode == Mode::kLock && ::flock(handle_, LOCK_EX | LOCK_NB) != 0) {
    const int saved = errno;
    ::close(handle_);
    errno = saved;
    fail("database is already open, cannot lock");
  }
}

FileHandle::~FileHandle() { ::close(handle_); }

void FileHandle::write(std::string_view data) {
  while (!data.empty()) {
    const ssize_t n = ::write(handle_, data.data(), std::min(data.size(), kMaxIo));
    if (n < 0) {
      if (errno == EINTR) continue;
      fail("write");
    }
    data.remove_prefix(static_cast<std::size_t>(n));
  }
}

void FileHandle::sync() {
#ifdef __APPLE__
  // On macOS fsync() does not flush the drive's own cache.
  if (::fcntl(handle_, F_FULLFSYNC) == 0) return;
#endif
  if (::fsync(handle_) != 0) fail("sync");
}

void FileHandle::read_at(std::uint64_t offset, char* out, std::size_t n) const {
  while (n > 0) {
    const ssize_t got = ::pread(handle_, out, std::min(n, kMaxIo), static_cast<off_t>(offset));
    if (got < 0) {
      if (errno == EINTR) continue;
      fail("read");
    }
    if (got == 0) throw CorruptionError("file is shorter than expected: " + path_.string());
    out += got;
    offset += static_cast<std::uint64_t>(got);
    n -= static_cast<std::size_t>(got);
  }
}

std::uint64_t FileHandle::size() const {
  struct stat st {};
  if (::fstat(handle_, &st) != 0) fail("stat");
  return static_cast<std::uint64_t>(st.st_size);
}

void sync_dir(const std::filesystem::path& dir) { FileHandle(dir, FileHandle::Mode::kRead).sync(); }

static void rename_over(const std::filesystem::path& from, const std::filesystem::path& to) {
  std::filesystem::rename(from, to);
}

#endif

void WritableFile::append(std::string_view data) {
  buffer_.append(data);
  if (buffer_.size() >= (64 << 10)) flush();
}

void WritableFile::flush() {
  if (buffer_.empty()) return;
  file_.write(buffer_);
  buffer_.clear();
}

void WritableFile::sync() {
  flush();
  file_.sync();
}

std::string read_file(const std::filesystem::path& path) {
  const FileHandle f(path, FileHandle::Mode::kRead);
  std::string out(static_cast<std::size_t>(f.size()), '\0');
  f.read_at(0, out.data(), out.size());
  return out;
}

void replace_file(const std::filesystem::path& path, std::string_view data) {
  std::filesystem::path tmp = path;
  tmp += ".tmp";
  {
    WritableFile f(tmp);
    f.append(data);
    f.sync();
  }
  rename_over(tmp, path);
  sync_dir(path.parent_path());
}

}  // namespace strata
