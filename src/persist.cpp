// Prefix Fabric - atomic persistence (durable file operations).
// Copyright 2026 Summon Software Labs. Licensed under Apache-2.0.
#include "persist.hpp"

#include <atomic>
#include <cstdint>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace pf_internal {

namespace {

Result<void> Io(const std::string& what) { return Result<void>::Err(Error{ErrorCode::kIoError, what}); }

// Two savers, in one process or in two, never write to the same temporary file.
std::string TempName(const std::string& path) {
  static std::atomic<std::uint64_t> counter{0};
#ifdef _WIN32
  const std::uint64_t pid = GetCurrentProcessId();
#else
  const std::uint64_t pid = static_cast<std::uint64_t>(::getpid());
#endif
  return path + "." + std::to_string(pid) + "-" + std::to_string(++counter) + ".tmp";
}

#ifdef _WIN32

std::string LastError(const char* what, DWORD code) {
  return std::string(what) + " (Windows error " + std::to_string(code) + ")";
}

bool ToWide(const std::string& s, std::wstring& out) {
  out.clear();
  if (s.empty() || s.find('\0') != std::string::npos) return false;
  const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
  if (n <= 0) return false;
  out.resize(static_cast<std::size_t>(n));
  return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), out.data(), n) == n;
}

// A virus scanner or a reader can hold either file for a moment.
bool Transient(DWORD e) {
  return e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION;
}

DWORD Replace(const std::wstring& from, const std::wstring& to) {
  for (int attempt = 0;; ++attempt) {
    if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return 0;
    const DWORD e = GetLastError();
    if (!Transient(e) || attempt >= 100) return e;
    const DWORD attr = GetFileAttributesW(to.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY))) return e;
    Sleep(20);
  }
}

#else

std::string LastError(const char* what, int code) { return std::string(what) + ": " + std::strerror(code); }

// The new name is durable when its directory is.
bool SyncDirectoryOf(const std::string& path) {
  const auto slash = path.rfind('/');
  const std::string dir = slash == std::string::npos ? "." : slash == 0 ? "/" : path.substr(0, slash);
  const int fd = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  const bool ok = ::fsync(fd) == 0 || errno == EINVAL;  // some file systems cannot sync a directory
  ::close(fd);
  return ok;
}

#endif

}  // namespace

#ifdef _WIN32

Result<void> ReadFile(const std::string& path, std::string& out, std::uint64_t max_bytes) {
  std::wstring wide;
  if (!ToWide(path, wide)) return Io("the path is not valid UTF-8");
  // Sharing deletion lets a saver replace the file while it is read here.
  // At the moment of the replacement itself an open is refused, so it waits like a saver does.
  HANDLE h = INVALID_HANDLE_VALUE;
  DWORD refused = 0;
  for (int attempt = 0;; ++attempt) {
    h = CreateFileW(wide.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) break;
    refused = GetLastError();
    if (!Transient(refused) || attempt >= 100) break;
    const DWORD attr = GetFileAttributesW(wide.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) break;
    Sleep(20);
  }
  if (h == INVALID_HANDLE_VALUE) {
    if (refused == ERROR_FILE_NOT_FOUND || refused == ERROR_PATH_NOT_FOUND)
      return Result<void>::Err(Error{ErrorCode::kNotFound, "no such file: " + path});
    return Io(LastError("cannot open the file", refused));
  }
  LARGE_INTEGER sz{};
  if (!GetFileSizeEx(h, &sz)) {
    const DWORD e = GetLastError();
    CloseHandle(h);
    return Io(LastError("cannot read the file size", e));
  }
  const std::uint64_t size = static_cast<std::uint64_t>(sz.QuadPart);
  if (size > max_bytes) {
    CloseHandle(h);
    return Result<void>::Err(Error{ErrorCode::kCapacityExceeded, "file exceeds max_serialized_object_bytes"});
  }
  out.resize(static_cast<std::size_t>(size));
  // 64-bit progress, bounded chunks: a size that does not fit a DWORD is not cut short.
  std::uint64_t total = 0;
  while (total < size) {
    const std::uint64_t left = size - total;
    const DWORD chunk = static_cast<DWORD>(left < (1u << 30) ? left : (1u << 30));
    DWORD read = 0;
    const bool ok = ::ReadFile(h, out.data() + total, chunk, &read, nullptr) != 0;
    if (!ok || read == 0) {
      const DWORD e = ok ? ERROR_HANDLE_EOF : GetLastError();
      CloseHandle(h);
      return Io(LastError("cannot read the file", e));
    }
    total += read;
  }
  CloseHandle(h);
  return Result<void>::Ok();
}

