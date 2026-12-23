// Prefix Fabric - child processes for the tests (Windows).
// Copyright 2026 Summon Software Labs. Licensed under Apache-2.0.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <chrono>
#include <string>

namespace pftest {

inline std::wstring Wide(const std::string& s) {
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(static_cast<std::size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
  return w;
}

// A child process whose stdout and stderr are read here. It never outlives this
// object, nor this program.
class Process {
 public:
  explicit Process(const std::string& command_line) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE write = nullptr;
    if (!CreatePipe(&read_, &write, &sa, 0)) return;
    SetHandleInformation(read_, HANDLE_FLAG_INHERIT, 0);
    job_ = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit{};
    limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &limit, sizeof(limit));
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = write;
    si.hStdError = write;
    std::wstring cmd = Wide(command_line);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &si, &pi)) {
      AssignProcessToJobObject(job_, pi.hProcess);
      ResumeThread(pi.hThread);
      CloseHandle(pi.hThread);
      process_ = pi.hProcess;
    }
    CloseHandle(write);
  }
  ~Process() {
    if (job_) CloseHandle(job_);
    if (process_) { WaitForSingleObject(process_, 5000); CloseHandle(process_); }
    if (read_) CloseHandle(read_);
  }
  Process(const Process&) = delete;
  Process& operator=(const Process&) = delete;

  bool started() const { return process_ != nullptr; }
  const std::string& output() const { return out_; }

  // Reads until the output holds `text`, the program ends or the time is over.
  bool WaitForText(const std::string& text, int timeout_ms = 20000) {
    const auto end = Clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
      const bool ended = Ended();
      Read();
      if (out_.find(text) != std::string::npos) return true;
      if (ended || Clock::now() >= end) return false;
      Sleep(2);
    }
  }
  // The exit code, or -1 when the program did not end in time.
  long Wait(int timeout_ms = 20000) {
    const auto end = Clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!Ended()) {
      Read();
      if (!process_ || Clock::now() >= end) return -1;
      Sleep(2);
    }
    Read();
    DWORD code = 0;
    return GetExitCodeProcess(process_, &code) ? static_cast<long>(code) : -1;
  }

 private:
  using Clock = std::chrono::steady_clock;
  bool Ended() const { return process_ && WaitForSingleObject(process_, 0) == WAIT_OBJECT_0; }
  void Read() {
    DWORD avail = 0;
    char buf[4096];
    while (PeekNamedPipe(read_, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
      DWORD got = 0;
      if (!ReadFile(read_, buf, avail < sizeof(buf) ? avail : static_cast<DWORD>(sizeof(buf)), &got, nullptr)) return;
      out_.append(buf, got);
    }
  }

  HANDLE process_ = nullptr, read_ = nullptr, job_ = nullptr;
  std::string out_;
};

}  // namespace pftest