Result<void> WriteFileAtomic(const std::string& path, const std::string& data) {
  const std::string tmp = TempName(path);
  std::wstring wide, wide_tmp;
  if (!ToWide(path, wide) || !ToWide(tmp, wide_tmp)) return Io("the path is not valid UTF-8");
  HANDLE h = CreateFileW(wide_tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return Io(LastError("cannot create the temporary file", GetLastError()));
  DWORD error = 0;
  std::uint64_t total = 0;
  const std::uint64_t size = static_cast<std::uint64_t>(data.size());
  while (!error && total < size) {
    const std::uint64_t left = size - total;
    const DWORD chunk = static_cast<DWORD>(left < (1u << 30) ? left : (1u << 30));
    DWORD written = 0;
    if (!WriteFile(h, data.data() + total, chunk, &written, nullptr)) error = GetLastError();
    else if (written == 0) error = ERROR_WRITE_FAULT;
    total += written;
  }
  if (!error && !FlushFileBuffers(h)) error = GetLastError();
  if (!CloseHandle(h) && !error) error = GetLastError();
  if (error) {
    DeleteFileW(wide_tmp.c_str());
    return Io(LastError("cannot write the temporary file", error));
  }
  if (const DWORD e = Replace(wide_tmp, wide)) {
    DeleteFileW(wide_tmp.c_str());
    return Io(LastError("cannot replace the file", e));
  }
  return Result<void>::Ok();
}

#else

Result<void> ReadFile(const std::string& path, std::string& out, std::uint64_t max_bytes) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    if (errno == ENOENT) return Result<void>::Err(Error{ErrorCode::kNotFound, "no such file: " + path});
    return Io(LastError("cannot open the file", errno));
  }
  struct stat info {};
  if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
    ::close(fd);
    return Io("not a regular file");
  }
  const std::uint64_t size = static_cast<std::uint64_t>(info.st_size);
  if (size > max_bytes) {
    ::close(fd);
    return Result<void>::Err(Error{ErrorCode::kCapacityExceeded, "file exceeds max_serialized_object_bytes"});
  }
  out.resize(static_cast<std::size_t>(size));
  std::size_t total = 0;
  while (total < out.size()) {
    const ssize_t n = ::read(fd, out.data() + total, out.size() - total);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) {
      const std::string why = n < 0 ? LastError("cannot read the file", errno) : "the file ended early";
      ::close(fd);
      return Io(why);
    }
    total += static_cast<std::size_t>(n);
  }
  ::close(fd);
  return Result<void>::Ok();
}

Result<void> WriteFileAtomic(const std::string& path, const std::string& data) {
  const std::string tmp = TempName(path);
  const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) return Io(LastError("cannot create the temporary file", errno));
  int error = 0;
  std::size_t total = 0;
  while (!error && total < data.size()) {
    const ssize_t n = ::write(fd, data.data() + total, data.size() - total);
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) error = errno;
    else total += static_cast<std::size_t>(n);
  }
  if (!error && ::fsync(fd) != 0) error = errno;
  if (::close(fd) != 0 && !error) error = errno;
  if (!error && ::rename(tmp.c_str(), path.c_str()) != 0) error = errno;
  if (error) {
    ::unlink(tmp.c_str());
    return Io(LastError("cannot save the file", error));
  }
  if (!SyncDirectoryOf(path)) return Io("the file was replaced but its directory could not be synced");
  return Result<void>::Ok();
}

#endif

}  // namespace pf_internal
